#include "src/binary/encoding/arm64/asm.h"
#include "src/binary/encoding/arm64/fmov_imm8.h"
#include "src/binary/encoding/arm64/opcode.h"
#include "src/build/config.h"
#include "src/register/arch/arm64.h"
#include "src/register/register.h"
#include <stdio.h>

int setup() {
    BUILD_ARCH = ARCH_ARM64;
    reg_init();
}

/**
 * 输出格式 A0 B0 C0 D0, 比如 SUB x8, x10, #0x10 dump 48 41 00 D1
 */
static void test_dump(uint32_t encoding) {
    // 将32位编码分解为4个字节
    uint8_t byte3 = (encoding >> 24) & 0xFF;
    uint8_t byte2 = (encoding >> 16) & 0xFF;
    uint8_t byte1 = (encoding >> 8) & 0xFF;
    uint8_t byte0 = encoding & 0xFF;

    // 按照指定格式输出
    printf("%02X %02X %02X %02X\n", byte0, byte1, byte2, byte3);
}

#define TEST_EQ(inst, ...) ({                                                                                                  \
    uint8_t count = 0;                                                                                                         \
    uint32_t encoding = arm64_asm_inst_encoding(inst, &count);                                                                 \
    uint8_t actual[4] = {                                                                                                      \
            encoding & 0xFF,                                                                                                   \
            (encoding >> 8) & 0xFF,                                                                                            \
            (encoding >> 16) & 0xFF,                                                                                           \
            (encoding >> 24) & 0xFF};                                                                                          \
    uint8_t expected[] = {__VA_ARGS__};                                                                                        \
    for (int i = 0; i < 4; i++) {                                                                                              \
        assertf(actual[i] == expected[i], "Encoding mismatch\nExpected: %02X %02X %02X %02X\nActual:   %02X %02X %02X %02X\n", \
                expected[0], expected[1], expected[2], expected[3],                                                            \
                actual[0], actual[1], actual[2], actual[3]);                                                                   \
    }                                                                                                                          \
})

