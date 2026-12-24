#ifndef NAX_ARM64_ABI_H
#define NAX_ARM64_ABI_H

#include "src/lir.h"

bool arm64_result_by_ref(type_t t);

linked_t *arm64_lower_call(closure_t *c, lir_op_t *op);

linked_t *arm64_lower_fn_begin(closure_t *c, lir_op_t *op);

linked_t *arm64_lower_return(closure_t *c, lir_op_t *op);

#endif//NAX_ARM64_ABI_H