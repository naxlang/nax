#include "tests/test.h"

// What dead frames left in the stack does not hide the live ones from the gc. On Windows it did: the walk up the frames
// went on from a slot of a C frame that nothing had written
int main(void) {
    feature_testar_test(NULL);
}
