#include "tests/test.h"

// a program of .x files only has no table of its functions for the gc and starts without the scheduler
int main(void) {
    feature_testar_test(NULL);
}