static void test_basic() {
    lir_op_t *op = NEW(lir_op_t);
    arm64_asm_inst_t *inst;

    inst = ARM64_INST(R_LDRSH, ARM64_REG(w1), ARM64_INDIRECT(x0, 2, 0, 2));
    TEST_EQ(inst, 0x01, 0x04, 0xc0, 0x79);

    inst = ARM64_INST(R_SUB, ARM64_REG(x8), ARM64_REG(x10), ARM64_IMM(0x10));
    TEST_EQ(inst, 0x48, 0x41, 0x00, 0xD1);

    inst = ARM64_INST(R_MRS, ARM64_REG(x0), ARM64_IMM(TPIDR_EL0));
    TEST_EQ(inst, 0x40, 0xD0, 0x3B, 0xD5);

    // SUB sp, sp, #32
    inst = ARM64_INST(R_SUB, ARM64_REG(sp), ARM64_REG(sp), ARM64_IMM(32));
    TEST_EQ(inst, 0xFF, 0x83, 0x00, 0xD1);

    // ADRP x8, :got:foo
    // 注意：ADRP的编码依赖于具体的地址，这里使用占位符
    inst = ARM64_INST(R_ADRP, ARM64_REG(x8), ARM64_SYM("hello", true, 0, 0)); // 使用0作为占位符
    TEST_EQ(inst, 0x08, 0x00, 0x00, 0x90);

    // LDR x8, [x8, :got_lo12:foo]
    inst = ARM64_INST(R_LDR, ARM64_REG(x8), ARM64_INDIRECT(x8, 0, 0, 8)); // 假设0表示无偏移
    TEST_EQ(inst, 0x08, 0x01, 0x40, 0xF9);

    //  bl test 类似于 amd64 中的 call test
    inst = ARM64_INST(R_BL, ARM64_SYM("test", true, 0, 0));
    TEST_EQ(inst, 0x00, 0x00, 0x00, 0x94);

    // bl offset
    inst = ARM64_INST(R_BL, ARM64_SYM("test", true, 0x20, 0));
    TEST_EQ(inst, 0x08, 0x00, 0x00, 0x94);

    inst = ARM64_INST(R_BL, ARM64_IMM(0x10));
    TEST_EQ(inst, 0x04, 0x00, 0x00, 0x94);

    // beq 测试
    inst = ARM64_INST(R_BEQ, ARM64_SYM("symbol", true, 0, 0));
    TEST_EQ(inst, 0x00, 0x00, 0x00, 0x54);

    inst = ARM64_INST(R_BEQ, ARM64_IMM(0x10));
    TEST_EQ(inst, 0x80, 0x00, 0x00, 0x54);

    // strb 和 str 比较测试
    inst = ARM64_INST(R_STR, ARM64_REG(w7), ARM64_INDIRECT(x29, -1, 0, 8)); // 假设0表示无偏移
    TEST_EQ(inst, 0xA7, 0xF3, 0x1F, 0xB8);

    inst = ARM64_INST(R_STRB, ARM64_REG(w7), ARM64_INDIRECT(x29, -1, 0, 1)); // 假设0表示无偏移
    TEST_EQ(inst, 0xA7, 0xF3, 0x1F, 0x38);

    // strb w2, [x1, #8]
    inst = ARM64_INST(R_STRB, ARM64_REG(w2), ARM64_INDIRECT(x1, 8, 0, 1));
    TEST_EQ(inst, 0x22, 0x20, 0x00, 0x39);

    // strh w2, [x1, #8]
    inst = ARM64_INST(R_STRH, ARM64_REG(w2), ARM64_INDIRECT(x1, 8, 0, 1));
    TEST_EQ(inst, 0x22, 0x10, 0x00, 0x79);

    // str w2, [x1, #8]
    inst = ARM64_INST(R_STR, ARM64_REG(w2), ARM64_INDIRECT(x1, 8, 0, 1));
    TEST_EQ(inst, 0x22, 0x08, 0x00, 0xB9);

    // str x2, [x1, #8]
    inst = ARM64_INST(R_STR, ARM64_REG(x2), ARM64_INDIRECT(x1, 8, 0, 1));
    TEST_EQ(inst, 0x22, 0x04, 0x00, 0xf9);

    // ldrb w2, [x1, #8]
    inst = ARM64_INST(R_LDRB, ARM64_REG(w2), ARM64_INDIRECT(x1, 8, 0, 1));
    TEST_EQ(inst, 0x22, 0x20, 0x40, 0x39);

    // ldrh w2, [x1, #8]
    inst = ARM64_INST(R_LDRH, ARM64_REG(w2), ARM64_INDIRECT(x1, 8, 0, 1));
    TEST_EQ(inst, 0x22, 0x10, 0x40, 0x79);

    // ldr w2, [x1, #8]
    inst = ARM64_INST(R_LDR, ARM64_REG(w2), ARM64_INDIRECT(x1, 8, 0, 1));
    TEST_EQ(inst, 0x22, 0x08, 0x40, 0xB9);

    // ldr x2, [x1, #8]
    inst = ARM64_INST(R_LDR, ARM64_REG(x2), ARM64_INDIRECT(x1, 8, 0, 1));
    TEST_EQ(inst, 0x22, 0x04, 0x40, 0xf9);

    // str d0, [x0]  - 存储64位浮点数，无偏移
    inst = ARM64_INST(R_STR, ARM64_REG(d0), ARM64_INDIRECT(x0, 0, 0, 8));
    TEST_EQ(inst, 0x00, 0x00, 0x00, 0xFD);

    // str s1, [x0, #8]  - 存储32位浮点数，偏移8字节
    inst = ARM64_INST(R_STR, ARM64_REG(s1), ARM64_INDIRECT(x0, 8, 0, 4));
    TEST_EQ(inst, 0x01, 0x08, 0x00, 0xBD);

    // str d0, [x0, #16]  - 存储64位浮点数，偏移16字节
    inst = ARM64_INST(R_STR, ARM64_REG(d0), ARM64_INDIRECT(x0, 16, 0, 8));
    TEST_EQ(inst, 0x00, 0x08, 0x00, 0xFD);

    // 测试数字 mov
    inst = ARM64_INST(R_MOV, ARM64_REG(w0), ARM64_IMM(-1238));
    TEST_EQ(inst, 0xA0, 0x9A, 0x80, 0x12);

    inst = ARM64_INST(R_MOV, ARM64_REG(w0), ARM64_IMM(-1238));
    TEST_EQ(inst, 0xA0, 0x9A, 0x80, 0x12);

    // 测试 eor
    inst = ARM64_INST(R_EOR, ARM64_REG(w0), ARM64_REG(w1), ARM64_REG(w2));
    TEST_EQ(inst, 0x20, 0x00, 0x02, 0x4A);

    // 测试 mvn
    inst = ARM64_INST(R_MVN, ARM64_REG(x0), ARM64_REG(x1)); // E00321AA
    TEST_EQ(inst, 0xE0, 0x03, 0x21, 0xAA);

    // 测试 fmov d1, xzr
    inst = ARM64_INST(R_FMOV, ARM64_REG(d1), ARM64_REG(xzr)); // E103679E
    TEST_EQ(inst, 0xE1, 0x03, 0x67, 0x9E);

    // 测试 fmov s1, wzr
    inst = ARM64_INST(R_FMOV, ARM64_REG(s1), ARM64_REG(wzr)); // 0110251E
    TEST_EQ(inst, 0xE1, 0x03, 0x27, 0x1E);

    // 测试 fmov s1, #2.0 (imm8 = 0x00 for 2.0)
    // FMOV immediate encoding: 0x1e201000 | (0 << 22) | (0x00 << 13) | 1
    // For 2.0, the 8-bit encoding is 0x00 (sign=0, exp=000, frac=0000)
    // Actually, 2.0 in ARM64 8-bit format is 0x10 (n=16, r=0: 16/16 * 2^0 = 1.0... need to recalculate)
    // 2.0 = 0x10 in 8-bit immediate format
    inst = ARM64_INST(R_FMOV, ARM64_REG(s1), ARM64_IMM(0x00));
    TEST_EQ(inst, 0x01, 0x10, 0x20, 0x1E);

    // 测试 fmov d1, #2.0 (imm8 = 0x00 for 2.0)
    inst = ARM64_INST(R_FMOV, ARM64_REG(d1), ARM64_IMM(0x00));
    TEST_EQ(inst, 0x01, 0x10, 0x60, 0x1E);

    // 测试 fmov d1, #4.0
    // imm8 = 0x10 表示 4.0
    inst = ARM64_INST(R_FMOV, ARM64_REG(d1), ARM64_IMM(0x10));
    TEST_EQ(inst, 0x01, 0x10, 0x62, 0x1E);

    // 测试 fmov d1, #1.0
    // 从实际编码 1e6e1001 反推，imm8 = 0x70
    inst = ARM64_INST(R_FMOV, ARM64_REG(d1), ARM64_IMM(0x70));
    TEST_EQ(inst, 0x01, 0x10, 0x6E, 0x1E);

    // FMOV d2, #-8.0
    // 0210741E
    inst = ARM64_INST(R_FMOV, ARM64_REG(d2), ARM64_IMM(-0x60));
    TEST_EQ(inst, 0x02, 0x10, 0x74, 0x1E);

    // fmadd d30, d31, d26, d24
    // 1f5a63fe -> FE 63 5A 1F
    inst = ARM64_INST(R_FMADD, ARM64_REG(d30), ARM64_REG(d31), ARM64_REG(d26), ARM64_REG(d24));
    TEST_EQ(inst, 0xFE, 0x63, 0x5A, 0x1F);
}


