#include "src/lir.h"
#include "tests/test.h"

static bool calls(char *name, char *callee) {
    symbol_t *symbol = symbol_table_get_noref(name);
    assert_true(symbol && symbol->type == SYMBOL_FN);
    closure_t *c = ((ast_fndef_t *) symbol->ast_value)->closure;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = node->value;
            if (lir_op_call(op) && op->first->assert_type == LIR_OPERAND_SYMBOL_LABEL &&
                str_equal(((lir_symbol_label_t *) op->first->value)->ident, callee))
                return true;
        }
    }
    return false;
}

int main(void) {
    KEEP_LIR = true;
    feature_testar_test(NULL);

    // the shape of the last case: only an asm marked #inline always is expanded, the others stay calls
    assert_true(!calls("main.one", "main.marked"));
    assert_true(!calls("main.main", "main.marked"));
    assert_true(calls("main.main", "main.one"));
    assert_true(calls("main.main", "main.plain"));
    assert_true(calls("main.main", "main.kept"));
}
