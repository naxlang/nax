#include "tests/test.h"

// The heap goes on at another address when something else lies where its next arena should be. It ended with
// `out of memory: page allocation failed`, now and then on Windows, where the system may put anything there
int main(void) {
    feature_testar_test(NULL);
}
