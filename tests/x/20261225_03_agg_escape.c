#include "tests/test.h"

// pointers into a copied or split aggregate: derived by a field, by a variable index or through a param that is
// assigned again, and the copy is kept or the fields are read where those pointers can change them
int main(void) {
    feature_testar_test(NULL);
}
