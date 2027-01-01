#include "tests/test.h"
#include "time.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_basic() {
    char *raw = exec_output();
    //    printf("%s", raw);
    //    return;
    assert_string_equal(raw, "hello world, nice: 12, %, float: 3.141500\n"
                             "err msg=this is failed, count=253 len= 33\n"
                             "-12\n"
                             "12\n"
                             "|  -12|\n"
                             "|   12|\n"
                             "|-000000012|\n"
                             "|0000000012|\n"
                             "-9223372036854775808 -9223372036854775808 -2147483648 -32768 -128\n"
                             "|  -9223372036854775808|-009223372036854775808|\n"
                             "0.3 1.0 3 3.1415926525897491\n"
                             "|2.00|100000000000000000000.00|   -3.14|-0003.14|\n");
}

int main(void) {
    TEST_BASIC
}
