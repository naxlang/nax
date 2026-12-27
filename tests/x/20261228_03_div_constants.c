#include "tests/test.h"

// Every line but the last is a quotient or a remainder that differs from the one of the divide instruction
static void test_basic() {
    assert_string_equal(exec_output(), "0 110110870454745 -3 -1 84\n");
}

int main(void) {
    TEST_BASIC
}
