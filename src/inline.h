#ifndef NAX_SRC_INLINE_H_
#define NAX_SRC_INLINE_H_

#include "src/types.h"
#include "utils/slice.h"

/**
 * LIR level inlining.
 *
 * Runs after linear() of every module and before cfg() of any closure: the operations of a closure are still a plain
 * list, vars are not in ssa, the abi copies are not made. A direct call of an inlinable callee is replaced by a clone
 * of the callee's operations. The closures are processed callee first, so a callee has already inlined its own calls
 * when it is cloned.
 */
void inline_modules(slice_t *modules);

// after ssa_opt: the calls of #inline always asm become its lines
void inline_asm(closure_t *c);

#endif // NAX_SRC_INLINE_H_
