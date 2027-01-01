#include "tests/test.h"

// numbers of fewer than 8 bytes as arguments, from nax to C and from C to nax
static void test_basic() {
    assert_string_equal(exec_output(), "366872904\n"
                                       "916360238\n"
                                       "8 true -9 -10 11 12 -13\n"
                                       "999\n"
                                       "8 0.5 1.5 2 3 4 2.5 100\n"
                                       "2811\n");
}

int main(void) {
    TEST_BASIC
}
