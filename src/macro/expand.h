#ifndef NAX_SRC_MACRO_EXPAND_H_
#define NAX_SRC_MACRO_EXPAND_H_

#include "src/ast.h"

/**
 * Expands every user macro call of the module. Runs after all modules are parsed and before the
 * analyzer, so the analyzer and later passes only see ordinary code. module_table maps an import's
 * module key to its module, for @alias.name calls.
 */
void macro_expand(module_t *m, table_t *module_table);

#endif //NAX_SRC_MACRO_EXPAND_H_
