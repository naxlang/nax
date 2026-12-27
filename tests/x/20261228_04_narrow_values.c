#include "tests/test.h"

// integers narrower than a register, compares with NaN and what a call passes: arm64 and riscv64 compute in wider
// registers and depend on how a narrow value is extended there, the results are the same on every target
int main(void) {
    feature_testar_test(NULL);
}
