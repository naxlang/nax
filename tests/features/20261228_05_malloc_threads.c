#include "tests/test.h"

static void test_basic() {
    assert_string_equal(exec_output(), "wrong blocks: 0\n");
}

int main(void) {
    TEST_BASIC
}
