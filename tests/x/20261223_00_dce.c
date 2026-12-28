#include "src/lir.h"
#include "tests/test.h"

// a fn has machine code in the binary when the assembler set its text_count
static bool emitted(char *name) {
    symbol_t *symbol = symbol_table_get_noref(name);
    assert_true(symbol && symbol->type == SYMBOL_FN);
    closure_t *c = ((ast_fndef_t *) symbol->ast_value)->closure;
    return c && c->text_count > 0;
}

int main(void) {
    feature_testar_test(NULL);

    // the last case (src/dce.c)
    // called, held only by a vtable, a fn value, a #linkid fn nax code names (in dead code)
    assert_true(emitted("main.main"));
    assert_true(emitted("main.shown"));
    assert_true(emitted("main.square.area"));
    assert_true(emitted("main.square.name"));
    assert_true(emitted("main.add"));
    assert_true(emitted("main.exported"));

    // called only by dead code, only in a vtable dead code makes, inlined at its only call site, never named
    assert_true(!emitted("main.unused_helper"));
    assert_true(!emitted("main.square.perimeter"));
    assert_true(!emitted("main.twice"));
    assert_true(!emitted("main.unused_top"));
    assert_true(!emitted("main.square.unused"));
    assert_true(!emitted("main.as_shape_unused"));
    assert_true(!emitted("main.as_shape"));
}
