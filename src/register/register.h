#ifndef NAX_SRC_REGISTER_REGISTER_H_
#define NAX_SRC_REGISTER_REGISTER_H_

#include "arch/amd64.h"
#include "arch/arm64.h"
#include "arch/riscv64.h"
#include "src/build/config.h"
#include "src/types.h"
#include "utils/helper.h"
#include "utils/slice.h"
#include "utils/table.h"
#include "utils/type.h"

// -------- reg start -----------
extern table_t *reg_table; // 根据 index 和 size 定位具体的寄存器
extern slice_t *regs;
extern reg_t *alloc_regs[UINT8_MAX];

static inline void reg_init() {
    reg_table = table_new();
    regs = slice_new();
    memset(alloc_regs, 0, sizeof(alloc_regs));

    if (BUILD_ARCH == ARCH_AMD64) {
        return amd64_reg_init();
    } else if (BUILD_ARCH == ARCH_ARM64) {
        return arm64_reg_init();
    } else if (BUILD_ARCH == ARCH_RISCV64) {
        return riscv64_reg_init();
    }

    assertf(false, "not support arch %d", BUILD_ARCH);
}

/**
 * The register a generic asm register such as R0 names on the build arch, NULL outside its table
 */
static inline reg_t *reg_asm_generic(char *name, type_kind kind) {
    if (BUILD_ARCH == ARCH_AMD64) {
        return amd64_reg_asm(name, kind);
    } else if (BUILD_ARCH == ARCH_ARM64) {
        return arm64_reg_asm(name, kind);
    } else if (BUILD_ARCH == ARCH_RISCV64) {
        return riscv64_reg_asm(name, kind);
    }
    return NULL;
}

// the bytes of a hardware vector register: 16, 32 for x86-64-v3 and 64 for x86-64-v4
static inline int64_t reg_vector_bytes() {
    if (BUILD_ARCH == ARCH_AMD64 && BUILD_CPU >= 3) {
        return BUILD_CPU == 4 ? ZWORD : YWORD;
    }
    return OWORD;
}

// the hardware registers a value of kind takes, a vector wider than one register takes several
static inline int64_t reg_vector_parts(type_kind kind) {
    if (!is_vector(kind) || vector_bytes(kind) <= reg_vector_bytes()) {
        return 1;
    }
    return vector_bytes(kind) / reg_vector_bytes();
}

static inline uint8_t alloc_reg_count() {
    if (BUILD_ARCH == ARCH_AMD64) {
        return AMD64_ALLOC_REG_COUNT;
    } else if (BUILD_ARCH == ARCH_ARM64) {
        if (BUILD_OS == OS_DARWIN) {
            return DARWIN_ARM64_ALLOC_REG_COUNT;
        } else {
            return ARM64_ALLOC_REG_COUNT;
        }
    } else if (BUILD_ARCH == ARCH_RISCV64) {
        return RISCV64_ALLOC_REG_COUNT;
    }

    assertf(false, "not support arch %d", BUILD_ARCH);
    exit(1);
}

char *reg_table_key(lir_flag_t alloc_type, uint8_t index, uint8_t size);

reg_t *reg_select(uint8_t index, type_kind imm_kind);

reg_t *reg_select2(uint8_t index, lir_flag_t alloc_type, uint8_t size);

reg_t *reg_find(lir_flag_t alloc_type, uint8_t index, size_t size);

reg_t *reg_find_asm(char *name);

// the register of a fixed register constraint such as amd64.RAX, NULL for the other constraints
reg_t *reg_find_fixed(char *constraint);

/**
 * The register a parameter of kind arrives in by the abi of the build target, ints and floats parameters
 * of each kind come before it. NULL when it arrives on the stack
 */
reg_t *reg_abi_param(type_kind kind, int ints, int floats);

reg_t *covert_alloc_reg(reg_t *reg);

reg_t *reg_new(char *name, uint8_t index, lir_flag_t alloc_type, uint8_t size, uint8_t reg_id);

lir_flag_t type_kind_trans_alloc(type_kind kind);

#endif //NAX_SRC_REGISTER_REGISTER_H_