static void test_fmov_to_imm8() {
    uint8_t imm8;
    imm8 = arm64_fmov_double_to_imm8(1.0);
    assert(imm8 == 0x70);


    imm8 = arm64_fmov_double_to_imm8(4.0);
    assert(imm8 == 0x10);

    imm8 = arm64_fmov_double_to_imm8(8.0);
    assert(imm8 == 0x20);

    imm8 = arm64_fmov_double_to_imm8(-8.0);
    assert(imm8 == 0xA0);

    imm8 = arm64_fmov_double_to_imm8(-8.1);
    assert(imm8 == 0xFF);

    imm8 = arm64_fmov_double_to_imm8(-2.142);
    assert(imm8 == 0xFF);
}

static void test_branch_disp_range() {
    lir_op_t *op = NEW(lir_op_t);
    arm64_asm_inst_t *inst;

    // imm19 holds -2^18 to 2^18-1 instructions (1 MiB reach) and imm26 holds -2^25 to 2^25-1
    // (128 MiB reach). A displacement outside the field is rejected by the encoder instead of
    // being masked into another target.
    assert(arm64_branch_disp_fits(0, 19));
    assert(arm64_branch_disp_fits(ARM64_BRANCH_DISP_MAX(19), 19));
    assert(arm64_branch_disp_fits(ARM64_BRANCH_DISP_MIN(19), 19));
    assert(!arm64_branch_disp_fits(ARM64_BRANCH_DISP_MAX(19) + 1, 19));
    assert(!arm64_branch_disp_fits(ARM64_BRANCH_DISP_MIN(19) - 1, 19));

    assert(arm64_branch_disp_fits(0, 26));
    assert(arm64_branch_disp_fits(ARM64_BRANCH_DISP_MAX(26), 26));
    assert(arm64_branch_disp_fits(ARM64_BRANCH_DISP_MIN(26), 26));
    assert(!arm64_branch_disp_fits(ARM64_BRANCH_DISP_MAX(26) + 1, 26));
    assert(!arm64_branch_disp_fits(ARM64_BRANCH_DISP_MIN(26) - 1, 26));

    // beq at the farthest imm19 target: 0x547FFFE0 -> E0 FF 7F 54
    inst = ARM64_INST(R_BEQ, ARM64_IMM(4 * ARM64_BRANCH_DISP_MAX(19)));
    TEST_EQ(inst, 0xE0, 0xFF, 0x7F, 0x54);

    // cbz x0 at the farthest imm19 target: 0xB47FFFE0 -> E0 FF 7F B4
    inst = ARM64_INST(R_CBZ, ARM64_REG(x0), ARM64_IMM(4 * ARM64_BRANCH_DISP_MAX(19)));
    TEST_EQ(inst, 0xE0, 0xFF, 0x7F, 0xB4);

    // b and bl at the farthest imm26 target: 0x15FFFFFF / 0x95FFFFFF
    inst = ARM64_INST(R_B, ARM64_IMM(4 * ARM64_BRANCH_DISP_MAX(26)));
    TEST_EQ(inst, 0xFF, 0xFF, 0xFF, 0x15);

    inst = ARM64_INST(R_BL, ARM64_IMM(4 * ARM64_BRANCH_DISP_MAX(26)));
    TEST_EQ(inst, 0xFF, 0xFF, 0xFF, 0x95);
}

