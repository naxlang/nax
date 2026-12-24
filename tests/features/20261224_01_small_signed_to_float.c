#include "tests/test.h"

// A negative i8 or i16 converted to f32 or f64 keeps its sign (amd64 widened it with movzx).
static void test_basic() {
    char *raw = exec_output();
    char *str = "-5.000000 -1234.000000 -128.000000 32767.000000\n"
                "127.000000 -32768.000000\n";
    assert_string_equal(raw, str);
}

int main(void) {
    TEST_BASIC
}
