#include "test.h"
#include "utils/exec.h"
#include "utils/helper.h"

// The output is larger than any pipe: seq only exits if exec reads all of it.
static void test_large_output(void) {
    slice_t *args = slice_new();
    slice_push(args, "1");
    slice_push(args, "100000");

    int32_t status = -1;
    char *output = exec(NULL, "seq", args, NULL, &status);
    assert_int_equal(status, 0);
    assert_int_equal(strlen(output), 588895);
    assert_true(ends_with(output, "\n99999\n100000\n"));
}

int main(void) {
    test_large_output();
    return 0;
}