// 128 bit loads and stores of q registers, the expected bytes come from clang -target arm64-apple-macos
static void test_q_ldrstr() {
    lir_op_t *op = NEW(lir_op_t);
    arm64_asm_inst_t *inst;

    // ldr q16, [x1, #0xf0] (unsigned offset scaled by 16)
    inst = ARM64_INST(R_LDR, ARM64_REG(v16), ARM64_INDIRECT(x1, 240, 0, OWORD));
    TEST_EQ(inst, 0x30, 0x3C, 0xC0, 0x3D);

    // ldur q16, [x1, #-15] and stur q16, [x0, #-1]
    inst = ARM64_INST(R_LDR, ARM64_REG(v16), ARM64_INDIRECT(x1, -15, 0, OWORD));
    TEST_EQ(inst, 0x30, 0x10, 0xDF, 0x3C);
    inst = ARM64_INST(R_STR, ARM64_REG(v16), ARM64_INDIRECT(x0, -1, 0, OWORD));
    TEST_EQ(inst, 0x10, 0xF0, 0x9F, 0x3C);

    // post-index: ldr q16, [x1], #16 / str q16, [x0], #16 / ldr q3, [x29], #-256 / str q31, [sp], #255
    inst = ARM64_INST(R_LDR, ARM64_REG(v16), ARM64_INDIRECT(x1, 16, 2, OWORD));
    TEST_EQ(inst, 0x30, 0x04, 0xC1, 0x3C);
    inst = ARM64_INST(R_STR, ARM64_REG(v16), ARM64_INDIRECT(x0, 16, 2, OWORD));
    TEST_EQ(inst, 0x10, 0x04, 0x81, 0x3C);
    inst = ARM64_INST(R_LDR, ARM64_REG(v3), ARM64_INDIRECT(fp, -256, 2, OWORD));
    TEST_EQ(inst, 0xA3, 0x07, 0xD0, 0x3C);
    inst = ARM64_INST(R_STR, ARM64_REG(v31), ARM64_INDIRECT(sp, 255, 2, OWORD));
    TEST_EQ(inst, 0xFF, 0xF7, 0x8F, 0x3C);

    // register offset: ldr q0, [x0, x1] / str q0, [x0, x1] / ldr q31, [x30, x30] / str q31, [sp, x9]
    inst = ARM64_INST(R_LDR, ARM64_REG(v0), ARM64_REG_OFFSET(x0, x1, 0, 3, OWORD));
    TEST_EQ(inst, 0x00, 0x68, 0xE1, 0x3C);
    inst = ARM64_INST(R_STR, ARM64_REG(v0), ARM64_REG_OFFSET(x0, x1, 0, 3, OWORD));
    TEST_EQ(inst, 0x00, 0x68, 0xA1, 0x3C);
    inst = ARM64_INST(R_LDR, ARM64_REG(v31), ARM64_REG_OFFSET(lr, lr, 0, 3, OWORD));
    TEST_EQ(inst, 0xDF, 0x6B, 0xFE, 0x3C);
    inst = ARM64_INST(R_STR, ARM64_REG(v31), ARM64_REG_OFFSET(sp, x9, 0, 3, OWORD));
    TEST_EQ(inst, 0xFF, 0x6B, 0xA9, 0x3C);
}

