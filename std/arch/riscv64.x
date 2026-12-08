// the riscv64 registers, an asm body writes them as riscv64.NAME under #target riscv64, and encoding
// macros for instructions the asm mode has no name for

// a dot product instruction of a custom-0 extension, rd += rs1 . rs2 on cores that implement it
#target riscv64
pub macro VDOT4(reg rs1, reg rs2, inout reg rd) -> {
    return (0x01 << 25) | (rs2.id << 20) | (rs1.id << 15) | (0x0 << 12) | (rd.id << 7) | 0x0b
}
