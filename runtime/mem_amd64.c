#if defined(__LINUX) && defined(__AMD64)

/**
 * memcmp, memcpy, memmove and memset for linux_amd64 in place of musl's, which libc.a would link: its memcmp compares
 * a byte at a time, its memcpy starts a rep movsq for any size, its memmove copies backward a byte at a time
 * (std; rep movsb), and its memset tests a small size against 2, 6, 14, 30, 62 and 126 in turn, a branch each that
 * sizes which change from call to call mispredict. These move 16 bytes a step with SSE2, which every x86-64 has, as
 * glibc does without AVX. The runtime archive comes before libc.a on the link line, so a call of these links them.
 *
 * Built with -fno-builtin (CMakeLists.txt): the compiler would otherwise make a copy loop here a call of memcpy.
 */

#include <emmintrin.h>
#include <stddef.h>
#include <stdint.h>

typedef __m128i v128_t;

static inline v128_t load16(const unsigned char *p) {
    return _mm_loadu_si128((const v128_t *) p);
}

static inline void store16(unsigned char *p, v128_t v) {
    _mm_storeu_si128((v128_t *) p, v);
}

static inline uint64_t load8(const unsigned char *p) {
    uint64_t v;
    __builtin_memcpy(&v, p, 8);
    return v;
}

static inline void store8(unsigned char *p, uint64_t v) {
    __builtin_memcpy(p, &v, 8);
}

static inline uint32_t load4(const unsigned char *p) {
    uint32_t v;
    __builtin_memcpy(&v, p, 4);
    return v;
}

static inline void store4(unsigned char *p, uint32_t v) {
    __builtin_memcpy(p, &v, 4);
}

// the index of the first byte that differs in the 16 bytes at l and r, 16 when none does
static inline unsigned diff16(const unsigned char *l, const unsigned char *r) {
    unsigned same = (unsigned) _mm_movemask_epi8(_mm_cmpeq_epi8(load16(l), load16(r)));
    return __builtin_ctz(~same);
}

int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *l = a;
    const unsigned char *r = b;
    if (n >= 16) {
        size_t i = 0;
        for (; i + 64 <= n; i += 64) {
            v128_t e0 = _mm_cmpeq_epi8(load16(l + i), load16(r + i));
            v128_t e1 = _mm_cmpeq_epi8(load16(l + i + 16), load16(r + i + 16));
            v128_t e2 = _mm_cmpeq_epi8(load16(l + i + 32), load16(r + i + 32));
            v128_t e3 = _mm_cmpeq_epi8(load16(l + i + 48), load16(r + i + 48));
            v128_t all = _mm_and_si128(_mm_and_si128(e0, e1), _mm_and_si128(e2, e3));
            if (_mm_movemask_epi8(all) != 0xffff) {
                break;
            }
        }
        for (; i + 16 <= n; i += 16) {
            unsigned k = diff16(l + i, r + i);
            if (k < 16) {
                return l[i + k] - r[i + k];
            }
        }
        if (i < n) {
            // the last 16 bytes, over some that are already equal
            i = n - 16;
            unsigned k = diff16(l + i, r + i);
            if (k < 16) {
                return l[i + k] - r[i + k];
            }
        }
        return 0;
    }
    // under 16 bytes: the first and the last word, which overlap; byte swapped, they compare as the bytes do
    if (n >= 8) {
        uint64_t x = load8(l);
        uint64_t y = load8(r);
        if (x == y) {
            x = load8(l + n - 8);
            y = load8(r + n - 8);
            if (x == y) {
                return 0;
            }
        }
        return __builtin_bswap64(x) < __builtin_bswap64(y) ? -1 : 1;
    }
    if (n >= 4) {
        uint32_t x = load4(l);
        uint32_t y = load4(r);
        if (x == y) {
            x = load4(l + n - 4);
            y = load4(r + n - 4);
            if (x == y) {
                return 0;
            }
        }
        return __builtin_bswap32(x) < __builtin_bswap32(y) ? -1 : 1;
    }
    for (size_t i = 0; i < n; ++i) {
        if (l[i] != r[i]) {
            return l[i] - r[i];
        }
    }
    return 0;
}

/**
 * Up to 64 bytes: every load before the first store, so it is also a memmove. Overlapping loads cover the sizes
 * between the powers of two.
 */
static inline void copy_small(unsigned char *d, const unsigned char *s, size_t n) {
    if (n > 32) {
        v128_t a = load16(s);
        v128_t b = load16(s + 16);
        v128_t c = load16(s + n - 32);
        v128_t e = load16(s + n - 16);
        store16(d, a);
        store16(d + 16, b);
        store16(d + n - 32, c);
        store16(d + n - 16, e);
    } else if (n > 16) {
        v128_t a = load16(s);
        v128_t b = load16(s + n - 16);
        store16(d, a);
        store16(d + n - 16, b);
    } else if (n >= 8) {
        uint64_t a = load8(s);
        uint64_t b = load8(s + n - 8);
        store8(d, a);
        store8(d + n - 8, b);
    } else if (n >= 4) {
        uint32_t a = load4(s);
        uint32_t b = load4(s + n - 4);
        store4(d, a);
        store4(d + n - 4, b);
    } else if (n > 0) {
        unsigned char a = s[0];
        unsigned char b = s[n / 2];
        unsigned char c = s[n - 1];
        d[0] = a;
        d[n / 2] = b;
        d[n - 1] = c;
    }
}

