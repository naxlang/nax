#include "tests/test.h"

// A float multiply and add or subtract are not fused into one instruction, which rounds once: the result is the one
// of two roundings, as in Rust and on every target. An integer multiply-add still is.
static void test_basic() {
    char *raw = exec_output();
    char *str = "true true\n"
                "true true\n"
                "true true\n"
                "17 -7\n";
    assert_string_equal(raw, str);
}

int main(void) {
    TEST_BASIC
}
