#include "tests/test.h"

// Float arguments past v7 are passed on the stack, each in its own slot, instead of overlapping at the slot of the
// first one.
static void test_basic() {
    char *raw = exec_output();
    char *str = "16.000000 67.000000 6.000000 6.500000 12.000000 2.000000 0.250000 0.070000 true 3\n"
                "14.000000\n"
                "1.500000 2.500000 3.500000 4.500000 5.500000 6.500000 7.500000 8.500000 9.500000 10.500000 11 "
                "12.500000\n"
                "23.500000\n"
                "768.000000 1.000000 4.000000 5.000000 6 0.500000 0.070000 7.000000\n"
                "12.000000\n";
    assert_string_equal(raw, str);
}

int main(void) {
    TEST_BASIC
}
