#include "tests/test.h"

// .x values across calls in callee-saved registers (ints, floats, a vector that a call does not keep, floats across
// a coroutine switch), the address of an indexed element, pointer arithmetic folded into an address, and a short
// interval in a free register
int main(void) {
    feature_testar_test(NULL);
}
