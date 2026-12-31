// the amd64 registers, an asm body writes them as amd64.NAME under #target amd64, and insts for
// instructions the asm mode has no name for

// the time stamp counter, hi:lo
#target amd64
pub inst RDTSC():(amd64.EAX lo, amd64.EDX hi) -> {
    return [0x0f, 0x31]
}

// a linux system call with three arguments, the kernel writes rcx and r11
#target linux_amd64
pub inst SYSCALL(amd64.RAX num, amd64.RDI a0, amd64.RSI a1, amd64.RDX a2):(amd64.RAX ret, amd64.RCX _, amd64.R11 _) -> {
    return [0x0f, 0x05]
}
