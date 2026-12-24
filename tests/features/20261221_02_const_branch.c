#include "tests/test.h"

// Constant arguments fold the branches of an inlined callee: signed and unsigned compares, narrow integers that
// wrap, negated bools, a constant through arithmetic, and the largest u64. Each call gives what it gives uninlined;
// an endless loop the constants make keeps its branches, the fn around it still links.
static void test_basic() {
    char *raw = exec_output();
    char *str = "-1 0 1\n"
                "1 -1 0\n"
                "2 1\n"
                "-1 1\n"
                "19506\n"
                "30 300 3\n"
                "1 0\n"
                "0 1\n";
    assert_string_equal(raw, str);
}

int main(void) {
    TEST_BASIC
}
