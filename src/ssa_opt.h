#ifndef NAX_SRC_SSA_OPT_H_
#define NAX_SRC_SSA_OPT_H_

#include "src/types.h"

/**
 * Scalar clean up on the ssa lir, before lower.
 *
 * - copy propagation: a var made by moving another var of the same register class is replaced by that var
 * - address folding: a memory operand whose base was made by `LEA [b + k]` or `ADD b, k` addresses `[b + k + off]`
 * - compare and branch: a bool made by a compare and only tested by a branch becomes a compare branch
 * - dead code: a pure op whose output nothing reads is removed
 *
 * The live sets of the blocks are computed again afterwards, the later passes read them. NAX_SSA_OPT=0 turns it off.
 */
void ssa_opt(closure_t *c);

// a pure op nothing reads goes, after lower and the peephole
void lir_dce(closure_t *c);

// a branch to a block that only jumps on goes straight to where it jumps, after the register allocator
void jump_thread(closure_t *c);

#endif // NAX_SRC_SSA_OPT_H_
