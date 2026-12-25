#include "src/lir.h"
#include "tests/test.h"

static closure_t *closure_of(char *name) {
    symbol_t *symbol = symbol_table_get_noref(name);
    assert_true(symbol && symbol->type == SYMBOL_FN);
    return ((ast_fndef_t *) symbol->ast_value)->closure;
}

static int count_memcpy(char *name) {
    closure_t *c = closure_of(name);
    int count = 0;
    for (int i = 0; i < c->blocks->count; ++i) {
        LINKED_FOR(((basic_block_t *) c->blocks->take[i])->operations) {
            count += ((lir_op_t *) node->value)->code == LIR_OPCODE_MEMCPY;
        }
    }
    return count;
}

// the zero stores (CLV) of the fn named name past offset 504 of their base, where no stp reaches
static int far_zero_stores(char *name) {
    closure_t *c = closure_of(name);
    int count = 0;
    for (int i = 0; i < c->blocks->count; ++i) {
        LINKED_FOR(((basic_block_t *) c->blocks->take[i])->operations) {
            lir_op_t *op = node->value;
            if (op->code != LIR_OPCODE_CLV || op->output->assert_type != LIR_OPERAND_INDIRECT_ADDR) {
                continue;
            }
            count += ((lir_indirect_addr_t *) op->output->value)->offset > 504;
        }
    }
    return count;
}

int main(void) {
    feature_testar_test(NULL);

    // make zeroes bytes 8..824 of its result: on arm64 the words from 512 go from a base of their own
    // (ssa_opt rebase_far_zero_stores), so that every two of them pair into one stp
    if (BUILD_ARCH == ARCH_ARM64) {
        assert_int_equal(far_zero_stores("main.make"), 0);
        // the literal pass gives sum_far stays the call's own: rebased after call_args_by_ref, so no copy comes back
        assert_int_equal(far_zero_stores("main.pass"), 0);
        assert_int_equal(count_memcpy("main.pass"), 0);
    }
}
