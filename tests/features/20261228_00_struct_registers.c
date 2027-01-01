#include "src/lir.h"
#include "tests/test.h"

// the stack slots of aggregates the fn named name keeps
static int fn_aggs(char *name) {
    symbol_t *symbol = symbol_table_get_noref(name);
    assert_true(symbol && symbol->type == SYMBOL_FN);
    closure_t *c = ((ast_fndef_t *) symbol->ast_value)->closure;
    return c->stack_aggs->count;
}

// An aggregate the convention returns in registers goes in and out of calls as its fields: each shape gives back the
// values it was made of, also from C (div), and a struct a fn makes to return takes no slot. Passed as an argument each
// shape reaches its param whole, also past the registers
static void test_basic() {
    char *raw = exec_output();
    char *str = "3 4 4 2.5\n"
                "1 2 2 4 8 15\n"
                "1.5 -2.5\n"
                "3 6 -0.5\n"
                "6.5 -9\n"
                "-11 0.25\n"
                "0.75 -3\n"
                "250\n"
                "65000 17\n"
                "10 200 12\n"
                "5 -5 7\n"
                "-1 -2 -1000\n"
                "true 5 false -5\n"
                "4 5 6 9\n"
                "1.25 2.25 8.75\n"
                "circle 3\n"
                "radius 1.5\n"
                "77\n"
                "42 null\n"
                "3\n"
                "3 2\n"
                "-3 -2\n"
                "1.5 2 -3.5 4\n"
                "2 8 7\n"
                "0.5 7\n"
                "45 10\n"
                "4.5 150 9 30\n"
                "3 4 4 2.5\n"
                "250\n"
                "65000 17\n"
                "10 200 12\n"
                "-1 -2 -1000\n"
                "false -5\n"
                "4 5 6 9\n"
                "3 6 -0.5\n"
                "0.75 -3\n"
                "-11 0.25\n"
                "1.25 2.25 8.75\n"
                "-35319\n";
    assert_string_equal(raw, str);
}

int main(void) {
    TEST_BASIC
    // each returns 16 bytes: in registers on System V, arm64 and riscv64, through a pointer the caller gives on Windows x64
#ifndef __WINDOWS
    assert_int_equal(fn_aggs("main.make_mix"), 0);
    assert_int_equal(fn_aggs("main.make_rect"), 0);
    assert_int_equal(fn_aggs("main.make_fi"), 0);
    assert_int_equal(fn_aggs("main.make_nest"), 0);
    assert_int_equal(fn_aggs("main.forward"), 0);
#endif
}
