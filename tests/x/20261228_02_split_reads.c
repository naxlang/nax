#include "tests/test.h"

// The round of a loop with more values than registers reads its index twice after it comes back from the stack, the
// first time by the name of the whole var: the second read, a move, does not take the load to where it goes
static void test_basic() {
    assert_string_equal(exec_output(), "3479662412897450376\n");
}

int main(void) {
    TEST_BASIC
}
