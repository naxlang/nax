// vector instructions the asm mode has no name for, under one name and with one meaning on arm64 and amd64:
// `u8x16 m = simd.EQ8 a, b`. What the asm mode has is not here: VLD VST VADD VSUB VMUL VDIV VAND VOR VXOR.
//
// A name ends in its lanes: 8 16 32 64 are integers, F32 F64 floats, a U in front of the number means unsigned. A
// comparison gives a mask: all bits of a lane are 1 where it holds. An inst does not look at the type of a vector, so
// the declared type of the result is free: `u32x4 x = simd.ZIPLO8 a, b`.
//
// A vector here is 16 bytes: u8x16 u16x8 u32x4 u64x2 f32x4 f64x2 and the signed ones. One of 32 bytes does not compile
// on arm64, and on amd64 only its low 16 bytes are worked on.
//
// amd64 is SSE2, which every x86-64 has, but for SHUFFLE8 and MADDU8: these are SSSE3.

// --- encoders ------------------------------------------------------------------------------------------------------
// An inst returns the machine code for the registers it was given. Any two of them may be the same register, and an
// input may sit in a register the inst names as scratch, so scratch is written only when the inputs it could hold are
// no longer needed.

const fn cat([u8] a, [u8] b):[u8] {
    for v in b { a.push(v) }
    return a
}

// prefix (0 for none), rex, 0f, op, modrm of two registers, and imm8 unless it is -1
const fn sse(u8 prefix, u8 op, u8 reg, u8 rm, int imm):[u8] {
    [u8] code = []
    if prefix != 0 { code.push(prefix) }
    code.push(0x40 | ((reg >> 3) << 2) | (rm >> 3))
    code.push(0x0f)
    code.push(op)
    code.push(0xc0 | ((reg & 7) << 3) | (rm & 7))
    if imm >= 0 { code.push(imm as u8) }
    return code
}

// the same without imm8 and with the rex byte given: 0x48 makes a general register 64 bits wide
const fn x86(u8 prefix, u8 rex, u8 op, u8 reg, u8 rm):[u8] {
    [u8] code = []
    if prefix != 0 { code.push(prefix) }
    code.push(rex | ((reg >> 3) << 2) | (rm >> 3))
    code.push(0x0f)
    code.push(op)
    code.push(0xc0 | ((reg & 7) << 3) | (rm & 7))
    return code
}

// movdqa d, s; nothing when they are one register
const fn sse_mov(u8 d, u8 s):[u8] {
    [u8] none = []
    if d == s { return none }
    return sse(0x66, 0x6f, d, s, -1)
}

// d = a op b. SSE overwrites its first operand, so a goes to d first; when d is b, b is kept in xmm15.
const fn sse_bin(u8 prefix, u8 op, u8 d, u8 a, u8 b, int imm):[u8] {
    if d == a || d != b { return cat(sse_mov(d, a), sse(prefix, op, d, b, imm)) }
    if a == 15 { return cat(sse(prefix, op, 15, b, imm), sse_mov(d, 15)) }
    return cat(cat(sse_mov(15, b), sse_mov(d, a)), sse(prefix, op, d, 15, imm))
}

// d = a op b where the order of a and b does not matter: no scratch
const fn sse_swap(u8 op, u8 d, u8 a, u8 b):[u8] {
    if d == b { return sse(0x66, op, d, a, -1) }
    return cat(sse_mov(d, a), sse(0x66, op, d, b, -1))
}

// d = a shifted by n in each lane, ext selects the shift
const fn sse_shift(u8 op, u8 ext, u8 d, u8 a, int n):[u8] {
    return cat(sse_mov(d, a), sse(0x66, op, ext, d, n))
}

// prefix, rex, 0f, op, modrm of a register and the memory at base
const fn sse_mem(u8 prefix, u8 rex, u8 op, u8 reg, u8 base):[u8] {
    [u8] code = []
    if prefix != 0 { code.push(prefix) }
    code.push(rex | ((reg >> 3) << 2) | (base >> 3))
    code.push(0x0f)
    code.push(op)
    code.push(0x40 | ((reg & 7) << 3) | (base & 7))
    if (base & 7) == 4 { code.push(0x24) }
    code.push(0)
    return code
}

// one of v31 and v30 that is neither a nor b. One of the two is d, so they don't sit in both
const fn free_v(u32 a, u32 b):u32 { return (a == 31 || b == 31) ? 30 : 31 }

const fn neon_mov(u32 d, u32 s):u32 { return 0x4ea01c00 | (s << 16) | (s << 5) | d }

// d = join(low(a, b), high(a, b)): two widening halves put together
const fn neon_wide(u32 low, u32 high, u32 join, u32 d, u32 a, u32 b):[u32] {
    u32 ab = (b << 16) | (a << 5)
    if d != a && d != b { return [high | ab | d, low | ab | 31, join | (d << 16) | (31 << 5) | d] }
    u32 t = free_v(a, b)
    return [high | ab | t, low | ab | d, join | (t << 16) | (d << 5) | d]
}

// fmla overwrites c
const fn neon_muladd(u32 op, u32 d, u32 a, u32 b, u32 c):[u32] {
    op = op | (b << 16) | (a << 5)
    if d == c { return [op | d] }
    if d != a && d != b { return [neon_mov(d, c), op | d] }
    u32 t = free_v(a, b)
    return [neon_mov(t, c), op | t, neon_mov(d, t)]
}

const fn sse_muladd(u8 prefix, u8 d, u8 a, u8 b, u8 c):[u8] {
    if d == c {
        if b == 15 { return cat(sse(prefix, 0x59, 15, a, -1), sse(prefix, 0x58, d, 15, -1)) }
        return cat(cat(sse_mov(15, a), sse(prefix, 0x59, 15, b, -1)), sse(prefix, 0x58, d, 15, -1))
    }
    [u8] mul = d == b ? sse(prefix, 0x59, d, a, -1) : cat(sse_mov(d, a), sse(prefix, 0x59, d, b, -1))
    return cat(mul, sse(prefix, 0x58, d, c, -1))
}

// one of xmm15 and xmm14 that is not a
const fn free_x(u8 a):u8 { return a == 15 ? 14 as u8 : 15 as u8 }

