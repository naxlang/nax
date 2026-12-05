#include "tests/test.h"
#include <stdio.h>

static void test_basic() {
    char *raw = exec_output();
    char *str = "101-101\n"
            "-100005\n"
            "244\n"
            "truefalsefalsefalsetruetrue\n"
            "100-10024\n"
            "-490075876\n"
            "5 29 false -3 3 2624 -28\n";
    assert_string_equal(raw, str);
}

int main(void) {
    TEST_BASIC
}
