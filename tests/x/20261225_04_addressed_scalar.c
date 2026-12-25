#include "tests/test.h"

// a scalar whose address a call gets changes there: its value before the call is not its value after
int main(void) {
    feature_testar_test(NULL);
}
