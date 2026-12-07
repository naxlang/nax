#ifndef NAX_SRC_MACRO_EXPAND_H_
#define NAX_SRC_MACRO_EXPAND_H_

#include "src/ast.h"

/**
 * Expands every user macro call of the module. Runs after all modules are parsed and before the
 * analyzer, so the analyzer and later passes only see ordinary code. module_table maps an import's
 * module key to its module, for @alias.name calls.
 */
void macro_expand(module_t *m, table_t *module_table);

/**
 * Runs the encoding macro of a RAW_ASM op on the registers its operands got. label_offset is the
 * distance in bytes from the op to its label. count is the length the code must have, 0 on the first
 * pass, and is set to the length of the returned code.
 */
uint8_t *macro_encode(lir_op_t *op, int64_t label_offset, uint64_t *count);

#endif //NAX_SRC_MACRO_EXPAND_H_
