#include "register.h"
#include "arch/amd64.h"
#include "utils/helper.h"
#include <assert.h>
#include <ctype.h>

reg_t *reg_by_size[3][UINT8_MAX + 1][8];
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


// 0 for a register the allocator knows nothing of, such as rip
static int reg_class(lir_flag_t alloc_type) {
    return alloc_type == LIR_FLAG_ALLOC_INT ? 1 : alloc_type == LIR_FLAG_ALLOC_FLOAT ? 2
                                                                                     : 0;
}

reg_t *reg_find(lir_flag_t alloc_type, uint8_t index, size_t size) {
    if (size == 0 || size > ZWORD || (size & (size - 1)) != 0) {
        return NULL;
    }
    return reg_by_size[reg_class(alloc_type)][index][__builtin_ctzll(size)];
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

reg_t *reg_asm_named(char *arch, char *name) {
    if (arch) {
        return reg_find_asm(name);
    }
    bool is_float = (name[0] == 'F' && !str_equal(name, "FP")) || name[0] == 'V';
    return reg_asm_generic(name, is_float ? TYPE_FLOAT64 : TYPE_UINT64);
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

    assert(size > 0 && size <= ZWORD && (size & (size - 1)) == 0);
    reg_by_size[reg_class(alloc_type)][index][__builtin_ctz(size)] = reg;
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
