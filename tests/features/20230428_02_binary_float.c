#include "tests/test.h"
#include <stdio.h>

static void test_basic() {
    char *raw = exec_output();

    assert_string_equal(raw, "101.125-101.23100.125-100.125\n"
                             "-10025.01562541100.125-100.125\n"
                             "truefalsefalsefalsetruetrue100.125-100.1253.1415926\n");
}

int main(void) {
    TEST_BASIC
}