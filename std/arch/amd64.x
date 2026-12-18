// the amd64 registers, an asm body writes them as amd64.NAME under #target amd64, and insts for
// instructions the asm mode has no name for

// the time stamp counter, hi:lo
#target amd64
pub inst RDTSC():(amd64.EAX lo, amd64.EDX hi) -> {
    return [0x0f, 0x31]
}

// rd = rn * rm: mov rd, rn; imul rd, rm. When rd is rm the mov would overwrite it, then it is imul rd, rn
#target amd64
pub inst IMUL64(reg64 rn, reg64 rm):(reg64 rd) -> {
    if rd.id == rm.id {
        u8 rex = (0x48 | ((rd.id >> 3) << 2) | (rn.id >> 3)) as u8
        u8 modrm = (0xc0 | ((rd.id & 7) << 3) | (rn.id & 7)) as u8
        return [rex, 0x0f, 0xaf, modrm]
    }
    u8 rex1 = (0x48 | ((rn.id >> 3) << 2) | (rd.id >> 3)) as u8
    u8 modrm1 = (0xc0 | ((rn.id & 7) << 3) | (rd.id & 7)) as u8
    u8 rex2 = (0x48 | ((rd.id >> 3) << 2) | (rm.id >> 3)) as u8
    u8 modrm2 = (0xc0 | ((rd.id & 7) << 3) | (rm.id & 7)) as u8
    return [rex1, 0x89, modrm1, rex2, 0x0f, 0xaf, modrm2]
}

// a linux system call with three arguments, the kernel writes rcx and r11
#target linux_amd64
pub inst SYSCALL(amd64.RAX num, amd64.RDI a0, amd64.RSI a1, amd64.RDX a2):(amd64.RAX ret, amd64.RCX _, amd64.R11 _) -> {
    return [0x0f, 0x05]
}