// the lanes of a and of b shifted left and then right by n, and packed: that keeps the even ones, and without the shift
// to the left the odd ones
const fn sse_unzip(u8 shift, u8 left, u8 right, u8 pack, int n, u8 d, u8 a, u8 b):[u8] {
    u8 t = free_x(a)
    [u8] code = sse_mov(t, b)
    if left != 0 { code = cat(code, sse(0x66, shift, left, t, n)) }
    code = cat(cat(code, sse(0x66, shift, right, t, n)), sse_mov(d, a))
    if left != 0 { code = cat(code, sse(0x66, shift, left, d, n)) }
    return cat(cat(code, sse(0x66, shift, right, d, n)), sse(0x66, pack, d, t, -1))
}

// the lanes of a and of b that `order` picks, multiplied
const fn sse_extmul(int order, u8 d, u8 a, u8 b):[u8] {
    u8 t = free_x(a)
    return cat(cat(sse(0x66, 0x70, t, b, order), sse(0x66, 0x70, d, a, order)), sse(0x66, 0xf4, d, t, -1))
}

// the 16 bit lanes of each half of a in the given order, and the two bytes of each of these lanes the other way round
const fn sse_bswap(u8 d, u8 a, int order):[u8] {
    [u8] words = cat(sse(0xf2, 0x70, d, a, order), sse(0xf3, 0x70, d, d, order))
    [u8] shifts = cat(cat(sse_mov(15, d), sse(0x66, 0x71, 2, d, 8)), sse(0x66, 0x71, 6, 15, 8))
    return cat(cat(words, shifts), sse(0x66, 0xeb, d, 15, -1))
}

// --- one value in every lane -----------------------------------------------------------------------------------------

#target arm64
pub inst SPLAT8(reg a):(vreg d) -> {
    return 0x4e010c00 | (a.id << 5) | d.id
}

#target amd64
pub inst SPLAT8(reg a):(vreg d) -> {
    u8 x = d.id as u8
    [u8] code = x86(0x66, 0x40, 0x6e, x, a.id as u8)
    return cat(code, cat(sse(0x66, 0x60, x, x, -1), cat(sse(0xf2, 0x70, x, x, 0), sse(0x66, 0x6c, x, x, -1))))
}

#target arm64
pub inst SPLAT16(reg a):(vreg d) -> {
    return 0x4e020c00 | (a.id << 5) | d.id
}

#target amd64
pub inst SPLAT16(reg a):(vreg d) -> {
    u8 x = d.id as u8
    [u8] code = x86(0x66, 0x40, 0x6e, x, a.id as u8)
    return cat(code, cat(sse(0xf2, 0x70, x, x, 0), sse(0x66, 0x6c, x, x, -1)))
}

#target arm64
pub inst SPLAT32(reg a):(vreg d) -> {
    return 0x4e040c00 | (a.id << 5) | d.id
}

#target amd64
pub inst SPLAT32(reg a):(vreg d) -> {
    u8 x = d.id as u8
    [u8] code = x86(0x66, 0x40, 0x6e, x, a.id as u8)
    return cat(code, sse(0x66, 0x70, x, x, 0))
}

#target arm64
pub inst SPLAT64(reg64 a):(vreg d) -> {
    return 0x4e080c00 | (a.id << 5) | d.id
}

#target amd64
pub inst SPLAT64(reg64 a):(vreg d) -> {
    u8 x = d.id as u8
    [u8] code = x86(0x66, 0x48, 0x6e, x, a.id as u8)
    return cat(code, sse(0x66, 0x6c, x, x, -1))
}

#target arm64
pub inst SPLATF32(freg32 a):(vreg d) -> {
    return 0x4e040400 | (a.id << 5) | d.id
}

#target amd64
pub inst SPLATF32(freg32 a):(vreg d) -> {
    return sse(0x66, 0x70, d.id as u8, a.id as u8, 0)
}

#target arm64
pub inst SPLATF64(freg64 a):(vreg d) -> {
    return 0x4e080400 | (a.id << 5) | d.id
}

#target amd64
pub inst SPLATF64(freg64 a):(vreg d) -> {
    return sse(0x66, 0x70, d.id as u8, a.id as u8, 0x44)
}

// --- lane 0 (and the high half) in a register ------------------------------------------------------------------------

#target arm64
pub inst GET32(vreg a):(reg d) -> {
    return 0x0e043c00 | (a.id << 5) | d.id
}

#target amd64
pub inst GET32(vreg a):(reg d) -> {
    return x86(0x66, 0x40, 0x7e, a.id as u8, d.id as u8)
}

#target arm64
pub inst GET64(vreg a):(reg64 d) -> {
    return 0x4e083c00 | (a.id << 5) | d.id
}

#target amd64
pub inst GET64(vreg a):(reg64 d) -> {
    return x86(0x66, 0x48, 0x7e, a.id as u8, d.id as u8)
}

#target arm64
pub inst GETHI64(vreg a):(reg64 d) -> {
    return 0x4e183c00 | (a.id << 5) | d.id
}

#target amd64
pub inst GETHI64(vreg a):(reg64 d, amd64.XMM15 _) -> {
    return cat(sse(0x66, 0x70, 15, a.id as u8, 0xee), x86(0x66, 0x48, 0x7e, 15, d.id as u8))
}

#target arm64
pub inst GETF32(vreg a):(freg32 d) -> {
    return 0x1e204000 | (a.id << 5) | d.id
}

#target amd64
pub inst GETF32(vreg a):(freg32 d) -> {
    return sse(0, 0x28, d.id as u8, a.id as u8, -1)
}

#target arm64
pub inst GETF64(vreg a):(freg64 d) -> {
    return 0x1e604000 | (a.id << 5) | d.id
}

#target amd64
pub inst GETF64(vreg a):(freg64 d) -> {
    return sse(0, 0x28, d.id as u8, a.id as u8, -1)
}

// --- loads and stores of 4 and 8 bytes -------------------------------------------------------------------------------

// 4 or 8 bytes at p, the rest of d is 0
#target arm64
pub inst LOAD32(reg64 p):(vreg d) -> {
    return 0xbd400000 | (p.id << 5) | d.id
}

#target amd64
pub inst LOAD32(reg64 p):(vreg d) -> {
    return sse_mem(0x66, 0x40, 0x6e, d.id as u8, p.id as u8)
}

