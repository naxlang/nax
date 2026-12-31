#ifndef NAX_ARM64_LOGICAL_IMM_H
#define NAX_ARM64_LOGICAL_IMM_H

#include <stdint.h>

/**
 * The immediate of and, orr and eor is a pattern, not a number: a run of ones, rotated to the right, in an element of
 * 2, 4, 8, 16, 32 or 64 bits that fills the register. Returns its 13 bits N:immr:imms, or -1 when value is no such
 * pattern. size is that of the register, 4 or 8 bytes
 */
static inline int32_t arm64_logical_imm(uint64_t value, int64_t size) {
    if (size == 4) {
        value = (value & 0xFFFFFFFFU) | value << 32;
    }
    if (value == 0 || value == UINT64_MAX) {
        return -1;
    }

    int bits = 64;
    while (bits > 2) {
        int half = bits / 2;
        uint64_t low = (1ULL << half) - 1;
        if ((value & low) != ((value >> half) & low)) {
            break;
        }
        bits = half;
    }

    uint64_t mask = bits == 64 ? UINT64_MAX : (1ULL << bits) - 1;
    value &= mask;
    int ones = __builtin_popcountll(value);
    uint64_t run = (1ULL << ones) - 1;
    for (int rotate = 0; rotate < bits; ++rotate) {
        uint64_t rotated = rotate == 0 ? run : ((run >> rotate) | (run << (bits - rotate))) & mask;
        if (rotated == value) {
            // the ones above the count in imms say how wide an element is, N is set for 64 bits
            int imms = ((~(bits - 1) << 1) & 0x3F) | (ones - 1);
            return (bits == 64) << 12 | rotate << 6 | imms;
        }
    }
    return -1;
}

#endif // NAX_ARM64_LOGICAL_IMM_H
