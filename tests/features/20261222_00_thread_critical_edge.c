#include "tests/test.h"

// A path of an inlined bool callee is threaded past the join of its returned values, giving the join's target one
// more pred. The edge from the join is split so the loads the register allocator puts on it run on that edge only.
static void test_basic() {
    char *raw = exec_output();
    char *str = "1\n"
                "3\n"
                "4\n"
                "4\n"
                "1\n"
                "7\n"
                "7\n"
                "-1\n";
    assert_string_equal(raw, str);
}

int main(void) {
    TEST_BASIC
}
