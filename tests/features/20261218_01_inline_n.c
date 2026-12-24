#include "tests/test.h"

// .n inlining: a leaf in a hot loop, aggregates, errable, heap allocation under GC, #inline never, recursion, and
// a panic inside an inlined callee that lives in another file still reports the callee's own position.
static void test_basic() {
    char *raw = exec_output();
    char *str = "sum 499999500000\n"
                "dot 11 42\n"
                "checked 42 -1\n"
                "total 39900\n"
                "fact 3628800\n"
                "panic: 'index out of range [9] with length 3' at 20261218_01_inline_n/helper.n:28:17\n";
    assert_string_equal(raw, str);
}

int main(void) {
    TEST_BASIC
}
