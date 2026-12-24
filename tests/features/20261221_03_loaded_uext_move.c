#include "tests/test.h"

// A u16 loaded from a vec and widened inside inlined callees, where the widening becomes a move between a 32-bit and
// a 64-bit register. It compiles, and each call gives what it gives uninlined.
static void test_basic() {
    char *raw = exec_output();
    char *str = "512\n"
                "704\n"
                "9925\n"
                "19337\n"
                "0\n";
    assert_string_equal(raw, str);
}

int main(void) {
    TEST_BASIC
}
