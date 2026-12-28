#include "tests/test.h"

// numbers of fewer than 8 bytes as arguments, from nax to C and from C to nax
static void test_basic() {
    assert_string_equal(exec_output(), "366872904\n"
                                       "916360238\n"
                                       "8 true -9 -10 11 12 -13\n"
                                       "999\n"
                                       "8.000000 0.500000 1.500000 2.000000 3.000000 4.000000 2.500000 100.000000\n"
                                       "2811.000000\n");
}

int main(void) {
    TEST_BASIC
}
