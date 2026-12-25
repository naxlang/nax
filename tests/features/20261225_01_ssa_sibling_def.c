#include "tests/test.h"

// A var written in a branch that returns needs no phi: the ssa renaming pops the version that branch made before it
// goes on to the code after the branch, which reads the version from before it.
static void test_basic() {
    char *raw = exec_output();
    char *str = "5 1 12 15\n";
    assert_string_equal(raw, str);
}

int main(void) {
    TEST_BASIC
}
