#include <stdint.h>
#include <string.h>

typedef struct {
    int32_t a;
    int32_t b;
} pair32_t;

typedef struct {
    int64_t a;
    int64_t b;
} pair64_t;

typedef struct {
    double x;
    double y;
    double z;
} point_t;

typedef struct {
    int64_t a[5];
} large_t;

typedef int64_t (*nax_mixed_callback_t)(int64_t, double, int64_t, double,
                                           int64_t, double, int64_t, double);

int64_t c_mixed_slots(int64_t a, double b, int64_t c, double d, int64_t e,
                      double f, int64_t g, double h) {
    return a + (int64_t) b + c + (int64_t) d + e + (int64_t) f + g +
           (int64_t) h;
}

int64_t c_pair32(pair32_t value) {
    return (int64_t) value.a * 1000 + value.b;
}

int64_t c_pair64(pair64_t value) {
    return value.a * 1000 + value.b;
}

pair64_t c_make_pair64(int64_t a, int64_t b) {
    pair64_t result = {a, b};
    return result;
}

int64_t c_point(point_t value, double scale) {
    return (int64_t) ((value.x * 100 + value.y * 10 + value.z) * scale);
}

point_t c_make_point(double x, double y, double z) {
    point_t result = {x, y, z};
    return result;
}

int64_t c_large(int64_t before, large_t value, int64_t after) {
    int64_t result = before * 1000 + after;
    for (int i = 0; i < 5; i++) result += value.a[i];
    value.a[0] = -1; // the copy is the callee's own
    return result;
}

large_t c_make_large(int64_t first) {
    large_t result;
    for (int i = 0; i < 5; i++) result.a[i] = first + i;
    return result;
}

// more arguments than either ABI has registers, of every width
int64_t c_stack_args(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e,
                     int64_t f, int64_t g, int64_t h, int8_t i, int16_t j,
                     int32_t k, float l, double m) {
    return a + b + c + d + e + f + g + h + i * 10 + j * 100 + k * 1000 +
           (int64_t) (l * 10) + (int64_t) (m * 100);
}

int64_t c_call_nax(nax_mixed_callback_t callback) {
    return callback(1, 2.0, 3, 4.0, 5, 6.0, 7, 8.0);
}

int64_t c_check_xmm_nonvolatile(nax_mixed_callback_t callback) {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    static const uint64_t expected[2] = {
            UINT64_C(0x0123456789abcdef),
            UINT64_C(0xfedcba9876543210),
    };
    uint64_t actual[2] = {0, 0};
    __asm__ volatile("movdqu %0, %%xmm6" : : "m"(expected[0]) : "xmm6");
    int64_t result = callback(1, 2.0, 3, 4.0, 5, 6.0, 7, 8.0);
    __asm__ volatile("movdqu %%xmm6, %0" : "=m"(actual[0]));
    return memcmp(expected, actual, sizeof(expected)) == 0 ? result : -1;
#elif defined(__aarch64__)
    // a callee keeps the low half of v8-v15 and x19-x28
    register double kept_float __asm__("d8") = 1.25;
    register int64_t kept_int __asm__("x19") = 77;
    __asm__ volatile("" : "+w"(kept_float), "+r"(kept_int));
    int64_t result = callback(1, 2.0, 3, 4.0, 5, 6.0, 7, 8.0);
    __asm__ volatile("" : "+w"(kept_float), "+r"(kept_int));
    return kept_float == 1.25 && kept_int == 77 ? result : -1;
#else
    return callback(1, 2.0, 3, 4.0, 5, 6.0, 7, 8.0);
#endif
}
