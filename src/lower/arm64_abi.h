#ifndef NAX_ARM64_ABI_H
#define NAX_ARM64_ABI_H

#include "src/lir.h"
#include "src/lower/abi.h"

// the registers the convention returns an aggregate of type t in, false when it returns it through memory
bool arm64_abi_parts(type_t t, abi_parts_t *out);

bool arm64_result_by_ref(type_t t);

linked_t *arm64_lower_call(closure_t *c, lir_op_t *op);

linked_t *arm64_lower_fn_begin(closure_t *c, lir_op_t *op);

linked_t *arm64_lower_return(closure_t *c, lir_op_t *op);

#endif//NAX_ARM64_ABI_H