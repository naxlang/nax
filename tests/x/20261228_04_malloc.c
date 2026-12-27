#include "tests/test.h"

// the bytes that are wrong after malloc, realloc, calloc and aligned_alloc in blocks of all sizes
static void test_basic() {
    assert_string_equal(exec_output(), "0 0 0 0\n");
}

int main(void) {
    TEST_BASIC
}