#target arm64
pub inst LOAD64(reg64 p):(vreg d) -> {
    return 0xfd400000 | (p.id << 5) | d.id
}

#target amd64
pub inst LOAD64(reg64 p):(vreg d) -> {
    return sse_mem(0xf3, 0x40, 0x7e, d.id as u8, p.id as u8)
}

// the low 4 or 8 bytes of v to p
#target arm64
pub inst STORE32(vreg v, reg64 p) -> {
    return 0xbd000000 | (p.id << 5) | v.id
}

#target amd64
pub inst STORE32(vreg v, reg64 p) -> {
    return sse_mem(0x66, 0x40, 0x7e, v.id as u8, p.id as u8)
}

#target arm64
pub inst STORE64(vreg v, reg64 p) -> {
    return 0xfd000000 | (p.id << 5) | v.id
}

#target amd64
pub inst STORE64(vreg v, reg64 p) -> {
    return sse_mem(0x66, 0x40, 0xd6, v.id as u8, p.id as u8)
}

// --- comparisons, masks ----------------------------------------------------------------------------------------------

// a == b
#target arm64
pub inst EQ8(vreg a, vreg b):(vreg d) -> {
    return 0x6e208c00 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst EQ8(vreg a, vreg b):(vreg d) -> {
    return sse_swap(0x74, d.id as u8, a.id as u8, b.id as u8)
}

// a == b
#target arm64
pub inst EQ16(vreg a, vreg b):(vreg d) -> {
    return 0x6e608c00 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst EQ16(vreg a, vreg b):(vreg d) -> {
    return sse_swap(0x75, d.id as u8, a.id as u8, b.id as u8)
}

// a == b
#target arm64
pub inst EQ32(vreg a, vreg b):(vreg d) -> {
    return 0x6ea08c00 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst EQ32(vreg a, vreg b):(vreg d) -> {
    return sse_swap(0x76, d.id as u8, a.id as u8, b.id as u8)
}

// a > b, signed. For unsigned lanes flip the top bit of both first, or use SUBSU8 and EQ8 with 0.
#target arm64
pub inst GT8(vreg a, vreg b):(vreg d) -> {
    return 0x4e203400 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst GT8(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x66, 0x64, d.id as u8, a.id as u8, b.id as u8, -1)
}

// a > b, signed. For unsigned lanes flip the top bit of both first, or use SUBSU8 and EQ8 with 0.
#target arm64
pub inst GT16(vreg a, vreg b):(vreg d) -> {
    return 0x4e603400 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst GT16(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x66, 0x65, d.id as u8, a.id as u8, b.id as u8, -1)
}

// a > b, signed. For unsigned lanes flip the top bit of both first, or use SUBSU8 and EQ8 with 0.
#target arm64
pub inst GT32(vreg a, vreg b):(vreg d) -> {
    return 0x4ea03400 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst GT32(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x66, 0x66, d.id as u8, a.id as u8, b.id as u8, -1)
}

// a == b; false for NaN, as the next five
#target arm64
pub inst EQF32(vreg a, vreg b):(vreg d) -> {
    return 0x4e20e400 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst EQF32(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x00, 0xc2, d.id as u8, a.id as u8, b.id as u8, 0)
}

// a > b
#target arm64
pub inst GTF32(vreg a, vreg b):(vreg d) -> {
    return 0x6ea0e400 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst GTF32(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x00, 0xc2, d.id as u8, b.id as u8, a.id as u8, 1)
}

// a >= b
#target arm64
pub inst GEF32(vreg a, vreg b):(vreg d) -> {
    return 0x6e20e400 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst GEF32(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x00, 0xc2, d.id as u8, b.id as u8, a.id as u8, 2)
}

// a == b
#target arm64
pub inst EQF64(vreg a, vreg b):(vreg d) -> {
    return 0x4e60e400 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst EQF64(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x66, 0xc2, d.id as u8, a.id as u8, b.id as u8, 0)
}

// a > b
#target arm64
pub inst GTF64(vreg a, vreg b):(vreg d) -> {
    return 0x6ee0e400 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst GTF64(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x66, 0xc2, d.id as u8, b.id as u8, a.id as u8, 1)
}

// a >= b
#target arm64
pub inst GEF64(vreg a, vreg b):(vreg d) -> {
    return 0x6e60e400 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst GEF64(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x66, 0xc2, d.id as u8, b.id as u8, a.id as u8, 2)
}

// mask ? a : b in every bit
#target arm64
pub inst SELECT(vreg m, vreg a, vreg b):(vreg d) -> {
    // bsl when d is m, bit when d is b, else bif over a copy of a
    u32 ab = (b.id << 16) | (a.id << 5) | d.id
    if d.id == m.id { return [0x6e601c00 | ab] }
    if d.id == b.id { return [0x6ea01c00 | (m.id << 16) | (a.id << 5) | d.id] }
    u32 bif = 0x6ee01c00 | (m.id << 16) | (b.id << 5) | d.id
    if d.id == a.id { return [bif] }
    return [neon_mov(d.id, a.id), bif]
}

#target amd64
pub inst SELECT(vreg m, vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    // ((a ^ b) & m) ^ b, in the order that never reads a register it has overwritten
    u8 dd = d.id as u8
    u8 mm = m.id as u8
    u8 aa = a.id as u8
    u8 bb = b.id as u8
    if aa == bb { return sse_mov(dd, aa) }
    if aa == mm { return sse_swap(0xeb, dd, aa, bb) }
    if dd != bb && dd != mm {
        [u8] code = cat(sse_mov(dd, aa), sse(0x66, 0xef, dd, bb, -1))
        return cat(code, cat(sse(0x66, 0xdb, dd, mm, -1), sse(0x66, 0xef, dd, bb, -1)))
    }
    if dd == mm && dd == bb { return sse(0x66, 0xdb, dd, aa, -1) }
    if dd == mm {
        if bb == 15 {
            [u8] code = cat(sse(0x66, 0xef, 15, aa, -1), sse(0x66, 0xdb, dd, 15, -1))
            return cat(code, cat(sse(0x66, 0xef, dd, 15, -1), sse(0x66, 0xef, dd, aa, -1)))
        }
        [u8] code = cat(sse_mov(15, aa), sse(0x66, 0xef, 15, bb, -1))
        return cat(code, cat(sse(0x66, 0xdb, dd, 15, -1), sse(0x66, 0xef, dd, bb, -1)))
    }
    if mm == 15 {
        [u8] code = cat(sse(0x66, 0xef, dd, aa, -1), sse(0x66, 0xdb, 15, dd, -1))
        return cat(code, cat(sse(0x66, 0xef, dd, aa, -1), sse(0x66, 0xef, dd, 15, -1)))
    }
    [u8] code = cat(sse_mov(15, aa), sse(0x66, 0xef, 15, dd, -1))
    return cat(code, cat(sse(0x66, 0xdb, 15, mm, -1), sse(0x66, 0xef, dd, 15, -1)))
}

// a & ~b
#target arm64
pub inst ANDN(vreg a, vreg b):(vreg d) -> {
    return 0x4e601c00 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst ANDN(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x66, 0xdf, d.id as u8, b.id as u8, a.id as u8, -1)
}

// ~a
#target arm64
pub inst NOT128(vreg a):(vreg d) -> {
    return 0x6e205800 | (a.id << 5) | d.id
}

#target amd64
pub inst NOT128(vreg a):(vreg d, amd64.XMM15 _) -> {
    u8 t = d.id == a.id ? 15 as u8 : d.id as u8
    return cat(sse(0x66, 0x76, t, t, -1), sse_swap(0xef, d.id as u8, a.id as u8, t))
}

// a register that is 0 when no byte of the mask m is set, and something else otherwise
#target arm64
pub inst ANY(vreg m):(reg64 d, arm64.V31 _) -> {
    // umaxp v31, m, m; fmov d, d31
    return [0x6e20a400 | (m.id << 16) | (m.id << 5) | 31, 0x9e660000 | (31 << 5) | d.id]
}

#target amd64
pub inst ANY(vreg m):(reg64 d) -> {
    return sse(0x66, 0xd7, d.id as u8, m.id as u8, -1)
}

// the number (0..15) of the first byte that is set in m, 16 when none is. m is a mask: each byte is 0 or 255
#target arm64
pub inst FIRST8(vreg m):(reg64 d, arm64.V31 _) -> {
    // shrn v31.8b, m.8h, 4: four bits for a byte; fmov d, d31; rbit d; clz d; lsr d, 2
    u32 dd = (d.id << 5) | d.id
    u32 fmov = 0x9e660000 | (31 << 5) | d.id
    return [0x0f0c8400 | (m.id << 5) | 31, fmov, 0xdac00000 | dd, 0xdac01000 | dd, 0xd342fc00 | dd]
}

#target amd64
pub inst FIRST8(vreg m):(reg64 d) -> {
    // pmovmskb d, m; or d, 0x10000; bsf d, d
    u8 dd = d.id as u8
    u8 low = dd & 7
    u8 high = dd >> 3
    [u8] or16 = [0x40 | high, 0x81, 0xc8 | low, 0, 0, 1, 0]
    return cat(cat(sse(0x66, 0xd7, dd, m.id as u8, -1), or16), x86(0, 0x40, 0xbc, dd, dd))
}

// --- integer lanes ---------------------------------------------------------------------------------------------------

// the smaller of two unsigned bytes
#target arm64
pub inst MINU8(vreg a, vreg b):(vreg d) -> {
    return 0x6e206c00 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst MINU8(vreg a, vreg b):(vreg d) -> {
    return sse_swap(0xda, d.id as u8, a.id as u8, b.id as u8)
}

// the larger of two unsigned bytes
#target arm64
pub inst MAXU8(vreg a, vreg b):(vreg d) -> {
    return 0x6e206400 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst MAXU8(vreg a, vreg b):(vreg d) -> {
    return sse_swap(0xde, d.id as u8, a.id as u8, b.id as u8)
}

// signed
#target arm64
pub inst MIN16(vreg a, vreg b):(vreg d) -> {
    return 0x4e606c00 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst MIN16(vreg a, vreg b):(vreg d) -> {
    return sse_swap(0xea, d.id as u8, a.id as u8, b.id as u8)
}

// signed
#target arm64
pub inst MAX16(vreg a, vreg b):(vreg d) -> {
    return 0x4e606400 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst MAX16(vreg a, vreg b):(vreg d) -> {
    return sse_swap(0xee, d.id as u8, a.id as u8, b.id as u8)
}

// a + b, unsigned, 255 when it is more
#target arm64
pub inst ADDSU8(vreg a, vreg b):(vreg d) -> {
    return 0x6e200c00 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst ADDSU8(vreg a, vreg b):(vreg d) -> {
    return sse_swap(0xdc, d.id as u8, a.id as u8, b.id as u8)
}

// a - b, unsigned, 0 when it is less
#target arm64
pub inst SUBSU8(vreg a, vreg b):(vreg d) -> {
    return 0x6e202c00 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst SUBSU8(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x66, 0xd8, d.id as u8, a.id as u8, b.id as u8, -1)
}

// a + b, signed, stops at the ends of the range
#target arm64
pub inst ADDS16(vreg a, vreg b):(vreg d) -> {
    return 0x4e600c00 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst ADDS16(vreg a, vreg b):(vreg d) -> {
    return sse_swap(0xed, d.id as u8, a.id as u8, b.id as u8)
}

// a - b, signed, stops at the ends of the range
#target arm64
pub inst SUBS16(vreg a, vreg b):(vreg d) -> {
    return 0x4e602c00 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst SUBS16(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x66, 0xe9, d.id as u8, a.id as u8, b.id as u8, -1)
}

// (a + b + 1) >> 1, unsigned
#target arm64
pub inst AVGU8(vreg a, vreg b):(vreg d) -> {
    return 0x6e201400 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst AVGU8(vreg a, vreg b):(vreg d) -> {
    return sse_swap(0xe0, d.id as u8, a.id as u8, b.id as u8)
}

// the high 16 bits of the unsigned products
#target arm64
pub inst MULHU16(vreg a, vreg b):(vreg d, arm64.V30 _, arm64.V31 _) -> {
    return neon_wide(0x2e60c000, 0x6e60c000, 0x4e405800, d.id, a.id, b.id)
}

#target amd64
pub inst MULHU16(vreg a, vreg b):(vreg d) -> {
    return sse_swap(0xe4, d.id as u8, a.id as u8, b.id as u8)
}

// signed 16 bit lanes to 32 bit ones: a0*b0 + a1*b1, a2*b2 + a3*b3, ...
#target arm64
pub inst MADD16(vreg a, vreg b):(vreg d, arm64.V30 _, arm64.V31 _) -> {
    return neon_wide(0x0e60c000, 0x4e60c000, 0x4ea0bc00, d.id, a.id, b.id)
}

#target amd64
pub inst MADD16(vreg a, vreg b):(vreg d) -> {
    return sse_swap(0xf5, d.id as u8, a.id as u8, b.id as u8)
}

// unsigned bytes a times b, which must be in 0..127, to 16 bit lanes: a0*b0 + a1*b1, a2*b2 + a3*b3, ... Each sum must
// be below 32768. b is read as signed on amd64 and as unsigned on arm64, hence the limit. amd64: SSSE3
#target arm64
pub inst MADDU8(vreg a, vreg b):(vreg d, arm64.V30 _, arm64.V31 _) -> {
    return neon_wide(0x2e20c000, 0x6e20c000, 0x4e60bc00, d.id, a.id, b.id)
}

#target amd64
pub inst MADDU8(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    // pmaddubsw overwrites a
    u8 t = d.id as u8
    u8 r = b.id as u8
    if d.id == b.id && d.id != a.id { t = 15 }
    [u8] op = [0x66, 0x40 | ((t >> 3) << 2) | (r >> 3), 0x0f, 0x38, 0x04, 0xc0 | ((t & 7) << 3) | (r & 7)]
    return cat(cat(sse_mov(t, a.id as u8), op), sse_mov(d.id as u8, t))
}

// unsigned 32 bit lanes to 64 bit ones: a0*b0, a1*b1
#target arm64
pub inst EXTMULLOU32(vreg a, vreg b):(vreg d) -> {
    return 0x2ea0c000 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst EXTMULLOU32(vreg a, vreg b):(vreg d, amd64.XMM14 _, amd64.XMM15 _) -> {
    return sse_extmul(0x50, d.id as u8, a.id as u8, b.id as u8)
}

// the same with the high lanes: a2*b2, a3*b3
#target arm64
pub inst EXTMULHIU32(vreg a, vreg b):(vreg d) -> {
    return 0x6ea0c000 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst EXTMULHIU32(vreg a, vreg b):(vreg d, amd64.XMM14 _, amd64.XMM15 _) -> {
    return sse_extmul(0xfa, d.id as u8, a.id as u8, b.id as u8)
}

// bytes shifted right by n, unsigned, n is a number in 1..7
#target arm64
pub inst USHR8(vreg a, imm n):(vreg d) -> {
    @assert(n.val > 0 && n.val < 8, 'n must be in 1..7')
    return 0x6f000400 | ((16 - n.val as u32) << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst USHR8(vreg a, imm n):(vreg d, amd64.XMM15 _) -> {
    @assert(n.val > 0 && n.val < 8, 'n must be in 1..7')
    // the 16 bit lanes shifted, then the bits that came from the byte above taken away: xmm15 is 0xff >> n in each byte
    u8 x = d.id as u8
    [u8] code = sse_shift(0x71, 2, x, a.id as u8, n.val)
    code = cat(code, cat(sse(0x66, 0x74, 15, 15, -1), sse(0x66, 0x71, 2, 15, 8 + n.val)))
    return cat(code, cat(sse(0x66, 0x67, 15, 15, -1), sse(0x66, 0xdb, x, 15, -1)))
}

// shifted left by n, n is a number in 1..15
#target arm64
pub inst SHL16(vreg a, imm n):(vreg d) -> {
    @assert(n.val > 0 && n.val < 16, 'n must be in 1..15')
    return 0x4f005400 | ((16 + n.val as u32) << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst SHL16(vreg a, imm n):(vreg d) -> {
    @assert(n.val > 0 && n.val < 16, 'n must be in 1..15')
    return sse_shift(0x71, 6, d.id as u8, a.id as u8, n.val)
}

// shifted right by n, unsigned, n is a number in 1..15
#target arm64
pub inst USHR16(vreg a, imm n):(vreg d) -> {
    @assert(n.val > 0 && n.val < 16, 'n must be in 1..15')
    return 0x6f000400 | ((32 - n.val as u32) << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst USHR16(vreg a, imm n):(vreg d) -> {
    @assert(n.val > 0 && n.val < 16, 'n must be in 1..15')
    return sse_shift(0x71, 2, d.id as u8, a.id as u8, n.val)
}

// shifted right by n, signed, n is a number in 1..15
#target arm64
pub inst SSHR16(vreg a, imm n):(vreg d) -> {
    @assert(n.val > 0 && n.val < 16, 'n must be in 1..15')
    return 0x4f000400 | ((32 - n.val as u32) << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst SSHR16(vreg a, imm n):(vreg d) -> {
    @assert(n.val > 0 && n.val < 16, 'n must be in 1..15')
    return sse_shift(0x71, 4, d.id as u8, a.id as u8, n.val)
}

// shifted left by n, n is a number in 1..31
#target arm64
pub inst SHL32(vreg a, imm n):(vreg d) -> {
    @assert(n.val > 0 && n.val < 32, 'n must be in 1..31')
    return 0x4f005400 | ((32 + n.val as u32) << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst SHL32(vreg a, imm n):(vreg d) -> {
    @assert(n.val > 0 && n.val < 32, 'n must be in 1..31')
    return sse_shift(0x72, 6, d.id as u8, a.id as u8, n.val)
}

// shifted right by n, unsigned, n is a number in 1..31
#target arm64
pub inst USHR32(vreg a, imm n):(vreg d) -> {
    @assert(n.val > 0 && n.val < 32, 'n must be in 1..31')
    return 0x6f000400 | ((64 - n.val as u32) << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst USHR32(vreg a, imm n):(vreg d) -> {
    @assert(n.val > 0 && n.val < 32, 'n must be in 1..31')
    return sse_shift(0x72, 2, d.id as u8, a.id as u8, n.val)
}

// shifted right by n, signed, n is a number in 1..31
#target arm64
pub inst SSHR32(vreg a, imm n):(vreg d) -> {
    @assert(n.val > 0 && n.val < 32, 'n must be in 1..31')
    return 0x4f000400 | ((64 - n.val as u32) << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst SSHR32(vreg a, imm n):(vreg d) -> {
    @assert(n.val > 0 && n.val < 32, 'n must be in 1..31')
    return sse_shift(0x72, 4, d.id as u8, a.id as u8, n.val)
}

// shifted left by n, n is a number in 1..63
#target arm64
pub inst SHL64(vreg a, imm n):(vreg d) -> {
    @assert(n.val > 0 && n.val < 64, 'n must be in 1..63')
    return 0x4f005400 | ((64 + n.val as u32) << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst SHL64(vreg a, imm n):(vreg d) -> {
    @assert(n.val > 0 && n.val < 64, 'n must be in 1..63')
    return sse_shift(0x73, 6, d.id as u8, a.id as u8, n.val)
}

// shifted right by n, unsigned, n is a number in 1..63
#target arm64
pub inst USHR64(vreg a, imm n):(vreg d) -> {
    @assert(n.val > 0 && n.val < 64, 'n must be in 1..63')
    return 0x6f000400 | ((128 - n.val as u32) << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst USHR64(vreg a, imm n):(vreg d) -> {
    @assert(n.val > 0 && n.val < 64, 'n must be in 1..63')
    return sse_shift(0x73, 2, d.id as u8, a.id as u8, n.val)
}

// --- lanes in another order or size ----------------------------------------------------------------------------------
// ZIPLO of a vector with a zero one widens its low lanes without a sign: u16x8 lo = simd.ZIPLO8 bytes, zero

// a0 b0 a1 b1 ... of the low halves
#target arm64
pub inst ZIPLO8(vreg a, vreg b):(vreg d) -> {
    return 0x4e003800 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst ZIPLO8(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x66, 0x60, d.id as u8, a.id as u8, b.id as u8, -1)
}

// the same of the high halves
#target arm64
pub inst ZIPHI8(vreg a, vreg b):(vreg d) -> {
    return 0x4e007800 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst ZIPHI8(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x66, 0x68, d.id as u8, a.id as u8, b.id as u8, -1)
}

// a0 b0 a1 b1 ... of the low halves
#target arm64
pub inst ZIPLO16(vreg a, vreg b):(vreg d) -> {
    return 0x4e403800 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst ZIPLO16(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x66, 0x61, d.id as u8, a.id as u8, b.id as u8, -1)
}

// the same of the high halves
#target arm64
pub inst ZIPHI16(vreg a, vreg b):(vreg d) -> {
    return 0x4e407800 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst ZIPHI16(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x66, 0x69, d.id as u8, a.id as u8, b.id as u8, -1)
}

// a0 b0 a1 b1 ... of the low halves
#target arm64
pub inst ZIPLO32(vreg a, vreg b):(vreg d) -> {
    return 0x4e803800 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst ZIPLO32(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x66, 0x62, d.id as u8, a.id as u8, b.id as u8, -1)
}

// the same of the high halves
#target arm64
pub inst ZIPHI32(vreg a, vreg b):(vreg d) -> {
    return 0x4e807800 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst ZIPHI32(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x66, 0x6a, d.id as u8, a.id as u8, b.id as u8, -1)
}

// a0 b0
#target arm64
pub inst ZIPLO64(vreg a, vreg b):(vreg d) -> {
    return 0x4ec03800 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst ZIPLO64(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x66, 0x6c, d.id as u8, a.id as u8, b.id as u8, -1)
}

// a1 b1
#target arm64
pub inst ZIPHI64(vreg a, vreg b):(vreg d) -> {
    return 0x4ec07800 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst ZIPHI64(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x66, 0x6d, d.id as u8, a.id as u8, b.id as u8, -1)
}

// every other lane: a0 a2 a4 ..., then b0 b2 b4 ... It undoes ZIPLO and ZIPHI
#target arm64
pub inst UNZIPEVEN8(vreg a, vreg b):(vreg d) -> {
    return 0x4e001800 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst UNZIPEVEN8(vreg a, vreg b):(vreg d, amd64.XMM14 _, amd64.XMM15 _) -> {
    return sse_unzip(0x71, 6, 2, 0x67, 8, d.id as u8, a.id as u8, b.id as u8)
}

// the others: a1 a3 a5 ..., then b1 b3 b5 ...
#target arm64
pub inst UNZIPODD8(vreg a, vreg b):(vreg d) -> {
    return 0x4e005800 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst UNZIPODD8(vreg a, vreg b):(vreg d, amd64.XMM14 _, amd64.XMM15 _) -> {
    return sse_unzip(0x71, 0, 2, 0x67, 8, d.id as u8, a.id as u8, b.id as u8)
}

#target arm64
pub inst UNZIPEVEN16(vreg a, vreg b):(vreg d) -> {
    return 0x4e401800 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst UNZIPEVEN16(vreg a, vreg b):(vreg d, amd64.XMM14 _, amd64.XMM15 _) -> {
    return sse_unzip(0x72, 6, 4, 0x6b, 16, d.id as u8, a.id as u8, b.id as u8)
}

#target arm64
pub inst UNZIPODD16(vreg a, vreg b):(vreg d) -> {
    return 0x4e405800 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst UNZIPODD16(vreg a, vreg b):(vreg d, amd64.XMM14 _, amd64.XMM15 _) -> {
    return sse_unzip(0x72, 0, 4, 0x6b, 16, d.id as u8, a.id as u8, b.id as u8)
}

#target arm64
pub inst UNZIPEVEN32(vreg a, vreg b):(vreg d) -> {
    return 0x4e801800 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst UNZIPEVEN32(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0, 0xc6, d.id as u8, a.id as u8, b.id as u8, 0x88)
}

#target arm64
pub inst UNZIPODD32(vreg a, vreg b):(vreg d) -> {
    return 0x4e805800 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst UNZIPODD32(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0, 0xc6, d.id as u8, a.id as u8, b.id as u8, 0xdd)
}

// signed 16 bit lanes to unsigned bytes, 0 for less and 255 for more: the eight of a, then those of b
#target arm64
pub inst NARROWU16(vreg a, vreg b):(vreg d, arm64.V31 _) -> {
    if d.id != b.id { return [0x2e212800 | (a.id << 5) | d.id, 0x6e212800 | (b.id << 5) | d.id] }
    return [0x2e212800 | (a.id << 5) | 31, 0x6e212800 | (b.id << 5) | 31, neon_mov(d.id, 31)]
}

#target amd64
pub inst NARROWU16(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x66, 0x67, d.id as u8, a.id as u8, b.id as u8, -1)
}

// signed 32 bit lanes to signed 16 bit ones, stops at the ends of the range: the four of a, then those of b
#target arm64
pub inst NARROW32(vreg a, vreg b):(vreg d, arm64.V31 _) -> {
    if d.id != b.id { return [0x0e614800 | (a.id << 5) | d.id, 0x4e614800 | (b.id << 5) | d.id] }
    return [0x0e614800 | (a.id << 5) | 31, 0x4e614800 | (b.id << 5) | 31, neon_mov(d.id, 31)]
}

#target amd64
pub inst NARROW32(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x66, 0x6b, d.id as u8, a.id as u8, b.id as u8, -1)
}

// the bytes of each lane in the other order
#target arm64
pub inst BSWAP32(vreg a):(vreg d) -> {
    return 0x6e200800 | (a.id << 5) | d.id
}

#target amd64
pub inst BSWAP32(vreg a):(vreg d, amd64.XMM15 _) -> {
    return sse_bswap(d.id as u8, a.id as u8, 0xb1)
}

#target arm64
pub inst BSWAP64(vreg a):(vreg d) -> {
    return 0x4e200800 | (a.id << 5) | d.id
}

#target amd64
pub inst BSWAP64(vreg a):(vreg d, amd64.XMM15 _) -> {
    return sse_bswap(d.id as u8, a.id as u8, 0x1b)
}

// byte i of d is table[idx[i]]. idx must be in 0..15, or have its top bit set, which gives 0. amd64: SSSE3
#target arm64
pub inst SHUFFLE8(vreg table, vreg idx):(vreg d) -> {
    return 0x4e000000 | (idx.id << 16) | (table.id << 5) | d.id
}

#target amd64
pub inst SHUFFLE8(vreg table, vreg idx):(vreg d, amd64.XMM15 _) -> {
    // pshufb overwrites the table
    u8 t = d.id as u8
    u8 i = idx.id as u8
    if d.id == idx.id && d.id != table.id { t = 15 }
    [u8] op = [0x66, 0x40 | ((t >> 3) << 2) | (i >> 3), 0x0f, 0x38, 0x00, 0xc0 | ((t & 7) << 3) | (i & 7)]
    return cat(cat(sse_mov(t, table.id as u8), op), sse_mov(d.id as u8, t))
}

// --- float lanes -----------------------------------------------------------------------------------------------------
// Where an operand is NaN or the operands are 0 and -0, FMIN and FMAX give different results on arm64 and amd64.

// the smaller
#target arm64
pub inst MINF32(vreg a, vreg b):(vreg d) -> {
    return 0x4ea0f400 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst MINF32(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x00, 0x5d, d.id as u8, a.id as u8, b.id as u8, -1)
}

// the larger
#target arm64
pub inst MAXF32(vreg a, vreg b):(vreg d) -> {
    return 0x4e20f400 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst MAXF32(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x00, 0x5f, d.id as u8, a.id as u8, b.id as u8, -1)
}

// the smaller
#target arm64
pub inst MINF64(vreg a, vreg b):(vreg d) -> {
    return 0x4ee0f400 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst MINF64(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x66, 0x5d, d.id as u8, a.id as u8, b.id as u8, -1)
}

// the larger
#target arm64
pub inst MAXF64(vreg a, vreg b):(vreg d) -> {
    return 0x4e60f400 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst MAXF64(vreg a, vreg b):(vreg d, amd64.XMM15 _) -> {
    return sse_bin(0x66, 0x5f, d.id as u8, a.id as u8, b.id as u8, -1)
}

// square root
#target arm64
pub inst SQRTF32(vreg a):(vreg d) -> {
    return 0x6ea1f800 | (a.id << 5) | d.id
}

#target amd64
pub inst SQRTF32(vreg a):(vreg d) -> {
    return sse(0x00, 0x51, d.id as u8, a.id as u8, -1)
}

// square root
#target arm64
pub inst SQRTF64(vreg a):(vreg d) -> {
    return 0x6ee1f800 | (a.id << 5) | d.id
}

#target amd64
pub inst SQRTF64(vreg a):(vreg d) -> {
    return sse(0x66, 0x51, d.id as u8, a.id as u8, -1)
}

// square root of an f32 or an f64
#target arm64
pub inst FSQRT(freg a):(freg d) -> {
    u32 wide = (d.size == 8) ? 1 : 0
    return 0x1e21c000 | (wide << 22) | (a.id << 5) | d.id
}

#target amd64
pub inst FSQRT(freg a):(freg d) -> {
    u8 prefix = (d.size == 8) ? 0xf2 : 0xf3
    return sse(prefix, 0x51, d.id as u8, a.id as u8, -1)
}

// |a|
#target arm64
pub inst ABSF32(vreg a):(vreg d) -> {
    return 0x4ea0f800 | (a.id << 5) | d.id
}

#target amd64
pub inst ABSF32(vreg a):(vreg d, amd64.XMM15 _) -> {
    u8 t = d.id == a.id ? 15 as u8 : d.id as u8
    return cat(cat(sse(0x66, 0x76, t, t, -1), sse(0x66, 0x72, 2, t, 1)), sse_swap(0xdb, d.id as u8, a.id as u8, t))
}

// |a|
#target arm64
pub inst ABSF64(vreg a):(vreg d) -> {
    return 0x4ee0f800 | (a.id << 5) | d.id
}

#target amd64
pub inst ABSF64(vreg a):(vreg d, amd64.XMM15 _) -> {
    u8 t = d.id == a.id ? 15 as u8 : d.id as u8
    return cat(cat(sse(0x66, 0x76, t, t, -1), sse(0x66, 0x73, 2, t, 1)), sse_swap(0xdb, d.id as u8, a.id as u8, t))
}

// a * b + c. arm64 rounds once, amd64 twice (it does this in one step only with FMA): the last bit can differ
#target arm64
pub inst MULADDF32(vreg a, vreg b, vreg c):(vreg d, arm64.V30 _, arm64.V31 _) -> {
    return neon_muladd(0x4e20cc00, d.id, a.id, b.id, c.id)
}

#target amd64
pub inst MULADDF32(vreg a, vreg b, vreg c):(vreg d, amd64.XMM15 _) -> {
    return sse_muladd(0, d.id as u8, a.id as u8, b.id as u8, c.id as u8)
}

#target arm64
pub inst MULADDF64(vreg a, vreg b, vreg c):(vreg d, arm64.V30 _, arm64.V31 _) -> {
    return neon_muladd(0x4e60cc00, d.id, a.id, b.id, c.id)
}

#target amd64
pub inst MULADDF64(vreg a, vreg b, vreg c):(vreg d, amd64.XMM15 _) -> {
    return sse_muladd(0x66, d.id as u8, a.id as u8, b.id as u8, c.id as u8)
}

// i32 lanes to f32
#target arm64
pub inst ITOF32(vreg a):(vreg d) -> {
    return 0x4e21d800 | (a.id << 5) | d.id
}

#target amd64
pub inst ITOF32(vreg a):(vreg d) -> {
    return sse(0x00, 0x5b, d.id as u8, a.id as u8, -1)
}

// f32 lanes to i32, towards 0. Outside the range arm64 gives the nearest i32 (0 for NaN), amd64 always the smallest
#target arm64
pub inst FTOI32(vreg a):(vreg d) -> {
    return 0x4ea1b800 | (a.id << 5) | d.id
}

#target amd64
pub inst FTOI32(vreg a):(vreg d) -> {
    return sse(0xf3, 0x5b, d.id as u8, a.id as u8, -1)
}

// the same, to the nearest, halves to the even one
#target arm64
pub inst FTOI32N(vreg a):(vreg d) -> {
    return 0x4e21a800 | (a.id << 5) | d.id
}

#target amd64
pub inst FTOI32N(vreg a):(vreg d) -> {
    return sse(0x66, 0x5b, d.id as u8, a.id as u8, -1)
}

// --- all lanes to one value ------------------------------------------------------------------------------------------

// (a0 + a1) + (a2 + a3)
#target arm64
pub inst HSUMF32(vreg a):(freg32 d) -> {
    // faddp d.4s, a, a; faddp d.s, d.2s
    return [0x6e20d400 | (a.id << 16) | (a.id << 5) | d.id, 0x7e30d800 | (d.id << 5) | d.id]
}

#target amd64
pub inst HSUMF32(vreg a):(freg32 d, amd64.XMM15 _) -> {
    // the neighbours swapped and added, then the high pair added to the low one
    u8 dd = d.id as u8
    u8 t = a.id == 15 ? dd : 15 as u8
    [u8] code = cat(sse(0x66, 0x70, t, a.id as u8, 0xb1), sse(0, 0x58, t, a.id as u8, -1))
    u8 s = a.id == 15 ? 15 as u8 : dd
    code = cat(code, cat(sse(0x66, 0x70, s, t, 0xee), sse(0xf3, 0x58, s, t, -1)))
    return cat(code, sse_mov(dd, s))
}

#target arm64
pub inst HSUMF64(vreg a):(freg64 d) -> {
    return 0x7e70d800 | (a.id << 5) | d.id
}

#target amd64
pub inst HSUMF64(vreg a):(freg64 d, amd64.XMM15 _) -> {
    u8 dd = d.id as u8
    if a.id == 15 { return cat(sse(0x66, 0x70, dd, 15, 0xee), sse(0xf2, 0x58, dd, 15, -1)) }
    return cat(sse(0x66, 0x70, 15, a.id as u8, 0xee), cat(sse_mov(dd, a.id as u8), sse(0xf2, 0x58, dd, 15, -1)))
}

// the sum of the 32 bit lanes, in 32 bits
#target arm64
pub inst HSUM32(vreg a):(reg d, arm64.V31 _) -> {
    return [0x4eb1b800 | (a.id << 5) | 31, 0x1e260000 | (31 << 5) | d.id]
}

#target amd64
pub inst HSUM32(vreg a):(reg d, amd64.XMM15 _, amd64.XMM14 _) -> {
    u8 t = a.id == 15 ? 14 as u8 : 15 as u8
    u8 u = 29 - t
    [u8] code = cat(sse(0x66, 0x70, t, a.id as u8, 0xee), sse(0x66, 0xfe, t, a.id as u8, -1))
    code = cat(code, cat(sse(0x66, 0x70, u, t, 0x55), sse(0x66, 0xfe, u, t, -1)))
    return cat(code, x86(0x66, 0x40, 0x7e, u, d.id as u8))
}

#target arm64
pub inst HSUM64(vreg a):(reg64 d, arm64.V31 _) -> {
    return [0x5ef1b800 | (a.id << 5) | 31, 0x9e660000 | (31 << 5) | d.id]
}

#target amd64
pub inst HSUM64(vreg a):(reg64 d, amd64.XMM15 _, amd64.XMM14 _) -> {
    u8 t = a.id == 15 ? 14 as u8 : 15 as u8
    [u8] code = cat(sse(0x66, 0x70, t, a.id as u8, 0xee), sse(0x66, 0xd4, t, a.id as u8, -1))
    return cat(code, x86(0x66, 0x48, 0x7e, t, d.id as u8))
}

// the sum of the 16 unsigned bytes. The number of set lanes of a mask m: HSUMU8 of (0 - m), lanes of 8 bits
#target arm64
pub inst HSUMU8(vreg a):(reg64 d, arm64.V31 _) -> {
    return [0x6e303800 | (a.id << 5) | 31, 0x1e260000 | (31 << 5) | d.id]
}

#target amd64
pub inst HSUMU8(vreg a):(reg64 d, amd64.XMM15 _, amd64.XMM14 _) -> {
    // psadbw against zero leaves a sum in each half
    u8 t = a.id == 15 ? 14 as u8 : 15 as u8
    u8 u = 29 - t
    [u8] code = cat(sse(0x66, 0xef, t, t, -1), sse(0x66, 0xf6, t, a.id as u8, -1))
    code = cat(code, cat(sse(0x66, 0x70, u, t, 0xee), sse(0x66, 0xd4, u, t, -1)))
    return cat(code, x86(0x66, 0x48, 0x7e, u, d.id as u8))
}
