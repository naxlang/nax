#ifndef NAX_SRC_SSA_OPT_H_
#define NAX_SRC_SSA_OPT_H_

#include "src/types.h"

/**
 * Scalar clean up on the ssa lir, before lower.
 *
 * - copy propagation: a var made by moving another var of the same register class is replaced by that var
 * - immediates: a var made by moving an integer immediate is the immediate in the ops that take one; a 64 bit
 *   multiply by a power of two is a shift
 * - address folding: a memory operand whose base was made by `LEA [b + k]` or `ADD b, k` addresses `[b + k + off]`
 * - store forwarding: a load of bytes a store or a load of the same base came before takes that value
 * - `&&` / `||` joins: a pred that brings a known value goes straight to the target it decides
 * - compare and branch: a bool made by a compare and only tested by a branch becomes a compare branch
 * - dead code: a pure op whose output nothing reads is removed
 * - zero stores: a run of them to one base is stored in words
 * - arm64: nrvo, aggregate args by reference and call results written in place (marks lowering reads)
 *
 * The live sets of the blocks are computed again afterwards, the later passes read them.
 */
void ssa_opt(closure_t *c);

// a pure op nothing reads goes, after lower and the peephole
void lir_dce(closure_t *c);

#endif // NAX_SRC_SSA_OPT_H_
