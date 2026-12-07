// the return address of a #naked function that calls another one, kept across the calls by PUSH_RA and POP_RA. A target
// whose call instruction writes the return address to a register stores it on the stack, one whose call instruction
// pushes it needs nothing. The code between the two leaves SP as PUSH_RA left it.

// str x30, [sp, #-16]!
#target arm64
pub macro PUSH_RA() -> {
    return 0xf81f0ffe as u32
}

// ldr x30, [sp], #16
#target arm64
pub macro POP_RA() -> {
    return 0xf84107fe as u32
}

// addi sp, sp, -16 and sd ra, 0(sp)
#target riscv64
pub macro PUSH_RA() -> {
    return [0xff010113 as u32, 0x00113023 as u32]
}

// ld ra, 0(sp) and addi sp, sp, 16
#target riscv64
pub macro POP_RA() -> {
    return [0x00013083 as u32, 0x01010113 as u32]
}

// the call instruction already pushed the return address
#target amd64
pub macro PUSH_RA() -> {
    return []
}

#target amd64
pub macro POP_RA() -> {
    return []
}
