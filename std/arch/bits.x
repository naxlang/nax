// bit instructions on general registers that the asm mode has no name for, under one name and with one meaning on arm64
// and amd64: `u64 n = bits.CLZ64 a`.

// amd64: rex.w and modrm of two registers
const fn rex(u32 reg, u32 rm):u8 { return (0x48 | ((reg >> 3) << 2) | (rm >> 3)) as u8 }

const fn modrm(u32 reg, u32 rm):u8 { return (0xc0 | ((reg & 7) << 3) | (rm & 7)) as u8 }

// amd64: the same of an operation that is numbered where the register would be
const fn low(u8 op, u32 rm):u8 { return modrm(op as u32, rm) }

// how many 0 bits are below the lowest 1. a must not be 0
#target arm64
pub inst CTZ64(reg64 a):(reg64 d) -> {
    // rbit d, a; clz d, d
    return [0xdac00000 | (a.id << 5) | d.id, 0xdac01000 | (d.id << 5) | d.id]
}

#target amd64
pub inst CTZ64(reg64 a):(reg64 d) -> {
    // bsf d, a
    return [rex(d.id, a.id), 0x0f, 0xbc, modrm(d.id, a.id)]
}

// how many 0 bits are above the highest 1. a must not be 0
#target arm64
pub inst CLZ64(reg64 a):(reg64 d) -> {
    return 0xdac01000 | (a.id << 5) | d.id
}

#target amd64
pub inst CLZ64(reg64 a):(reg64 d) -> {
    // bsr d, a; xor d, 63
    return [rex(d.id, a.id), 0x0f, 0xbd, modrm(d.id, a.id), rex(0, d.id), 0x83, low(6, d.id), 63]
}

// how many bits are 1. amd64: POPCNT, which every CPU has since about 2009
#target arm64
pub inst POPCNT64(reg64 a):(reg64 d, arm64.V31 _) -> {
    // fmov d31, a; cnt v31.8b, v31.8b; addv b31, v31.8b; fmov d, s31
    return [0x9e670000 | (a.id << 5) | 31, 0x0e205bff as u32, 0x0e31bbff as u32, 0x1e260000 | (31 << 5) | d.id]
}

#target amd64
pub inst POPCNT64(reg64 a):(reg64 d) -> {
    return [0xf3, rex(d.id, a.id), 0x0f, 0xb8, modrm(d.id, a.id)]
}

// rotated left by n, a number in 1..31
#target arm64
pub inst ROTL32(reg32 a, imm n):(reg32 d) -> {
    @assert(n.val > 0 && n.val < 32, 'n must be in 1..31')
    return 0x13800000 | (a.id << 16) | ((32 - n.val as u32) << 10) | (a.id << 5) | d.id
}

#target amd64
pub inst ROTL32(reg32 a, imm n):(reg32 d) -> {
    @assert(n.val > 0 && n.val < 32, 'n must be in 1..31')
    // mov d, a; rol d, n
    return [rex(a.id, d.id) & 0xf7, 0x89, modrm(a.id, d.id), rex(0, d.id) & 0xf7, 0xc1, low(0, d.id), n.val as u8]
}

// rotated left by n, a number in 1..63
#target arm64
pub inst ROTL64(reg64 a, imm n):(reg64 d) -> {
    @assert(n.val > 0 && n.val < 64, 'n must be in 1..63')
    return 0x93c00000 | (a.id << 16) | ((64 - n.val as u32) << 10) | (a.id << 5) | d.id
}

#target amd64
pub inst ROTL64(reg64 a, imm n):(reg64 d) -> {
    @assert(n.val > 0 && n.val < 64, 'n must be in 1..63')
    // mov d, a; rol d, n
    return [rex(a.id, d.id), 0x89, modrm(a.id, d.id), rex(0, d.id), 0xc1, low(0, d.id), n.val as u8]
}

// the bytes in the other order
#target arm64
pub inst BSWAP32(reg32 a):(reg32 d) -> {
    return 0x5ac00800 | (a.id << 5) | d.id
}

#target amd64
pub inst BSWAP32(reg32 a):(reg32 d) -> {
    // mov d, a; bswap d
    return [rex(a.id, d.id) & 0xf7, 0x89, modrm(a.id, d.id), rex(0, d.id) & 0xf7, 0x0f, low(1, d.id)]
}

#target arm64
pub inst BSWAP64(reg64 a):(reg64 d) -> {
    return 0xdac00c00 | (a.id << 5) | d.id
}

#target amd64
pub inst BSWAP64(reg64 a):(reg64 d) -> {
    // mov d, a; bswap d
    return [rex(a.id, d.id), 0x89, modrm(a.id, d.id), rex(0, d.id), 0x0f, low(1, d.id)]
}

// the high 64 bits of the unsigned product, MUL gives the low ones
#target arm64
pub inst MULHI64(reg64 a, reg64 b):(reg64 d) -> {
    return 0x9bc07c00 | (b.id << 16) | (a.id << 5) | d.id
}

#target amd64
pub inst MULHI64(amd64.RAX a, reg64 b):(amd64.RDX d, amd64.RAX _) -> {
    return [rex(0, b.id), 0xf7, low(4, b.id)]
}

// both halves of the unsigned product: lo, hi = bits.MUL128 a, b
#target arm64
pub inst MUL128(reg64 a, reg64 b):(reg64 lo, reg64 hi, arm64.X17 _) -> {
    // mul and umulh, the one first that does not overwrite a or b
    u32 mul = 0x9b007c00 | (b.id << 16) | (a.id << 5)
    u32 umulh = 0x9bc07c00 | (b.id << 16) | (a.id << 5)
    if lo.id != a.id && lo.id != b.id { return [mul | lo.id, umulh | hi.id] }
    if hi.id != a.id && hi.id != b.id { return [umulh | hi.id, mul | lo.id] }
    // lo and hi are a and b, so neither of these is x17
    return [umulh | 17, mul | lo.id, 0xaa0003e0 | (17 << 16) | hi.id]
}

#target amd64
pub inst MUL128(amd64.RAX a, reg64 b):(amd64.RAX lo, amd64.RDX hi) -> {
    return [rex(0, b.id), 0xf7, low(4, b.id)]
}
