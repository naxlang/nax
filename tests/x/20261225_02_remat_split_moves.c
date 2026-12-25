#include "tests/test.h"

// the address of a stack aggregate, computed again where a split puts it in a register, goes in before the moves the
// end of a loop makes for its phis, which may write the same register
int main(void) {
    feature_testar_test(NULL);
}
