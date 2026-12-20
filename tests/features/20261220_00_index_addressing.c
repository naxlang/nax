#include "tests/test.h"

// vec and array elements of every scalar width, signed and float, read and written through an index: a load or
// store addresses [data + index * size] itself, structs of 16 and 24 bytes, strings behind the write barrier,
// a narrow index, a constant index, nested vecs, the address of an element, and the bounds check of an index past
// either end.
static void test_basic() {
    char *raw = exec_output();
    char *str = "250 -128 65530 -32768 4294967290 -2147483648 -9000000000000000000 0.000000 -0.000000 true xe\n"
                "251 -127 65531 -32767 4294967291 -2147483647 -8999999999999999999 1.250000 -2.750000 false xd\n"
                "252 -126 65532 -32766 4294967292 -2147483646 -8999999999999999998 2.500000 -5.500000 true xc\n"
                "253 -125 65533 -32765 4294967293 -2147483645 -8999999999999999997 3.750000 -8.250000 false xxd\n"
                "254 -124 65534 -32764 4294967294 -2147483644 -8999999999999999996 5.000000 -11.000000 true xxe\n"
                "250 254 -127 65533 -32766 4294967294 -2147483648 -8999999999999999997 2.500000 -11.000000 false xe xxe\n"
                "108 11\n"
                "209 22\n"
                "310 33\n"
                "19 17 735\n"
                "9 4 6 1 8.500000 12.500000\n"
                "6 2\n"
                "12 4\n"
                "caught index out of range\n"
                "caught index out of range\n"
                "13 -1 -1\n";
    assert_string_equal(raw, str);
}

int main(void) {
    TEST_BASIC
}