// from this size on a rep movsb, which the cpu runs a cache line at a time (ERMSB), is as fast as the vector loop
#define REP_MOVSB_FROM 2048

/**
 * Forward, so it is also a memmove when d is below s: each 64 bytes are loaded before they are stored, and the last
 * 64, loaded first, are stored last. No restrict on the pointers, memmove calls it with ones that overlap.
 */
void *memcpy(void *dst, const void *src, size_t n) {
    unsigned char *d = dst;
    const unsigned char *s = src;
    if (n <= 64) {
        copy_small(d, s, n);
        return dst;
    }
    if (n >= REP_MOVSB_FROM) {
        // rep movsb to d 64 byte aligned: to d 16 bytes off a line, the rows of a 6K frame cpui-x copies take a
        // fifth longer. The first 64 bytes, loaded first, are stored last.
        v128_t h0 = load16(s);
        v128_t h1 = load16(s + 16);
        v128_t h2 = load16(s + 32);
        v128_t h3 = load16(s + 48);
        size_t skip = -(uintptr_t) d & 63;
        unsigned char *rd = d + skip;
        const unsigned char *rs = s + skip;
        size_t rn = n - skip;
        __asm__ volatile("rep movsb" : "+D"(rd), "+S"(rs), "+c"(rn) : : "memory");
        store16(d, h0);
        store16(d + 16, h1);
        store16(d + 32, h2);
        store16(d + 48, h3);
        return dst;
    }
    v128_t t0 = load16(s + n - 64);
    v128_t t1 = load16(s + n - 48);
    v128_t t2 = load16(s + n - 32);
    v128_t t3 = load16(s + n - 16);
    for (size_t i = 0; i + 64 < n; i += 64) {
        v128_t a = load16(s + i);
        v128_t b = load16(s + i + 16);
        v128_t c = load16(s + i + 32);
        v128_t e = load16(s + i + 48);
        store16(d + i, a);
        store16(d + i + 16, b);
        store16(d + i + 32, c);
        store16(d + i + 48, e);
    }
    store16(d + n - 64, t0);
    store16(d + n - 48, t1);
    store16(d + n - 32, t2);
    store16(d + n - 16, t3);
    return dst;
}

/**
 * d above s and overlapping: backward, 64 bytes a step from the end. A step stores above all it has still to load,
 * and the first 64 bytes, loaded first, are stored last.
 */
void *memmove(void *dst, const void *src, size_t n) {
    if ((uintptr_t) dst - (uintptr_t) src >= n || n <= 64) {
        return memcpy(dst, src, n);
    }
    unsigned char *d = dst;
    const unsigned char *s = src;
    v128_t h0 = load16(s);
    v128_t h1 = load16(s + 16);
    v128_t h2 = load16(s + 32);
    v128_t h3 = load16(s + 48);
    for (size_t i = n; i > 64;) {
        i -= 64;
        v128_t a = load16(s + i);
        v128_t b = load16(s + i + 16);
        v128_t c = load16(s + i + 32);
        v128_t e = load16(s + i + 48);
        store16(d + i, a);
        store16(d + i + 16, b);
        store16(d + i + 32, c);
        store16(d + i + 48, e);
    }
    store16(d, h0);
    store16(d + 16, h1);
    store16(d + 32, h2);
    store16(d + 48, h3);
    return dst;
}

/**
 * Up to 64 bytes two or four stores of one size class that overlap in the middle, then 64 bytes a step and the last
 * 64 over bytes already set; rep stosb from the size rep movsb takes over.
 */
void *memset(void *dst, int c, size_t n) {
    unsigned char *d = dst;
    if (n <= 16) {
        uint64_t word = (uint64_t) (unsigned char) c * 0x0101010101010101ull;
        if (n >= 8) {
            store8(d, word);
            store8(d + n - 8, word);
        } else if (n >= 4) {
            store4(d, (uint32_t) word);
            store4(d + n - 4, (uint32_t) word);
        } else if (n > 0) {
            d[0] = (unsigned char) c;
            d[n / 2] = (unsigned char) c;
            d[n - 1] = (unsigned char) c;
        }
        return dst;
    }
    v128_t v = _mm_set1_epi8((char) c);
    if (n <= 32) {
        store16(d, v);
        store16(d + n - 16, v);
        return dst;
    }
    if (n <= 64) {
        store16(d, v);
        store16(d + 16, v);
        store16(d + n - 32, v);
        store16(d + n - 16, v);
        return dst;
    }
    if (n >= REP_MOVSB_FROM) {
        // rep stosb to d 64 byte aligned, as rep movsb in memcpy, after the first 64 bytes
        store16(d, v);
        store16(d + 16, v);
        store16(d + 32, v);
        store16(d + 48, v);
        size_t skip = -(uintptr_t) d & 63;
        unsigned char *rd = d + skip;
        size_t rn = n - skip;
        __asm__ volatile("rep stosb" : "+D"(rd), "+c"(rn) : "a"(c) : "memory");
        return dst;
    }
    for (size_t i = 0; i + 64 < n; i += 64) {
        store16(d + i, v);
        store16(d + i + 16, v);
        store16(d + i + 32, v);
        store16(d + i + 48, v);
    }
    store16(d + n - 64, v);
    store16(d + n - 48, v);
    store16(d + n - 32, v);
    store16(d + n - 16, v);
    return dst;
}

#endif
