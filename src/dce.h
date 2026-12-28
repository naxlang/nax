#ifndef NAX_SRC_DCE_H_
#define NAX_SRC_DCE_H_

#include "src/types.h"
#include "utils/slice.h"

/**
 * Function level dead code elimination. A closure that no live closure calls or takes the address of, and that
 * no live vtable holds, is taken out of m->closures: it skips cfg, ssa, register allocation and code generation,
 * and gets no fndef, caller or symbol entry.
 *
 * Runs on the LIR of every module after linear(), where every reference to a fn is a SYMBOL_LABEL operand and every
 * reference to a vtable a SYMBOL_VAR operand. The roots are main.main and every fn with #linkid (the runtime, the C
 * code of [links] and the asm of the runtime call those by name). A vtable is live when live code takes its address,
 * then every method in it is live.
 *
 * is_archive: also a #linkid fn no nax code names is a root, its callers are not known.
 * final: the last pass, the asm symbols of removed closures that live code references go into the module's
 * asm_global_symbols.
 */
void dce_modules(slice_t *modules, bool is_archive, bool final);

#endif // NAX_SRC_DCE_H_
