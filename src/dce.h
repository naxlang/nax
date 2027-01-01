#ifndef NAX_SRC_DCE_H_
#define NAX_SRC_DCE_H_

#include "src/types.h"
#include "utils/slice.h"

/**
 * Dead code elimination. A closure that no live closure calls or takes the address of, and that no live vtable holds,
 * is taken out of m->closures: it skips cfg, ssa, register allocation and code generation, and gets no fndef, caller or
 * symbol entry. A global var that no live closure names goes as well. infer_modules leaves out what no code of the
 * program names, this is for what is gone from the program since, above all the callees inlined at every call.
 *
 * Runs on the LIR of every module, where every reference to a fn is a SYMBOL_LABEL operand and every reference to a
 * vtable or a global var a SYMBOL_VAR operand. The roots are main.main and every fn with #linkid (the runtime, the C
 * code of [links] and the asm of the runtime call those by name). A vtable is live when live code takes its address,
 * then every method in it is live.
 *
 * is_archive: also a #linkid fn no nax code names is a root, its callers are not known.
 */
void dce_modules(slice_t *modules, bool is_archive);

#endif // NAX_SRC_DCE_H_