static void test_pairs() {
    lir_op_t *op = NEW(lir_op_t);
    arm64_asm_inst_t *inst;

    // the offset counts registers: 4 bytes of w and s, 8 of x and d
    // ldp w0, w1, [x2, #4] / stp w3, w4, [sp, #-8] / ldp x0, x1, [x2, #504] / stp x3, x4, [sp, #-512]
    inst = ARM64_INST(R_LDP, ARM64_REG(w0), ARM64_REG(w1), ARM64_INDIRECT(x2, 4, 0, QWORD));
    TEST_EQ(inst, 0x40, 0x84, 0x40, 0x29);
    inst = ARM64_INST(R_STP, ARM64_REG(w3), ARM64_REG(w4), ARM64_INDIRECT(sp, -8, 0, QWORD));
    TEST_EQ(inst, 0xE3, 0x13, 0x3F, 0x29);
    inst = ARM64_INST(R_LDP, ARM64_REG(x0), ARM64_REG(x1), ARM64_INDIRECT(x2, 504, 0, OWORD));
    TEST_EQ(inst, 0x40, 0x84, 0x5F, 0xA9);
    inst = ARM64_INST(R_STP, ARM64_REG(x3), ARM64_REG(x4), ARM64_INDIRECT(sp, -512, 0, OWORD));
    TEST_EQ(inst, 0xE3, 0x13, 0x20, 0xA9);

    // ldp x29, x30, [sp], #16
    inst = ARM64_INST(R_LDP, ARM64_REG(fp), ARM64_REG(lr), ARM64_INDIRECT(sp, 16, 2, OWORD));
    TEST_EQ(inst, 0xFD, 0x7B, 0xC1, 0xA8);

    // ldp s0, s1, [x2, #252] / stp s2, s3, [x0, #-256] / ldp d0, d1, [x2, #8] / stp d2, d3, [x0, #-16]
    inst = ARM64_INST(R_LDP, ARM64_REG(s0), ARM64_REG(s1), ARM64_INDIRECT(x2, 252, 0, QWORD));
    TEST_EQ(inst, 0x40, 0x84, 0x5F, 0x2D);
    inst = ARM64_INST(R_STP, ARM64_REG(s2), ARM64_REG(s3), ARM64_INDIRECT(x0, -256, 0, QWORD));
    TEST_EQ(inst, 0x02, 0x0C, 0x20, 0x2D);
    inst = ARM64_INST(R_LDP, ARM64_REG(d0), ARM64_REG(d1), ARM64_INDIRECT(x2, 8, 0, OWORD));
    TEST_EQ(inst, 0x40, 0x84, 0x40, 0x6D);
    inst = ARM64_INST(R_STP, ARM64_REG(d2), ARM64_REG(d3), ARM64_INDIRECT(x0, -16, 0, OWORD));
    TEST_EQ(inst, 0x02, 0x0C, 0x3F, 0x6D);
}

int main(void) {
    setup();
    test_basic();
    test_q_ldrstr();
    test_pairs();
    test_fmov_to_imm8();
    test_branch_disp_range();
}
