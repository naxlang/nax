#include "tests/test.h"

// a small program on Linux takes a few hundred KB: malloc has no huge pages to begin with, of which one is 2 MB. riscv64 is
// tested in an emulator, whose own memory /proc tells
int main(void) {
    feature_testar_test(NULL);
}
