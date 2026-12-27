#include "tests/test.h"

static void set_case(char *which) {
#ifdef __WINDOWS
    _putenv_s("CASE", which);
#else
    setenv("CASE", which, 1);
#endif
}

// Each line is a value a pass that takes values again, drops bounds checks or moves loads before a loop could get wrong
static void test_basic() {
    set_case("0");
    char *all =
            "60 4\n"
            "5 5\n"
            "100011\n"
            "31 10 9 8 51\n"
            "6077\n"
            "35030 35035\n"
            "4863\n"
            "4504 500\n"
            "4002 140\n"
            "0 231\n"
            "50\n"
            "7701234\n"
            "40 -1 0\n"
            "30 -1 40\n"
            "980 0 240\n"
            "3\n"
            "1011 11 0 5 7 1011\n"
            "82 2420 -227\n"
            "405 40\n";
    assert_string_equal(exec_output(), all);

    // an index out of range still ends the program, and where it did
    static char *traps[] = {
            "0\n1\n2\n3\n4\n5\npanic: 'index out of range [5] with length 5' at ",
            "panic: 'index out of range ",
            "panic: 'index out of range [-1] with length 5' at ",
            "panic: 'index out of range [5] with length 5' at ",
            "panic: 'index out of range [-1] with length 5' at ",
            "panic: 'index out of range [3] with length 3' at ",
            "panic: 'index out of range [4] with length 4' at ",
            "panic: 'index out of range [-1] with length 5' at ",
            "panic: 'index out of range [-256] with length 5' at ",
    };
    for (int i = 0; i < 9; ++i) {
        char which[2] = {(char) ('1' + i), 0};
        set_case(which);
        char *raw = exec_output();
        assertf(strncmp(raw, all, strlen(all)) == 0 && strncmp(raw + strlen(all), traps[i], strlen(traps[i])) == 0,
                "case %s: %s", which, raw);
    }
}

int main(void) {
    TEST_BASIC
}
