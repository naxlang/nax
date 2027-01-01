#include "tests/test.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


static void test_basic() {
    char *raw = exec_output();

    char *str = "900\n"
                "800\n"
                "900\n"
                "800\n"
                "100\n"
                "200\n"
                "300\n"
                "400\n"
                "100\n"
                "200\n"
                "300\n"
                "400\n"
                "100\n"
                "0\n"
                "0\n"
                "400\n"
                "0\n"
                "600\n"
                "0\n"
                "800\n";
    assert_string_equal(raw, str);
}

int main(void) {
    TEST_BASIC
}
