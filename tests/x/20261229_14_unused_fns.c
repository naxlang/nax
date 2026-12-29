#include "src/build/build.h"
#include "tests/test.h"

int main(void) {
    feature_testar_test(NULL);

    // the last case as an archive: C code calls its #linkid fns, `unused` is not one of them
    build("main.x", true);
}
