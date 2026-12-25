#include "src/lir.h"
#include "tests/test.h"

// the MEMCPYs of size bytes in the fn named name
static int count_memcpy(char *name, int64_t size) {
    symbol_t *symbol = symbol_table_get_noref(name);
    assert_true(symbol && symbol->type == SYMBOL_FN);
    closure_t *c = ((ast_fndef_t *) symbol->ast_value)->closure;
    int count = 0;
    for (int i = 0; i < c->blocks->count; ++i) {
        LINKED_FOR(((basic_block_t *) c->blocks->take[i])->operations) {
            lir_op_t *op = node->value;
            count += op->code == LIR_OPCODE_MEMCPY && op->addend && op->addend->assert_type == LIR_OPERAND_IMM &&
                     ((lir_imm_t *) op->addend->value)->int_value == size;
        }
    }
    return count;
}

int main(void) {
    feature_testar_test(NULL);

    // text_from: spec (96 bytes) is written where the result has it (agg_opt copy_into_one moves the address of
    // the literal up before spec's first write), so no copy of it is left. escaped and overlap check by their output
    // that it is not done when r's address went elsewhere or r.spec is written between
    assert_int_equal(count_memcpy("main.ui_t.text_from", 96), 0);
}
