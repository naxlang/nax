#include "register.h"
#include "arch/amd64.h"
#include "utils/helper.h"
#include <assert.h>
#include <ctype.h>

table_t *reg_table; // 根据 index 和 size 定位具体的寄存器
slice_t *regs;
reg_t *alloc_regs[UINT8_MAX];

reg_t *reg_select(uint8_t index, type_kind imm_kind) {
    assert(is_number(imm_kind) || TYPE_ANYPTR);
    lir_flag_t alloc_type = type_kind_trans_alloc(imm_kind);
    uint8_t size = type_kind_sizeof(imm_kind);

    // arm64 平台中通用寄存器最小为 4byte, 就是 wn 中
    if (BUILD_ARCH == ARCH_ARM64 && size < DWORD) {
        size = DWORD;
    }

    if (BUILD_ARCH == ARCH_RISCV64 && size < QWORD) {
        size = DWORD;
    }

    return reg_find(alloc_type, index, size);
}

reg_t *reg_select2(uint8_t index, lir_flag_t alloc_type, uint8_t size) {
    if (BUILD_ARCH == ARCH_ARM64 && size < DWORD) {
        size = DWORD;
    }

    if (BUILD_ARCH == ARCH_RISCV64 && size < QWORD) {
        size = DWORD;
    }

    return reg_find(alloc_type, index, size);
}


char *reg_table_key(lir_flag_t alloc_type, uint8_t index, uint8_t size) {
    int64_t int_key = (int64_t) index << 8;
    int64_t alloc_type_flag = (int64_t) alloc_type << 16;
    int_key |= alloc_type_flag;
    int_key |= size;
    return itoa(int_key);
}

reg_t *reg_find(lir_flag_t alloc_type, uint8_t index, size_t size) {
    return table_get(reg_table, reg_table_key(alloc_type, index, size));
}

/**
 * The register of the build arch named by an asm arch register such as RAX or X9, NULL when there is none
 */
reg_t *reg_find_asm(char *name) {
    char *lower = strdup(name);
    for (char *c = lower; *c; ++c) {
        *c = (char) tolower(*c);
    }

    if (BUILD_ARCH == ARCH_ARM64 && str_equal(lower, "lr")) {
        lower = "x30";
    } else if (BUILD_ARCH == ARCH_ARM64 && str_equal(lower, "fp")) {
        lower = "x29";
    }

    for (int i = 0; i < regs->count; ++i) {
        reg_t *reg = regs->take[i];
        if (str_equal(reg->name, lower)) {
            return reg;
        }
    }
    return NULL;
}

reg_t *reg_abi_param(type_kind kind, int ints, int floats) {
    bool fp = is_float(kind);
    if (BUILD_ARCH == ARCH_ARM64) {
        int n = fp ? floats : ints;
        return n < 8 ? reg_select(n, kind) : NULL;
    }

    // a0..a7 and fa0..fa7 are x10..x17 and f10..f17
    if (BUILD_ARCH == ARCH_RISCV64) {
        int n = fp ? floats : ints;
        return n < 8 ? reg_select(10 + n, kind) : NULL;
    }

    // windows counts the parameters of both kinds together: rcx, rdx, r8, r9 or xmm0..xmm3 by position
    if (BUILD_OS == OS_WINDOWS) {
        static uint8_t win_ints[] = {1, 2, 8, 9};
        int position = ints + floats;
        if (position >= 4) {
            return NULL;
        }
        return reg_select(fp ? position : win_ints[position], kind);
    }

    // rdi, rsi, rdx, rcx, r8, r9 and xmm0..xmm7
    static uint8_t sysv_ints[] = {7, 6, 2, 1, 8, 9};
    if (fp) {
        return floats < 8 ? reg_select(floats, kind) : NULL;
    }
    return ints < 6 ? reg_select(sysv_ints[ints], kind) : NULL;
}

reg_t *reg_find_fixed(char *constraint) {
    char *dot = strchr(constraint, '.');
    return dot ? reg_find_asm(dot + 1) : NULL;
}

reg_t *reg_new(char *name, uint8_t index, lir_flag_t alloc_type, uint8_t size, uint8_t reg_id) {
    reg_t *reg = NEW(reg_t);
    reg->name = name;
    reg->index = index;
    reg->flag |= FLAG(alloc_type);
    reg->size = size;
    reg->alloc_id = reg_id; // 0 表示未分配

    if (reg_id > 0) {
        alloc_regs[reg_id] = reg;
    }

    table_set(reg_table, reg_table_key(alloc_type, index, size), reg);
    slice_push(regs, reg);
    return reg;
}

lir_flag_t type_kind_trans_alloc(type_kind kind) {
    if (is_float(kind) || is_vector(kind)) {
        return LIR_FLAG_ALLOC_FLOAT;
    }

    return LIR_FLAG_ALLOC_INT;
}

reg_t *covert_alloc_reg(reg_t *reg) {
    if (reg->flag & FLAG(LIR_FLAG_ALLOC_FLOAT)) {
        if (BUILD_ARCH == ARCH_RISCV64) {
            return reg_find(LIR_FLAG_ALLOC_FLOAT, reg->index, QWORD);
        } else {
            return reg_find(LIR_FLAG_ALLOC_FLOAT, reg->index, OWORD);
        }
    }

    if (BUILD_ARCH == ARCH_AMD64 && strstr(reg->name, ah->name)) {
        return reg_find(LIR_FLAG_ALLOC_INT, rax->index, QWORD);
    }

    return reg_find(LIR_FLAG_ALLOC_INT, reg->index, QWORD);
}
