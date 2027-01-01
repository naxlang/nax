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

// an instruction that overwrites acc, given a d of its own. a and b are its inputs. Where d is one of them, at most the
// other one sits in v31 or v30
const fn update(u32 op, u32 d, u32 acc, u32 a, u32 b):[u32] {
    if d == acc { return [op | d] }
    if d != a && d != b { return [mov(d, acc), op | d] }
    u32 t = (a == 31 || b == 31) ? 30 : 31
    return [mov(t, acc), op | t, mov(d, t)]
}

const fn mov(u32 d, u32 s):u32 { return 0x4ea01c00 | (s << 16) | (s << 5) | d }

// SHA-256, four rounds at a time. The state is abcd and efgh with a and e in lane 0, wk holds four words of the message
// plus their constants. For the next state both take the old values: abcd2 = arm64.SHA256H abcd, efgh, wk and
// efgh2 = arm64.SHA256H2 efgh, abcd, wk. Needs a CPU with the SHA2 extension, as every Apple chip and arm64 server is.
#target arm64
pub inst SHA256H(vreg abcd, vreg efgh, vreg wk):(vreg d, arm64.V30 _, arm64.V31 _) -> {
    return update(0x5e004000 | (wk.id << 16) | (efgh.id << 5), d.id, abcd.id, efgh.id, wk.id)
}

#target arm64
pub inst SHA256H2(vreg efgh, vreg abcd, vreg wk):(vreg d, arm64.V30 _, arm64.V31 _) -> {
    return update(0x5e005000 | (wk.id << 16) | (abcd.id << 5), d.id, efgh.id, abcd.id, wk.id)
}

// the words 16..19 of the message from w0 = 0..3, w1 = 4..7, w2 = 8..11 and w3 = 12..15: SU0 w0, w1, and then SU1 of
// that, w2, w3
#target arm64
pub inst SHA256SU0(vreg w0, vreg w1):(vreg d, arm64.V30 _, arm64.V31 _) -> {
    return update(0x5e282800 | (w1.id << 5), d.id, w0.id, w1.id, w1.id)
}

#target arm64
pub inst SHA256SU1(vreg w0, vreg w2, vreg w3):(vreg d, arm64.V30 _, arm64.V31 _) -> {
    return update(0x5e006000 | (w3.id << 16) | (w2.id << 5), d.id, w0.id, w2.id, w3.id)
}
