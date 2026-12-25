#include "tests/test.h"

// Chains of && and || joined by phis: returned, tested in an if or a loop condition, negated, unsigned and over struct
// fields read from memory. A join whose value is known on an edge is jumped around, its compare branches directly;
// a chain value read again later keeps its join, and what a compare read before a store is what its branch tests.
static void test_basic() {
    char *raw = exec_output();
    char *str = "true false false true\n"
                "true false true true\n"
                "true false true false false\n"
                "true true false false\n"
                "3 2 0 -1\n"
                "3 2 0\n"
                "101 10 1 10\n"
                "1 0 7 8\n"
                "3 3 2\n";
    assert_string_equal(raw, str);
}

int main(void) {
    TEST_BASIC
}
