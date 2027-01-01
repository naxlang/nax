// Scans over JSON text, for json
import arch.bits

fn at(anyptr p, int i):u8 { return *((p + i as anyptr) as ptr<u8>) }

// how many 0 bits are below the lowest 1 of a, which is not 0
#target arm64, amd64
#inline always
asm ctz(u64 a):u64 {
    u64 n = bits.CTZ64 a
    RET n
}

#target riscv64
fn ctz(u64 a):u64 {
    u64 n = 0
    for (a & 1) == 0 {
        a = a >> 1
        n += 1
    }
    return n
}

// How many of the n bytes at p are ASCII that stands for itself in a string: no control character, no quote and no
// backslash. 8 bytes at a time, with the zero byte test of Hacker's Delight (6-1) as in serde_json
pub fn plain(anyptr p, int n):int {
    u64 ones = 0x0101010101010101
    int i = 0
    for i + 8 <= n {
        u64 x = *((p + i as anyptr) as ptr<u64>)
        u64 found = (x | (x - ones * 0x20) | ((x ^ (ones * 0x22)) - ones) | ((x ^ (ones * 0x5c)) - ones)) & (ones * 0x80)
        if found != 0 {
            return i + (ctz(found) >> 3) as int
        }
        i += 8
    }
    for i < n {
        u8 c = at(p, i)
        if c < 0x20 || c == 0x22 || c == 0x5c || c >= 0x80 {
            break
        }
        i += 1
    }
    return i
}

// How many bytes the UTF-8 sequence at the start of the n bytes at p has, 0 when it is none
pub fn utf8_len(anyptr p, int n):int {
    if n == 0 {
        return 0
    }
    u8 first = at(p, 0)
    int len = 0
    u8 low = 0x80               // what the second byte can be: no overlong form, no surrogate, nothing above 0x10ffff
    u8 high = 0xbf
    if first < 0x80 {
        return 1
    } else if first >= 0xc2 && first <= 0xdf {
        len = 2
    } else if first >= 0xe0 && first <= 0xef {
        len = 3
        if first == 0xe0 {
            low = 0xa0
        } else if first == 0xed {
            high = 0x9f
        }
    } else if first >= 0xf0 && first <= 0xf4 {
        len = 4
        if first == 0xf0 {
            low = 0x90
        } else if first == 0xf4 {
            high = 0x8f
        }
    } else {
        return 0
    }

    if len > n || at(p, 1) < low || at(p, 1) > high {
        return 0
    }
    for i in 2..len {
        if (at(p, i) & 0xc0) != 0x80 {
            return 0
        }
    }
    return len
}

// writes the character as UTF-8 to p and returns how many bytes that are, at most 4
pub fn write_utf8(anyptr p, int c):int {
    var out = p as ptr<[u8;4]>
    if c < 0x80 {
        out[0] = c as u8
        return 1
    }
    if c < 0x800 {
        out[0] = (0xc0 | (c >> 6)) as u8
        out[1] = (0x80 | (c & 0x3f)) as u8
        return 2
    }
    if c < 0x10000 {
        out[0] = (0xe0 | (c >> 12)) as u8
        out[1] = (0x80 | ((c >> 6) & 0x3f)) as u8
        out[2] = (0x80 | (c & 0x3f)) as u8
        return 3
    }
    out[0] = (0xf0 | (c >> 18)) as u8
    out[1] = (0x80 | ((c >> 12) & 0x3f)) as u8
    out[2] = (0x80 | ((c >> 6) & 0x3f)) as u8
    out[3] = (0x80 | (c & 0x3f)) as u8
    return 4
}

// where the blanks from i on end in the n bytes at p
pub fn skip_blanks(anyptr p, int i, int n):int {
    for i < n {
        u8 c = at(p, i)
        if c > 0x20 || (c != 0x20 && c != 0x0a && c != 0x0d && c != 0x09) {
            break
        }
        i += 1
    }
    return i
}
