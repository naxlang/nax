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

// a string literal written into memory: its header still on the stack
static int literal_stores(char *name) {
    closure_t *c = closure_of(name);
    int count = 0;
    for (int i = 0; i < c->blocks->count; ++i) {
        LINKED_FOR(((basic_block_t *) c->blocks->take[i])->operations) {
            lir_op_t *op = node->value;
            if (op->first && op->first->assert_type == LIR_OPERAND_IMM &&
                ((lir_imm_t *) op->first->value)->kind == TYPE_RAW_STRING && op->output &&
                op->output->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
                count++;
            }
        }
    }
    return count;
}

int main(void) {
    feature_testar_test(NULL);

    // card: on arm64 text_from writes t itself (ssa_opt call_result_in_place), so no copy is left. With write_str
    // inlined, the headers of the two literals are scalars (agg_opt sroa of a .x string): nothing stores them.
    if (BUILD_ARCH == ARCH_ARM64) {
        assert_int_equal(count_memcpy("main.card"), 0);
    }
    assert_int_equal(literal_stores("main.card"), 0);
}
