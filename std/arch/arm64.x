// the arm64 registers, an asm body writes them as arm64.NAME under #target arm64, and insts for
// instructions the asm mode has no name for

// the N, immr and imms fields of a logical immediate, ok is false for a value that has no encoding
const fn encode_bitmask(u64 val, u8 bits): (bool, u32, u32, u32) {
    u64 width = bits as u64
    u64 full = ~(0 as u64)
    if width < 64 {
        full = ((1 as u64) << width) - 1
    }

    u64 v = val & full
    if v == 0 || v == full {
        return (false, 0 as u32, 0 as u32, 0 as u32)
    }

    // the smallest element whose copies make up the value
    u64 size = width
    for size > 2 {
        u64 half = size / 2
        u64 mask = ((1 as u64) << half) - 1
        if (v & mask) != ((v >> half) & mask) {
            break
        }
        size = half
    }

    u64 emask = full
    if size < 64 {
        emask = ((1 as u64) << size) - 1
    }
    u64 elem = v & emask
    u64 ones = @popcnt(elem) as u64
    u64 run = ((1 as u64) << ones) - 1

    // immr rotates the run of ones right until it covers the element
    for u64 immr = 0; immr < size; immr += 1 {
        if @rotr(run, immr, size) == elem {
            u64 n = size == 64 ? 1 : 0
            u64 imms = (~(size * 2 - 1) & 0x3f) | (ones - 1)
            return (true, n as u32, immr as u32, imms as u32)
        }
    }
    return (false, 0 as u32, 0 as u32, 0 as u32)
}

// rd = ra + rn * rm
#target arm64
pub inst FMADD(freg rn, freg rm, freg ra):(freg rd) -> {
    @assert(rd.size == rn.size && rn.size == rm.size && rm.size == ra.size, 'width mismatch')
    u32 sz = (rd.size == 8) ? 1 : 0
    return 0x1f000000 | (sz << 22) | (rm.id << 16) | (ra.id << 10) | (rn.id << 5) | rd.id
}

// add rd, rn, rm or add rd, rn, #imm
#target arm64
pub inst ADDX {
    (reg rn, reg rm):(reg rd) -> {
        u32 sf = (rd.size == 8) ? 1 : 0
        return (sf << 31) | 0x0b000000 | (rm.id << 16) | (rn.id << 5) | rd.id
    }

    (reg rn, imm n):(reg rd) -> {
        @assert(n.val >= 0 && n.val < 4096, 'imm12 out of range')
        u32 sf = (rd.size == 8) ? 1 : 0
        return (sf << 31) | 0x11000000 | ((n.val as u32) << 10) | (rn.id << 5) | rd.id
    }
}

// and rd, rn, #imm with a logical immediate
#target arm64
pub inst ANDI(reg rn, imm mask):(reg rd) -> {
    var (ok, n, immr, imms) = encode_bitmask(mask.uval, (rd.size * 8) as u8)
    @assert(ok, 'immediate cannot encode as arm64 bitmask')
    u32 sf = (rd.size == 8) ? 1 : 0
    return (sf << 31) | 0x12000000 | (n << 22) | (immr << 16) | (imms << 10) | (rn.id << 5) | rd.id
}

// rotate every 32 bit lane left by n: rev32 for 16, else shl and usra. When dst is src the shl would overwrite
// it, then the right shifted half goes through v31: ushr v31, src; shl dst, src; orr dst, dst, v31
#target arm64
pub inst VROTL32(vreg src, imm n):(vreg dst, arm64.V31 _) -> {
    @assert(n.val > 0 && n.val < 32, 'n must be 1..31')
    if n.val == 16 {
        return 0x6e600800 | (src.id << 5) | dst.id
    }
    u32 shl = 0x4f005400 | (((32 + n.val) as u32) << 16) | (src.id << 5) | dst.id
    if dst.id == src.id {
        u32 ushr = 0x6f000400 | (((32 + n.val) as u32) << 16) | (src.id << 5) | 31
        u32 orr = 0x4ea01c00 | (31 << 16) | (dst.id << 5) | dst.id
        return [ushr, shl, orr]
    }
    u32 usra = 0x6f001400 | (((32 + n.val) as u32) << 16) | (src.id << 5) | dst.id
    return [shl, usra]
}
