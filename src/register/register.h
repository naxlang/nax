#ifndef NAX_SRC_REGISTER_REGISTER_H_
#define NAX_SRC_REGISTER_REGISTER_H_

#include "arch/amd64.h"
#include "arch/arm64.h"
#include "arch/riscv64.h"
#include "src/ast.h"
#include "src/build/config.h"
#include "src/types.h"
#include "utils/helper.h"
#include "utils/slice.h"
#include "utils/table.h"
#include "utils/type.h"

// -------- reg start -----------
extern reg_t *reg_by_size[3][UINT8_MAX + 1][8]; // reg_class, index, log2 of the size
extern slice_t *regs;
extern reg_t *alloc_regs[UINT8_MAX];

static inline void reg_init() {
    memset(reg_by_size, 0, sizeof(reg_by_size));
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

// the bytes of a hardware vector register in fn: 16, 32 for x86-64-v3 and 64 for x86-64-v4. An asm that hands an inst a
// wider vector is code for a CPU with such registers, all of it uses them
static inline int64_t reg_vector_bytes(ast_fndef_t *fn) {
    int64_t bytes = BUILD_CPU == 4 ? ZWORD : BUILD_CPU == 3 ? YWORD : OWORD;
    return max(bytes, fn->asm_vector_bytes);
}

// the hardware registers a value of kind takes, a vector wider than one register takes several
static inline int64_t reg_vector_parts(ast_fndef_t *fn, type_kind kind) {
    if (!is_vector(kind) || vector_bytes(kind) <= reg_vector_bytes(fn)) {
        return 1;
    }
    return vector_bytes(kind) / reg_vector_bytes(fn);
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

reg_t *reg_select(uint8_t index, type_kind imm_kind);

reg_t *reg_select2(uint8_t index, lir_flag_t alloc_type, uint8_t size);

reg_t *reg_find(lir_flag_t alloc_type, uint8_t index, size_t size);

reg_t *reg_find_asm(char *name);

// the hardware register an asm register names, R5 and arm64.X5 are the same one. NULL outside the register table
reg_t *reg_asm_named(char *arch, char *name);

// the register of a fixed register constraint such as amd64.RAX, NULL for the other constraints
reg_t *reg_find_fixed(char *constraint);

reg_t *covert_alloc_reg(reg_t *reg);

reg_t *reg_new(char *name, uint8_t index, lir_flag_t alloc_type, uint8_t size, uint8_t reg_id);

lir_flag_t type_kind_trans_alloc(type_kind kind);

#endif //NAX_SRC_REGISTER_REGISTER_H_
