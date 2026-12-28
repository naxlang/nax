// The C side of main.n. The object files are made with
//   clang -O2 -fno-stack-protector -c callee.c -target <arm64-apple-macos11|aarch64-linux-gnu|x86_64-linux-gnu|riscv64-linux-gnu>
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    float x, y, z;
} floats_t;

int64_t in_registers(int8_t a, uint8_t b, int16_t c, uint16_t d, bool e, int32_t f) {
    return (int64_t) a + 10 * (int64_t) b + 100 * (int64_t) c + 1000 * (int64_t) d + 100000 * (int64_t) e + f;
}

int64_t on_stack(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e, int64_t f, int64_t g, int64_t h, bool i, int32_t j,
                 int16_t k, int32_t l, int64_t m, int8_t n) {
    return a + b + c + d + e + f + g + h + i * 1000 + (int64_t) j * 3 + (int64_t) k * 5 + (int64_t) l * 7 + m * 11 + (int64_t) n * 13;
}

double floats_on_stack(double a, double b, double c, double d, double e, double f, double g, double h, float i, float j, floats_t k,
                       float l, double m) {
    return a + b + c + d + e + f + g + h + i * 10 + j * 100 + k.x + k.y * 2 + k.z * 3 + l * 1000 + m;
}

typedef int64_t (*ints_t)(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, bool, int32_t, int16_t, int32_t,
                          int64_t, int8_t);
typedef double (*reals_t)(double, double, double, double, double, double, double, double, float, float, floats_t, float, double);

int64_t calls_ints(ints_t f) {
    return f(1, 2, 3, 4, 5, 6, 7, 8, true, -9, -10, 11, 12, -13);
}

double calls_reals(reals_t f) {
    return f(1, 2, 3, 4, 5, 6, 7, 8, 0.5f, 1.5f, (floats_t) {2, 3, 4}, 2.5f, 100);
}
