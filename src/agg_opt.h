#ifndef NAX_SRC_AGG_OPT_H_
#define NAX_SRC_AGG_OPT_H_

#include "src/types.h"

/**
 * Scalar replacement of the aggregates a closure keeps on its stack (docs/inline_design.md 4.6).
 *
 * Runs on the linear lir, before cfg, so vars are not in ssa. A stack aggregate whose address never leaves the
 * function (only scalar loads and stores, and copies to and from other memory, go through it) becomes one var per
 * scalar field, and the copies become moves of those vars. The register allocator then keeps them in registers.
 */
void agg_opt(closure_t *c);

/**
 * Marks in bytes[0, size) the padding of t laid at base: the bytes no field of t holds, which a copy of t need not
 * carry. bytes of fields are left as they are.
 */
void agg_mark_padding(type_t t, bool *bytes, int64_t size);

#endif // NAX_SRC_AGG_OPT_H_
