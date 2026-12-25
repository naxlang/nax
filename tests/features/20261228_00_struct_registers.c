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
    char *str = "3 4 4 2.500000\n"
                "1.000000 2.000000 2.000000 4.000000 8.000000 15.000000\n"
                "1.500000 -2.500000\n"
                "3.000000 6.000000 -0.500000\n"
                "6.500000 -9\n"
                "-11 0.250000\n"
                "0.750000 -3\n"
                "250\n"
                "65000 17\n"
                "10 200 12\n"
                "5 -5 7\n"
                "-1 -2 -1000\n"
                "true 5 false -5\n"
                "4 5 6 9\n"
                "1.250000 2.250000 8.750000\n"
                "circle 3\n"
                "radius 1.500000\n"
                "77\n"
                "42 null\n"
                "3\n"
                "3 2\n"
                "-3 -2\n"
                "1.500000 2 -3.500000 4\n"
                "2 8 7\n"
                "0.500000 7\n"
                "45.000000 10.000000\n"
                "4.500000 150 9.000000 30\n"
                "3 4 4 2.500000\n"
                "250\n"
                "65000 17\n"
                "10 200 12\n"
                "-1 -2 -1000\n"
                "false -5\n"
                "4 5 6 9\n"
                "3.000000 6.000000 -0.500000\n"
                "0.750000 -3\n"
                "-11 0.250000\n"
                "1.250000 2.250000 8.750000\n"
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
