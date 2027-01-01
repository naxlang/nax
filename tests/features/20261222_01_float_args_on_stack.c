#include "tests/test.h"

// Float arguments past v7 are passed on the stack, each in its own slot, instead of overlapping at the slot of the
// first one.
static void test_basic() {
    char *raw = exec_output();
    char *str = "16 67 6 6.5 12 2 0.25 0.07 true 3\n"
                "14\n"
                "1.5 2.5 3.5 4.5 5.5 6.5 7.5 8.5 9.5 10.5 11 "
                "12.5\n"
                "23.5\n"
                "768 1 4 5 6 0.5 0.07 7\n"
                "12\n";
    assert_string_equal(raw, str);
}

int main(void) {
    TEST_BASIC
}
