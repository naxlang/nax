// the amd64 registers, an asm body writes them as amd64.NAME under #target amd64, and encoding macros
// for instructions the asm mode has no name for

// the time stamp counter, hi:lo
#target amd64
pub macro RDTSC(): (lo:amd64.EAX, hi:amd64.EDX) -> {
    return [0x0f, 0x31]
}

// dst = dst * src
#target amd64
pub macro IMUL64(inout dst:reg64, src:reg64) -> {
    u8 rex = (0x48 | ((dst.id >> 3) << 2) | (src.id >> 3)) as u8
    u8 modrm = (0xc0 | ((dst.id & 7) << 3) | (src.id & 7)) as u8
    return [rex, 0x0f, 0xaf, modrm]
}

// a linux system call with three arguments, the kernel writes rcx and r11
#target linux_amd64
pub macro SYSCALL(num:amd64.RAX, a0:amd64.RDI, a1:amd64.RSI, a2:amd64.RDX): (ret:amd64.RAX, _:amd64.RCX, _:amd64.R11) -> {
    return [0x0f, 0x05]
}
