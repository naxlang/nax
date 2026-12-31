#include "riscv64.h"
#include "src/register/register.h"
#include "utils/slice.h"
#include "utils/type.h"
#include <stdio.h>

// General-purpose registers (x0-x31)
reg_t *r_x0, *r_x1, *r_x2, *r_x3, *r_x4, *r_x5, *r_x6, *r_x7;
reg_t *r_x8, *r_x9, *r_x10, *r_x11, *r_x12, *r_x13, *r_x14, *r_x15;
reg_t *r_x16, *r_x17, *r_x18, *r_x19, *r_x20, *r_x21, *r_x22, *r_x23;
reg_t *r_x24, *r_x25, *r_x26, *r_x27, *r_x28, *r_x29, *r_x30, *r_x31;

// 32-bit aliases for general-purpose registers
reg_t *r_x0w, *r_x1w, *r_x2w, *r_x3w, *r_x4w, *r_x5w, *r_x6w, *r_x7w;
reg_t *r_x8w, *r_x9w, *r_x10w, *r_x11w, *r_x12w, *r_x13w, *r_x14w, *r_x15w;
reg_t *r_x16w, *r_x17w, *r_x18w, *r_x19w, *r_x20w, *r_x21w, *r_x22w, *r_x23w;
reg_t *r_x24w, *r_x25w, *r_x26w, *r_x27w, *r_x28w, *r_x29w, *r_x30w, *r_x31w;

// Special registers (aliases for general-purpose registers or dedicated)
reg_t *r_zero; // Hardwired zero (alias for x0)
reg_t *r_ra; // Return address (alias for x1)
reg_t *r_sp; // Stack pointer (alias for x2)
reg_t *r_gp; // Global pointer (alias for x3)
reg_t *r_tp; // Thread pointer (alias for x4)
reg_t *r_fp; // Frame pointer (alias for x8/s0)
reg_t *r_pc; // Program counter (not a GPR, but essential)

// Floating-point registers (f0-f31 for double-precision, also used for single-precision)
reg_t *r_f0, *r_f1, *r_f2, *r_f3, *r_f4, *r_f5, *r_f6, *r_f7;
reg_t *r_f8, *r_f9, *r_f10, *r_f11, *r_f12, *r_f13, *r_f14, *r_f15;
reg_t *r_f16, *r_f17, *r_f18, *r_f19, *r_f20, *r_f21, *r_f22, *r_f23;
reg_t *r_f24, *r_f25, *r_f26, *r_f27, *r_f28, *r_f29, *r_f30, *r_f31;

// 32-bit aliases for floating-point registers
reg_t *r_f0s, *r_f1s, *r_f2s, *r_f3s, *r_f4s, *r_f5s, *r_f6s, *r_f7s;
reg_t *r_f8s, *r_f9s, *r_f10s, *r_f11s, *r_f12s, *r_f13s, *r_f14s, *r_f15s;
reg_t *r_f16s, *r_f17s, *r_f18s, *r_f19s, *r_f20s, *r_f21s, *r_f22s, *r_f23s;
reg_t *r_f24s, *r_f25s, *r_f26s, *r_f27s, *r_f28s, *r_f29s, *r_f30s, *r_f31s;

/**
 * The register of a generic asm register: R0..R4 are t0..t4, R5..R8 are a0..a3, S0..S8 are s1..s9,
 * F0..F7 are ft0..ft7 and F8..F11 are fa0..fa3. NULL outside this table.
 */
reg_t *riscv64_reg_asm(char *name, type_kind kind) {
    if (str_equal(name, "SP")) {
        return r_x2;
    }
    if (str_equal(name, "FP")) {
        return r_x8;
    }

    static int8_t r_table[] = {5, 6, 7, 28, 29, 10, 11, 12, 13};
    static int8_t s_table[] = {9, 18, 19, 20, 21, 22, 23, 24, 25};
    static int8_t f_table[] = {0, 1, 2, 3, 4, 5, 6, 7, 10, 11, 12, 13};
    int n = atoi(name + 1);
    int index = -1;
    if (name[0] == 'R' && n < 9) {
        index = r_table[n];
    } else if (name[0] == 'S' && n < 9) {
        index = s_table[n];
    } else if (name[0] == 'F' && n < 12) {
        index = f_table[n];
    }

    if (index < 0) {
        return NULL;
    }
    return reg_select(index, kind);
}

