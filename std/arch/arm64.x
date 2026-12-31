// the arm64 registers, an asm body writes them as arm64.NAME under #target arm64, and insts for
// instructions the asm mode has no name for

// rd = ra + rn * rm
#target arm64
pub inst FMADD(freg rn, freg rm, freg ra):(freg rd) -> {
    @assert(rd.size == rn.size && rn.size == rm.size && rm.size == ra.size, 'width mismatch')
    u32 sz = (rd.size == 8) ? 1 : 0
    return 0x1f000000 | (sz << 22) | (rm.id << 16) | (ra.id << 10) | (rn.id << 5) | rd.id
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
