#include "tests/test.h"

// .x code on a thread that a library started, which has no coroutine
int main(void) {
    feature_testar_test(NULL);
}
