// the riscv64 registers, an asm body writes them as riscv64.NAME under #target riscv64, and insts for
// instructions the asm mode has no name for

// a dot product instruction of a custom-0 extension, on cores that implement it: vdot4 rd, rs1, rs2 adds
// rs1 . rs2 to rd in place, acc and the result are both t6
#target riscv64
pub inst VDOT4(reg rs1, reg rs2, riscv64.T6 acc):(riscv64.T6 rd) -> {
    return (0x01 << 25) | (rs2.id << 20) | (rs1.id << 15) | (0x0 << 12) | (rd.id << 7) | 0x0b
}
