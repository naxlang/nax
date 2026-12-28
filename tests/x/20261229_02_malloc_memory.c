#include "tests/test.h"

// a small program on Linux takes a few hundred KB: malloc has no huge pages to begin with, of which one is 2 MB
int main(void) {
    feature_testar_test(NULL);
}
