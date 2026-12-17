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
                str_equal(((lir_symbol_label_t *) op->first->value)->ident, callee)) return true;
        }
    }
    return false;
}

int main(void) {
    feature_testar_test(NULL);
    assert_true(calls("main.main", "main.total"));
    assert_true(!calls("main.total", RT_CALL_MALLOC));
    assert_true(!calls("main.small", RT_CALL_MALLOC));
    // Both values pass through apply. Only total needs room for nine captures.
    ast_fndef_t *small = symbol_table_get_noref("main.small")->ast_value;
    ast_fndef_t *total = symbol_table_get_noref("main.total")->ast_value;
    assert_true(type_sizeof(small->return_type) == sizeof(n_fn_t) + POINTER_SIZE);
    assert_true(type_sizeof(total->return_type) == sizeof(n_fn_t) + 9 * POINTER_SIZE);
}
