#include "tests/test.h"

// A float compare with a NaN is false, == included (on amd64 too, where ucomiss reports a NaN as equal): `<` and `<=` are not taken on NaN and the inverse of each compare is, in a
// value, a branch, a loop and an && or || chain. Two compares of one value with itself in a call do not trip the
// register allocator.
static void test_basic() {
    char *raw = exec_output();
    char *str = "false false false false false false false false\n"
                "true true true false false true\n"
                "false false\n"
                "240 240 195 90 60\n"
                "4 1 2 6\n"
                "true 0.000000 0.250000 1.000000\n"
                "3\n"
                "true false false true\n"
                "86 41 78 86 49\n";
    assert_string_equal(raw, str);
}

int main(void) {
    TEST_BASIC
}
