#include "tests/test.h"

// In .n, a local scalar whose address is taken lives in one stack slot (or the cell it shares with a closure), as in .x:
// before, each ssa version of it had its own place and a read through the address saw the first one.
static void test_basic() {
    char *raw = exec_output();
    char *str = "105 105\n"
                "5 7 12\n"
                "50 5\n";
    assert_string_equal(raw, str);
}

int main(void) {
    TEST_BASIC
}
