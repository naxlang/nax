#include "tests/test.h"

// read returns none in the caller's buffer (ssa_opt nrvo_mark) and copies the other results there through the var
// holding the buffer's address, which lowering makes in the entry block: the peephole keeps its def
int main(void) {
    feature_testar_test(NULL);
}
