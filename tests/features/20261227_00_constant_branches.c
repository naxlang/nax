#include "src/lir.h"
#include "tests/test.h"

// the branches of the fn named name that compare two constants
static int constant_branches(char *name) {
    symbol_t *symbol = symbol_table_get_noref(name);
    assert_true(symbol && symbol->type == SYMBOL_FN);
    closure_t *c = ((ast_fndef_t *) symbol->ast_value)->closure;
    int count = 0;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = node->value;
            count += lir_op_branch_cmp(op) && op->first->assert_type == LIR_OPERAND_IMM &&
                     op->second->assert_type == LIR_OPERAND_IMM;
        }
    }
    return count;
}

// A branch of two constants is a jump or nothing, and the code it no longer reaches goes
static void test_basic() {
    char *raw = exec_output();
    char *str = "5 8 12\n";
    assert_string_equal(raw, str);
}

int main(void) {
    TEST_BASIC
    assert_int_equal(constant_branches("main.spin"), 0);
    assert_int_equal(constant_branches("main.on_const"), 0);
    assert_int_equal(constant_branches("main.nested"), 0);
}