void riscv64_reg_init() {
    // General-purpose registers initialization
    // ABI Name | Register | Description | Saver | Allocatable ID (0 if not allocatable or special)
    r_x0 = reg_new("zero", 0, 0, QWORD, 0);
    r_zero = r_x0; // zero: Hard-wired zero
    r_x1 = reg_new("ra", 1, 0, QWORD, 0);
    r_ra = r_x1; // ra: Return address (Caller)
    r_x2 = reg_new("sp", 2, 0, QWORD, 0);
    r_sp = r_x2; // sp: Stack pointer (Callee)
    r_x3 = reg_new("gp", 3, 0, QWORD, 0);
    r_gp = r_x3; // gp: Global pointer
    r_x4 = reg_new("tp", 4, 0, QWORD, 0);
    r_tp = r_x4; // tp: Thread pointer

    r_x5 = reg_new("t0", 5, LIR_FLAG_ALLOC_INT, QWORD, 1); // t0: Temporary (Caller)
    r_x6 = reg_new("t1", 6, LIR_FLAG_ALLOC_INT, QWORD, 2); // t1: Temporary (Caller)
    r_x7 = reg_new("t2", 7, LIR_FLAG_ALLOC_INT, QWORD, 3); // t2: Temporary (Caller)

    r_x8 = reg_new("s0", 8, 0, QWORD, 0);
    r_fp = r_x8; // s0/fp: Saved register/frame pointer (Callee)

    r_x9 = reg_new("s1", 9, LIR_FLAG_ALLOC_INT, QWORD, 4); // s1: Saved register (Callee)
    r_x9->flag |= FLAG(LIR_FLAG_CALLEE_SAVED);

    r_x10 = reg_new("a0", 10, LIR_FLAG_ALLOC_INT, QWORD, 5); // a0: Function argument/return value (Caller)
    r_x11 = reg_new("a1", 11, LIR_FLAG_ALLOC_INT, QWORD, 6); // a1: Function argument/return value (Caller)
    r_x12 = reg_new("a2", 12, LIR_FLAG_ALLOC_INT, QWORD, 7); // a2: Function argument (Caller)
    r_x13 = reg_new("a3", 13, LIR_FLAG_ALLOC_INT, QWORD, 8); // a3: Function argument (Caller)
    r_x14 = reg_new("a4", 14, LIR_FLAG_ALLOC_INT, QWORD, 9); // a4: Function argument (Caller)
    r_x15 = reg_new("a5", 15, LIR_FLAG_ALLOC_INT, QWORD, 10); // a5: Function argument (Caller)
    r_x16 = reg_new("a6", 16, LIR_FLAG_ALLOC_INT, QWORD, 11); // a6: Function argument (Caller)
    r_x17 = reg_new("a7", 17, LIR_FLAG_ALLOC_INT, QWORD, 12); // a7: Function argument (Caller)

    r_x18 = reg_new("s2", 18, LIR_FLAG_ALLOC_INT, QWORD, 13); // s2: Saved register (Callee)
    r_x18->flag |= FLAG(LIR_FLAG_CALLEE_SAVED);
    r_x19 = reg_new("s3", 19, LIR_FLAG_ALLOC_INT, QWORD, 14); // s3: Saved register (Callee)
    r_x19->flag |= FLAG(LIR_FLAG_CALLEE_SAVED);
    r_x20 = reg_new("s4", 20, LIR_FLAG_ALLOC_INT, QWORD, 15); // s4: Saved register (Callee)
    r_x20->flag |= FLAG(LIR_FLAG_CALLEE_SAVED);
    r_x21 = reg_new("s5", 21, LIR_FLAG_ALLOC_INT, QWORD, 16); // s5: Saved register (Callee)
    r_x21->flag |= FLAG(LIR_FLAG_CALLEE_SAVED);
    r_x22 = reg_new("s6", 22, LIR_FLAG_ALLOC_INT, QWORD, 17); // s6: Saved register (Callee)
    r_x22->flag |= FLAG(LIR_FLAG_CALLEE_SAVED);
    r_x23 = reg_new("s7", 23, LIR_FLAG_ALLOC_INT, QWORD, 18); // s7: Saved register (Callee)
    r_x23->flag |= FLAG(LIR_FLAG_CALLEE_SAVED);
    r_x24 = reg_new("s8", 24, LIR_FLAG_ALLOC_INT, QWORD, 19); // s8: Saved register (Callee)
    r_x24->flag |= FLAG(LIR_FLAG_CALLEE_SAVED);
    r_x25 = reg_new("s9", 25, LIR_FLAG_ALLOC_INT, QWORD, 20); // s9: Saved register (Callee)
    r_x25->flag |= FLAG(LIR_FLAG_CALLEE_SAVED);
    r_x26 = reg_new("s10", 26, LIR_FLAG_ALLOC_INT, QWORD, 21); // s10: Saved register (Callee)
    r_x26->flag |= FLAG(LIR_FLAG_CALLEE_SAVED);
    r_x27 = reg_new("s11", 27, LIR_FLAG_ALLOC_INT, QWORD, 0); // current coroutine
    r_x27->flag |= FLAG(LIR_FLAG_CALLEE_SAVED);

    r_x28 = reg_new("t3", 28, LIR_FLAG_ALLOC_INT, QWORD, 22); // t3: Temporary (Caller)
    r_x29 = reg_new("t4", 29, LIR_FLAG_ALLOC_INT, QWORD, 23); // t4: Temporary (Caller)
    r_x30 = reg_new("t5", 30, LIR_FLAG_ALLOC_INT, QWORD, 24); // t5: Temporary (Caller)
    r_x31 = reg_new("t6", 31, LIR_FLAG_ALLOC_INT, QWORD, 25); // t6: Temporary (Caller)

    // 32-bit general-purpose registers initialization
    r_x0w = reg_new("zerow", 0, 0, DWORD, 0);
    r_x1w = reg_new("raw", 1, 0, DWORD, 0);
    r_x2w = reg_new("spw", 2, 0, DWORD, 0);
    r_x3w = reg_new("gpw", 3, 0, DWORD, 0);
    r_x4w = reg_new("tpw", 4, 0, DWORD, 0);
    r_x5w = reg_new("t0w", 5, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x6w = reg_new("t1w", 6, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x7w = reg_new("t2w", 7, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x8w = reg_new("s0w", 8, 0, DWORD, 0);
    r_x9w = reg_new("s1w", 9, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x10w = reg_new("a0w", 10, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x11w = reg_new("a1w", 11, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x12w = reg_new("a2w", 12, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x13w = reg_new("a3w", 13, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x14w = reg_new("a4w", 14, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x15w = reg_new("a5w", 15, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x16w = reg_new("a6w", 16, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x17w = reg_new("a7w", 17, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x18w = reg_new("s2w", 18, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x19w = reg_new("s3w", 19, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x20w = reg_new("s4w", 20, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x21w = reg_new("s5w", 21, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x22w = reg_new("s6w", 22, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x23w = reg_new("s7w", 23, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x24w = reg_new("s8w", 24, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x25w = reg_new("s9w", 25, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x26w = reg_new("s10w", 26, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x27w = reg_new("s11w", 27, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x28w = reg_new("t3w", 28, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x29w = reg_new("t4w", 29, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x30w = reg_new("t5w", 30, LIR_FLAG_ALLOC_INT, DWORD, 0);
    r_x31w = reg_new("t6w", 31, LIR_FLAG_ALLOC_INT, DWORD, 0);

    // Program Counter (not a GPR, but essential for control flow)
    r_pc = reg_new("pc", -1, 0, QWORD, 0); // Using -1 as a conventional ID for PC

    // Floating-point registers initialization (f0-f31)
    // ABI Name | Register | Description | Saver | Allocatable ID (offset by RISCV64_ALLOC_INT_REG_COUNT)
    int f_offset = RISCV64_ALLOC_INT_REG_COUNT;

    r_f0 = reg_new("ft0", 0, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 1); // FP temporary (Caller)
    r_f1 = reg_new("ft1", 1, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 2); // FP temporary (Caller)
    r_f2 = reg_new("ft2", 2, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 3); // FP temporary (Caller)
    r_f3 = reg_new("ft3", 3, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 4); // FP temporary (Caller)
    r_f4 = reg_new("ft4", 4, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 5); // FP temporary (Caller)
    r_f5 = reg_new("ft5", 5, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 6); // FP temporary (Caller)
    r_f6 = reg_new("ft6", 6, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 7); // FP temporary (Caller)
    r_f7 = reg_new("ft7", 7, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 8); // FP temporary (Caller)

    r_f8 = reg_new("fs0", 8, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 9); // FP saved register (Callee)
    r_f8->flag |= FLAG(LIR_FLAG_CALLEE_SAVED);
    r_f9 = reg_new("fs1", 9, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 10); // FP saved register (Callee)
    r_f9->flag |= FLAG(LIR_FLAG_CALLEE_SAVED);

    r_f10 = reg_new("fa0", 10, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 11); // FP argument/return value (Caller)
    r_f11 = reg_new("fa1", 11, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 12); // FP argument/return value (Caller)
    r_f12 = reg_new("fa2", 12, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 13); // FP argument (Caller)
    r_f13 = reg_new("fa3", 13, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 14); // FP argument (Caller)
    r_f14 = reg_new("fa4", 14, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 15); // FP argument (Caller)
    r_f15 = reg_new("fa5", 15, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 16); // FP argument (Caller)
    r_f16 = reg_new("fa6", 16, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 17); // FP argument (Caller)
    r_f17 = reg_new("fa7", 17, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 18); // FP argument (Caller)

    r_f18 = reg_new("fs2", 18, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 19); // FP saved register (Callee)
    r_f18->flag |= FLAG(LIR_FLAG_CALLEE_SAVED);
    r_f19 = reg_new("fs3", 19, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 20); // FP saved register (Callee)
    r_f19->flag |= FLAG(LIR_FLAG_CALLEE_SAVED);
    r_f20 = reg_new("fs4", 20, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 21); // FP saved register (Callee)
    r_f20->flag |= FLAG(LIR_FLAG_CALLEE_SAVED);
    r_f21 = reg_new("fs5", 21, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 22); // FP saved register (Callee)
    r_f21->flag |= FLAG(LIR_FLAG_CALLEE_SAVED);
    r_f22 = reg_new("fs6", 22, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 23); // FP saved register (Callee)
    r_f22->flag |= FLAG(LIR_FLAG_CALLEE_SAVED);
    r_f23 = reg_new("fs7", 23, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 24); // FP saved register (Callee)
    r_f23->flag |= FLAG(LIR_FLAG_CALLEE_SAVED);
    r_f24 = reg_new("fs8", 24, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 25); // FP saved register (Callee)
    r_f24->flag |= FLAG(LIR_FLAG_CALLEE_SAVED);
    r_f25 = reg_new("fs9", 25, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 26); // FP saved register (Callee)
    r_f25->flag |= FLAG(LIR_FLAG_CALLEE_SAVED);
    r_f26 = reg_new("fs10", 26, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 27); // FP saved register (Callee)
    r_f26->flag |= FLAG(LIR_FLAG_CALLEE_SAVED);
    r_f27 = reg_new("fs11", 27, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 28); // FP saved register (Callee)
    r_f27->flag |= FLAG(LIR_FLAG_CALLEE_SAVED);

    r_f28 = reg_new("ft8", 28, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 29); // FP temporary (Caller)
    r_f29 = reg_new("ft9", 29, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 30); // FP temporary (Caller)
    r_f30 = reg_new("ft10", 30, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 31); // FP temporary (Caller)
    r_f31 = reg_new("ft11", 31, LIR_FLAG_ALLOC_FLOAT, QWORD, f_offset + 32); // FP temporary (Caller)

    // the same registers with an f32, asm finds the ones above by the name
    r_f0s = reg_new("ft0", 0, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f1s = reg_new("ft1", 1, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f2s = reg_new("ft2", 2, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f3s = reg_new("ft3", 3, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f4s = reg_new("ft4", 4, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f5s = reg_new("ft5", 5, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f6s = reg_new("ft6", 6, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f7s = reg_new("ft7", 7, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f8s = reg_new("fs0", 8, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f9s = reg_new("fs1", 9, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f10s = reg_new("fa0", 10, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f11s = reg_new("fa1", 11, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f12s = reg_new("fa2", 12, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f13s = reg_new("fa3", 13, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f14s = reg_new("fa4", 14, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f15s = reg_new("fa5", 15, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f16s = reg_new("fa6", 16, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f17s = reg_new("fa7", 17, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f18s = reg_new("fs2", 18, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f19s = reg_new("fs3", 19, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f20s = reg_new("fs4", 20, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f21s = reg_new("fs5", 21, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f22s = reg_new("fs6", 22, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f23s = reg_new("fs7", 23, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f24s = reg_new("fs8", 24, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f25s = reg_new("fs9", 25, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f26s = reg_new("fs10", 26, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f27s = reg_new("fs11", 27, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f28s = reg_new("ft8", 28, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f29s = reg_new("ft9", 29, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f30s = reg_new("ft10", 30, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
    r_f31s = reg_new("ft11", 31, LIR_FLAG_ALLOC_FLOAT, DWORD, 0);
}
