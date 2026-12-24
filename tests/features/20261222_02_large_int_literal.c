#include "tests/test.h"

// An integer literal past INT64_MAX keeps its 64 bits when cast to u64, instead of clamping to INT64_MAX.
static void test_basic() {
    char *raw = exec_output();
    char *str = "11400714819323198485\n"
                "5871781006564002453\n"
                "18446744073709551615\n"
                "7718450949043144302\n"
                "1\n"
                "true\n"
                "15755400384260043839\n"
                "-9223372036854775808\n"
                "9223372036854775807\n";
    assert_string_equal(raw, str);
}

int main(void) {
    TEST_BASIC
}
