#ifndef NAX_TESTS_H
#define NAX_TESTS_H

#include <assert.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <stdio.h>

// A test that looks into the compiler includes src/build/build.h itself. It brings windows.h with it, and all tests
// include this file.
#include "utils/assertf.h"
#include "utils/exec.h"

#ifdef __WINDOWS
// CTest enforces the process timeout on Windows; the CRT has no alarm().
static inline unsigned int nax_test_alarm(unsigned int seconds) {
    (void) seconds;
    return 0;
}
#define alarm nax_test_alarm
#endif

#ifdef __LINUX
#define ATOMIC
#else
#define ATOMIC _Atomic
#endif

#define LOGF(format, ...)                        \
    fprintf(stdout, format "\n", ##__VA_ARGS__); \
    fflush(stdout);

#define assert_string_equal(_actual, _expect) (assertf(strcmp(_actual, _expect) == 0, "%s", _actual))
#define assert_int_equal(_actual, _expect) (assertf((_actual) == (_expect), "%d", _actual))
#define assert_true(_expr) (assertf(_expr, "not true"))

// The tests of features and x are linked into one program (test_features.c), so the main of a test gets a symbol of its
// own. It stays main for the compiler, which returns 0 at its end.
#ifdef TEST_NAME
#define TEST_STRING_(x) #x
#define TEST_STRING(x) TEST_STRING_(x)
int main(void) __asm__(TEST_STRING(__USER_LABEL_PREFIX__) "test_main_" TEST_STRING(TEST_NAME));
#endif

// in test.c, so that the hundreds of tests do not compile them each
void exec_no_output(slice_t *args);
int exec_imm_param(void);
char *exec_output_status(int *status);
char *exec_output(void);
char *exec_output_with_pid(int32_t *pid);
char *exec_with_args(slice_t *args);
int feature_test_build(void);
void feature_testar_test(char *custom_target);
void feature_test_package_sync(void);

#define TEST_EXEC_IMM     \
    feature_test_build(); \
    exec_imm_param();

#define TEST_BASIC        \
    feature_test_build(); \
    test_basic();

#define TEST_WITH_PACKAGE        \
    feature_test_package_sync(); \
    feature_test_build();        \
    test_basic();

#endif // NAX_TEST_H
