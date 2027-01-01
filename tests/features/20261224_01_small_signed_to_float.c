#include "tests/test.h"

// A negative i8 or i16 converted to f32 or f64 keeps its sign (amd64 widened it with movzx).
static void test_basic() {
    char *raw = exec_output();
    char *str = "-5 -1234 -128 32767\n"
                "127 -32768\n";
    assert_string_equal(raw, str);
}

int main(void) {
    TEST_BASIC
}
