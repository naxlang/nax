#include "src/lir.h"
#include "tests/test.h"

// every floor/ceil/trunc/round/sqrt call of main.x is one instruction on arm64, other targets keep the libm call
// (floors and floors64 are #inline never: an inlined fn is dropped before lower, its own ops still name the call)
static int libm_calls(char *name) {
    symbol_t *symbol = symbol_table_get_noref(name);
    assert_true(symbol && symbol->type == SYMBOL_FN);
    closure_t *c = ((ast_fndef_t *) symbol->ast_value)->closure;
    int n = 0;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = node->value;
            if (lir_op_call(op) && op->first->assert_type == LIR_OPERAND_SYMBOL_LABEL) {
                char *ident = ((lir_symbol_label_t *) op->first->value)->ident;
                if (str_equal(ident, "floorf") || str_equal(ident, "ceilf") || str_equal(ident, "roundf") ||
                    str_equal(ident, "truncf") || str_equal(ident, "sqrtf") || str_equal(ident, "floor") ||
                    str_equal(ident, "ceil") || str_equal(ident, "round") || str_equal(ident, "trunc") ||
                    str_equal(ident, "sqrt"))
                    n += 1;
            }
        }
    }
    return n;
}

int main(void) {
    feature_testar_test(NULL);
    if (BUILD_ARCH == ARCH_ARM64) {
        assert_true(libm_calls("main.floors") == 0);
        assert_true(libm_calls("main.floors64") == 0);
    }
}
