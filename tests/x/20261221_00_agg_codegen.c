#include "src/lir.h"
#include "tests/test.h"

// the ops of the fn named name with the code, and among them the calls of callee
static int count_ops(char *name, lir_opcode_t code, char *callee) {
    symbol_t *symbol = symbol_table_get_noref(name);
    assert_true(symbol && symbol->type == SYMBOL_FN);
    closure_t *c = ((ast_fndef_t *) symbol->ast_value)->closure;
    int count = 0;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = node->value;
            if (op->code != code) {
                continue;
            }
            if (callee && !(op->first->assert_type == LIR_OPERAND_SYMBOL_LABEL &&
                            str_equal(((lir_symbol_label_t *) op->first->value)->ident, callee))) {
                continue;
            }
            count++;
        }
    }
    return count;
}

int main(void) {
    feature_testar_test(NULL);

    // the last case: style_default builds its struct in place once style_init(&s) is inlined, the copies of
    // `var s = style_t{}` goes, and the constant index of pad_last needs no check.
    // NAX_INLINE=0 (the A/B run of every case) keeps the calls.
    const char *off = getenv("NAX_INLINE");
    bool inline_on = !(off && strcmp(off, "0") == 0);
    if (inline_on) {
        // the one copy left is the return, to the storage of the caller (2 before the merge); on arm64 s is that
        // storage itself (nrvo), so no copy is left
        assert_int_equal(count_ops("main.style_default", LIR_OPCODE_MEMCPY, NULL), BUILD_ARCH == ARCH_ARM64 ? 0 : 1);
        assert_int_equal(count_ops("main.pad_last", LIR_OPCODE_RT_CALL, RT_CALL_THROW_INDEX_OUT_ERROR), 0);
    }
}
