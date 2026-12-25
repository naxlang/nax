#include "tests/test.h"

// memmove, memcpy, memcmp and memset of libc (on linux_amd64 those of the runtime) against the same done a byte at a
// time, over sizes around every step of theirs and moves both ways, overlapping and apart
int main(void) {
    feature_testar_test(NULL);
}
