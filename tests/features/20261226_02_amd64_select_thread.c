#include "tests/test.h"

// The ifs amd64 turns into minss, maxss and cmov (floats on NaN, +0 and -0, ints, bools of a compare, a && b and
// a || b), the branches a test before them decided, and the loops a jmp enters and continues at their condition
static void test_basic() {
    char *raw = exec_output();
    char *str = "nan,nan,nan,nan,nan,11 nan,nan,-0,nan,nan,11 nan,nan,+0,nan,nan,11 nan,nan,15,nan,nan,11 nan,nan,-20,nan,nan,11 \n"
                "-0,-0,nan,-0,-0,11 -0,-0,-0,-0,-0,12 -0,-0,+0,+0,-0,12 -0,15,15,-0,-0,11 -20,-0,-0,-20,-0,21 \n"
                "+0,+0,nan,+0,+0,11 +0,+0,-0,-0,+0,12 +0,+0,+0,+0,+0,12 +0,15,15,+0,+0,11 -20,+0,+0,-20,+0,21 \n"
                "15,15,nan,15,15,11 -0,15,15,-0,15,21 +0,15,15,+0,15,21 15,15,15,15,15,12 -20,15,15,-20,15,21 \n"
                "-20,-20,nan,-20,+0,11 -20,-0,-0,-20,+0,11 -20,+0,+0,-20,+0,11 -20,15,15,-20,+0,11 -20,-20,-20,-20,+0,12 \n"
                "302 300 303 4302 4300 4303 401 400 403 4401 4400 4403 | 0 3 0 8 \n"
                "302 300 303 502 500 503 301 300 303 501 500 503 | 1 2 0 8 \n"
                "302 300 303 4302 4300 4303 301 300 303 4301 4300 4303 | -1 2 2 9 \n"
                "2302 2300 2303 2302 2300 2303 1301 1300 1303 1301 1300 1303 | -1 2 0 9 \n"
                "9280 8480 17120\n";
    assert_string_equal(raw, str);
}

int main(void) {
    TEST_BASIC
}
