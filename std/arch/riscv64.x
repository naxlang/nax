// the riscv64 registers, an asm body writes them as riscv64.NAME under #target riscv64, and insts for
// instructions the asm mode has no name for

// a dot product instruction of a custom-0 extension, rd = acc + rs1 . rs2 on cores that implement it:
// mv rd, acc; vdot4 rd, rs1, rs2. When rd is rs1 or rs2 the mv would overwrite it, then the sum is built in t6
#target riscv64
pub inst VDOT4(reg rs1, reg rs2, reg acc):(reg rd, riscv64.T6 _) -> {
    u32 mv = (acc.id << 15) | (rd.id << 7) | 0x13
    u32 dot = (0x01 << 25) | (rs2.id << 20) | (rs1.id << 15) | (0x0 << 12) | (rd.id << 7) | 0x0b
    if rd.id == rs1.id || rd.id == rs2.id {
        u32 mv6 = (acc.id << 15) | (31 << 7) | 0x13
        u32 dot6 = (0x01 << 25) | (rs2.id << 20) | (rs1.id << 15) | (0x0 << 12) | (31 << 7) | 0x0b
        u32 back = (31 << 15) | (rd.id << 7) | 0x13
        return [mv6, dot6, back]
    }
    return [mv, dot]
}
