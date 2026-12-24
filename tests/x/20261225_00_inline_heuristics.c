#include "src/lir.h"
#include "tests/test.h"

// the calls of callee left in the fn
static int call_count(char *name, char *callee) {
    symbol_t *symbol = symbol_table_get_noref(name);
    assert_true(symbol && symbol->type == SYMBOL_FN);
    closure_t *c = ((ast_fndef_t *) symbol->ast_value)->closure;
    int count = 0;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = node->value;
            if (lir_op_call(op) && op->first->assert_type == LIR_OPERAND_SYMBOL_LABEL &&
                str_equal(((lir_symbol_label_t *) op->first->value)->ident, callee))
                count++;
        }
    }
    return count;
}

static bool calls(char *name, char *callee) {
    return call_count(name, callee) > 0;
}

// the compare branches left in the fn
static int branch_count(char *name) {
    symbol_t *symbol = symbol_table_get_noref(name);
    assert_true(symbol && symbol->type == SYMBOL_FN);
    closure_t *c = ((ast_fndef_t *) symbol->ast_value)->closure;
    int count = 0;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            if (lir_op_branch_cmp(node->value))
                count++;
        }
    }
    return count;
}

int main(void) {
    feature_testar_test(NULL);

    // the scores of the call sites (src/inline.c, heur_score) against the x mode threshold of 60.
    // mix (net 45) is inlined, not where the call goes straight into a panic or into die, which panics (+30),
    // except in main.main
    assert_true(!calls("main.plain", "main.mix"));
    assert_true(calls("main.on_panic", "main.mix"));
    assert_true(calls("main.on_die", "main.mix"));
    assert_true(!calls("main.main", "main.mix"));

    // a constant for a param that decides a branch every run reaches (-15), or only some runs reach (-11)
    assert_true(!calls("main.pick_const", "main.pick"));
    assert_true(calls("main.pick_var", "main.pick"));
    // the constant folds the branch on mode of the inlined pick away (src/inline.c, const_branch_fold)
    assert_true(branch_count("main.pick_const") == 0);
    assert_true(branch_count("main.pick") == 1);
    assert_true(!calls("main.nest_const", "main.nest"));
    assert_true(calls("main.nest_var", "main.nest"));
    // a param that decides both: the -15 replaces the -11, both (net 80) scores 65, not 54
    assert_true(calls("main.both_const", "main.both"));

    // a result that is always the same constant and decides a branch (-11)
    assert_true(!calls("main.same_if", "main.same"));
    assert_true(calls("main.same_kept", "main.same"));

    // fwd passes its mode on to pick, a constant for it counts as for pick
    assert_true(!calls("main.fwd_const", "main.fwd"));
    assert_true(calls("main.fwd_var", "main.fwd"));

    // the caller grows to at most max(2000, 8 x its size), the calls after that stay
    int left = call_count("main.many", "main.mix");
    assert_true(left > 0 && left < 48);
}
