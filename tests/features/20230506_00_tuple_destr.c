#include "tests/test.h"
#include <stdio.h>

static void test_basic() {
    char *raw = exec_output();
    assert_string_equal(raw, "1 1.2 hello true\n2 2.2 world false\n");
}

int main(void) {
    TEST_BASIC
}