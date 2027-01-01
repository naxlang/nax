#include "tests/test.h"
#include <stdio.h>

static void test_basic() {
    char *raw = exec_output();
    char *str = "-10-10\n"
            "10001000\n"
            "1000-24\n"
            "-12818446744073709551488\n"
            "128128\n"
            "2555555 -349 -349 65187 65187\n"
            "3.14159253.1415925025939943.1415925025939943.1415925\n"
            "-3.1415926-3.1415926-3.1415925\n"
            "-3.1415926 -3.1415926 -3 4294967293 -3 4.2949673e+09\n";

    assert_string_equal(raw, str);
}

int main(void) {
    TEST_BASIC
}
