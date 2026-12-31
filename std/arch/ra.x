// a #naked function calls others between SAVE and RESTORE: they keep its return address and leave SP aligned to the 16
// bytes a callee wants. The call instruction of arm64 and riscv64 writes the return address to a register, SAVE stores
// it on the stack. The code between the two leaves SP as SAVE left it.

// str x30, [sp, #-16]!
#target arm64
pub inst SAVE() -> {
    return 0xf81f0ffe as u32
}

// ldr x30, [sp], #16
#target arm64
pub inst RESTORE() -> {
    return 0xf84107fe as u32
}

// addi sp, sp, -16 and sd ra, 0(sp)
#target riscv64
pub inst SAVE() -> {
    return [0xff010113 as u32, 0x00113023 as u32]
}

// ld ra, 0(sp) and addi sp, sp, 16
#target riscv64
pub inst RESTORE() -> {
    return [0x00013083 as u32, 0x01010113 as u32]
}

// sub rsp, 8, the call instruction has pushed the other 8 of the 16 bytes
#target linux_amd64, darwin_amd64
pub inst SAVE() -> {
    return [0x48, 0x83, 0xec, 0x08]
}

// add rsp, 8
#target linux_amd64, darwin_amd64
pub inst RESTORE() -> {
    return [0x48, 0x83, 0xc4, 0x08]
}

// sub rsp, 40, a windows callee may write to the 32 bytes above its return address, too
#target windows_amd64
pub inst SAVE() -> {
    return [0x48, 0x83, 0xec, 0x28]
}

// add rsp, 40
#target windows_amd64
pub inst RESTORE() -> {
    return [0x48, 0x83, 0xc4, 0x28]
}
