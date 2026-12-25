#include "tests/test.h"

// divides by a power of two, structs in registers built from narrow fields, sqrt, conditional moves and jumps to
// jumps: what the amd64 backend makes of them computes what the plain instructions do
int main(void) {
    feature_testar_test(NULL);
}
