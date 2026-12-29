#include "src/lir.h"
#include "src/build/build.h"
#include "tests/test.h"

// a fn has machine code when the assembler set its text_count
static bool emitted(char *name) {
    symbol_t *symbol = symbol_table_get_noref(name);
    assert_true(symbol && symbol->type == SYMBOL_FN);
    closure_t *c = ((ast_fndef_t *) symbol->ast_value)->closure;
    return c && c->text_count > 0;
}

int main(void) {
    feature_testar_test(NULL);

    // nothing in the program calls it
    assert_true(!emitted("main.add"));

    // the same as an archive: C code can call what has a #linkid, and that needs `half`
    build("main.x", true);
    assert_true(emitted("main.main"));
    assert_true(emitted("main.add"));
    assert_true(emitted("main.by_linkid"));
    assert_true(emitted("main.half"));
    assert_true(!emitted("main.unused"));
}
