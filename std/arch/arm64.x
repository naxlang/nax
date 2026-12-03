// the arm64 registers, an asm body writes them as arm64.NAME under #target arm64, and encoding macros
// for instructions the asm mode has no name for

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
pub macro FMADD(rn:freg, rm:freg, ra:freg): (rd:freg) -> {
    @assert(rd.size == rn.size && rn.size == rm.size && rm.size == ra.size, 'width mismatch')
    u32 sz = (rd.size == 8) ? 1 : 0
    return 0x1f000000 | (sz << 22) | (rm.id << 16) | (ra.id << 10) | (rn.id << 5) | rd.id
}

// add rd, rn, rm or add rd, rn, #imm
#target arm64
pub macro ADDX {
    (rn:reg, rm:reg): (rd:reg) -> {
        u32 sf = (rd.size == 8) ? 1 : 0
        return (sf << 31) | 0x0b000000 | (rm.id << 16) | (rn.id << 5) | rd.id
    }

    (rn:reg, imm:imm12): (rd:reg) -> {
        @assert(imm.val >= 0 && imm.val < 4096, 'imm12 out of range')
        u32 sf = (rd.size == 8) ? 1 : 0
        return (sf << 31) | 0x11000000 | ((imm.val as u32) << 10) | (rn.id << 5) | rd.id
    }
}

// and rd, rn, #imm with a logical immediate
#target arm64
pub macro ANDI(rn:reg, imm:imm64): (rd:reg) -> {
    var (ok, n, immr, imms) = encode_bitmask(imm.uval, (rd.size * 8) as u8)
    @assert(ok, 'immediate cannot encode as arm64 bitmask')
    u32 sf = (rd.size == 8) ? 1 : 0
    return (sf << 31) | 0x12000000 | (n << 22) | (immr << 16) | (imms << 10) | (rn.id << 5) | rd.id
}

// rotate every 32 bit lane left by n: rev32 for 16, else shl and usra
#target arm64
pub macro VROTL32(src:vreg, n:imm): (early_out dst:vreg) -> {
    @assert(n.val > 0 && n.val < 32, 'n must be 1..31')
    if n.val == 16 {
        return 0x6e600800 | (src.id << 5) | dst.id
    }
    u32 shl = 0x4f005400 | (((32 + n.val) as u32) << 16) | (src.id << 5) | dst.id
    u32 usra = 0x6f001400 | (((32 + n.val) as u32) << 16) | (src.id << 5) | dst.id
    return [shl, usra]
}
