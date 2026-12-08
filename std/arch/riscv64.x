// the riscv64 registers, an asm body writes them as riscv64.NAME under #target riscv64, and insts for
// instructions the asm mode has no name for

// a dot product instruction of a custom-0 extension, rd = acc + rs1 . rs2 on cores that implement it:
// mv rd, acc; vdot4 rd, rs1, rs2
#target riscv64
pub inst VDOT4(reg rs1, reg rs2, reg acc):(reg rd) -> {
    u32 mv = (acc.id << 15) | (rd.id << 7) | 0x13
    u32 dot = (0x01 << 25) | (rs2.id << 20) | (rs1.id << 15) | (0x0 << 12) | (rd.id << 7) | 0x0b
    return [mv, dot]
}
