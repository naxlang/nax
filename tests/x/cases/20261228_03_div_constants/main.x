// Divides by constants, which are multiplies and shifts, and by the same number in a var, which is a divide
int bad = 0

#inline never
fn check_i8(i8 n, i8 d, i8 q, i8 r) {
    if q != n / d || r != n % d {
        bad += 1
        println('i8', n, d, q, r)
    }
}

#inline never
fn all_i8(i8 n) {
    check_i8(n, 2, n / 2, n % 2)
    check_i8(n, 3, n / 3, n % 3)
    check_i8(n, 7, n / 7, n % 7)
    check_i8(n, 10, n / 10, n % 10)
    check_i8(n, 64, n / 64, n % 64)
    check_i8(n, 100, n / 100, n % 100)
    check_i8(n, 127, n / 127, n % 127)
}

#inline never
fn check_u8(u8 n, u8 d, u8 q, u8 r) {
    if q != n / d || r != n % d {
        bad += 1
        println('u8', n, d, q, r)
    }
}

#inline never
fn all_u8(u8 n) {
    check_u8(n, 2, n / 2, n % 2)
    check_u8(n, 3, n / 3, n % 3)
    check_u8(n, 7, n / 7, n % 7)
    check_u8(n, 10, n / 10, n % 10)
    check_u8(n, 64, n / 64, n % 64)
    check_u8(n, 100, n / 100, n % 100)
    check_u8(n, 128, n / 128, n % 128)
    check_u8(n, 255, n / 255, n % 255)
}

#inline never
fn check_i16(i16 n, i16 d, i16 q, i16 r) {
    if q != n / d || r != n % d {
        bad += 1
        println('i16', n, d, q, r)
    }
}

#inline never
fn all_i16(i16 n) {
    check_i16(n, 2, n / 2, n % 2)
    check_i16(n, 3, n / 3, n % 3)
    check_i16(n, 7, n / 7, n % 7)
    check_i16(n, 10, n / 10, n % 10)
    check_i16(n, 64, n / 64, n % 64)
    check_i16(n, 100, n / 100, n % 100)
    check_i16(n, 255, n / 255, n % 255)
    check_i16(n, 641, n / 641, n % 641)
    check_i16(n, 1000, n / 1000, n % 1000)
    check_i16(n, 16384, n / 16384, n % 16384)
    check_i16(n, 32767, n / 32767, n % 32767)
}

#inline never
fn check_u16(u16 n, u16 d, u16 q, u16 r) {
    if q != n / d || r != n % d {
        bad += 1
        println('u16', n, d, q, r)
    }
}

#inline never
fn all_u16(u16 n) {
    check_u16(n, 2, n / 2, n % 2)
    check_u16(n, 3, n / 3, n % 3)
    check_u16(n, 7, n / 7, n % 7)
    check_u16(n, 10, n / 10, n % 10)
    check_u16(n, 64, n / 64, n % 64)
    check_u16(n, 100, n / 100, n % 100)
    check_u16(n, 255, n / 255, n % 255)
    check_u16(n, 641, n / 641, n % 641)
    check_u16(n, 1000, n / 1000, n % 1000)
    check_u16(n, 32768, n / 32768, n % 32768)
    check_u16(n, 65535, n / 65535, n % 65535)
}

#inline never
fn check_i32(i32 n, i32 d, i32 q, i32 r) {
    if q != n / d || r != n % d {
        bad += 1
        println('i32', n, d, q, r)
    }
}

#inline never
fn all_i32(i32 n) {
    check_i32(n, 2, n / 2, n % 2)
    check_i32(n, 3, n / 3, n % 3)
    check_i32(n, 7, n / 7, n % 7)
    check_i32(n, 10, n / 10, n % 10)
    check_i32(n, 64, n / 64, n % 64)
    check_i32(n, 100, n / 100, n % 100)
    check_i32(n, 255, n / 255, n % 255)
    check_i32(n, 641, n / 641, n % 641)
    check_i32(n, 1000, n / 1000, n % 1000)
    check_i32(n, 65537, n / 65537, n % 65537)
    check_i32(n, 1000000007, n / 1000000007, n % 1000000007)
    check_i32(n, 1073741824, n / 1073741824, n % 1073741824)
    check_i32(n, 2147483647, n / 2147483647, n % 2147483647)
}

#inline never
fn check_u32(u32 n, u32 d, u32 q, u32 r) {
    if q != n / d || r != n % d {
        bad += 1
        println('u32', n, d, q, r)
    }
}

#inline never
fn all_u32(u32 n) {
    check_u32(n, 2, n / 2, n % 2)
    check_u32(n, 3, n / 3, n % 3)
    check_u32(n, 7, n / 7, n % 7)
    check_u32(n, 10, n / 10, n % 10)
    check_u32(n, 64, n / 64, n % 64)
    check_u32(n, 100, n / 100, n % 100)
    check_u32(n, 255, n / 255, n % 255)
    check_u32(n, 641, n / 641, n % 641)
    check_u32(n, 1000, n / 1000, n % 1000)
    check_u32(n, 65537, n / 65537, n % 65537)
    check_u32(n, 1000000007, n / 1000000007, n % 1000000007)
    check_u32(n, 2147483648, n / 2147483648, n % 2147483648)
    check_u32(n, 4294967295, n / 4294967295, n % 4294967295)
}

#inline never
fn check_i64(i64 n, i64 d, i64 q, i64 r) {
    if q != n / d || r != n % d {
        bad += 1
        println('i64', n, d, q, r)
    }
}

#inline never
fn all_i64(i64 n) {
    check_i64(n, 2, n / 2, n % 2)
    check_i64(n, 3, n / 3, n % 3)
    check_i64(n, 7, n / 7, n % 7)
    check_i64(n, 10, n / 10, n % 10)
    check_i64(n, 64, n / 64, n % 64)
    check_i64(n, 100, n / 100, n % 100)
    check_i64(n, 255, n / 255, n % 255)
    check_i64(n, 641, n / 641, n % 641)
    check_i64(n, 1000, n / 1000, n % 1000)
    check_i64(n, 65537, n / 65537, n % 65537)
    check_i64(n, 1000000007, n / 1000000007, n % 1000000007)
    check_i64(n, 2147483648, n / 2147483648, n % 2147483648)
    check_i64(n, 4294967296, n / 4294967296, n % 4294967296)
    check_i64(n, 1000000000000000000, n / 1000000000000000000, n % 1000000000000000000)
    check_i64(n, 4611686018427387904, n / 4611686018427387904, n % 4611686018427387904)
    check_i64(n, 9223372036854775807, n / 9223372036854775807, n % 9223372036854775807)
}

#inline never
fn check_u64(u64 n, u64 d, u64 q, u64 r) {
    if q != n / d || r != n % d {
        bad += 1
        println('u64', n, d, q, r)
    }
}

#inline never
fn all_u64(u64 n) {
    check_u64(n, 2, n / 2, n % 2)
    check_u64(n, 3, n / 3, n % 3)
    check_u64(n, 7, n / 7, n % 7)
    check_u64(n, 10, n / 10, n % 10)
    check_u64(n, 64, n / 64, n % 64)
    check_u64(n, 100, n / 100, n % 100)
    check_u64(n, 255, n / 255, n % 255)
    check_u64(n, 641, n / 641, n % 641)
    check_u64(n, 1000, n / 1000, n % 1000)
    check_u64(n, 65537, n / 65537, n % 65537)
    check_u64(n, 1000000007, n / 1000000007, n % 1000000007)
    check_u64(n, 2147483648, n / 2147483648, n % 2147483648)
    check_u64(n, 4294967296, n / 4294967296, n % 4294967296)
    check_u64(n, 1000000000000000000, n / 1000000000000000000, n % 1000000000000000000)
    check_u64(n, 4611686018427387904, n / 4611686018427387904, n % 4611686018427387904)
    check_u64(n, 9223372036854775807, n / 9223372036854775807, n % 9223372036854775807)
}

// the quotient and the remainder of one number, and digits as they are written
#inline never
fn digits(int n):int {
    int sum = 0
    for n > 0 {
        sum = sum * 31 + n % 10
        n = n / 10
    }
    return sum
}

fn main() {
    u64 s = 0
    [u64; 24] edges = [0, 3, 7, 10, 64, 100, 127, 128, 255, 641, 1000, 32767, 32768, 65535, 65537, 1000000007, 2147483647, 2147483648, 4294967295, 4294967296, 1000000000000000000, 4611686018427387904, 9223372036854775807, 9999999999999999999]
    for int i = 0; i < 256; i += 1 {
        all_i8(i as i8)
    }
    for int i = 0; i < 256; i += 1 {
        all_u8(i as u8)
    }
    for int i = 0; i < 24; i += 1 {
        for int k = 0; k < 3; k += 1 {
            all_i16((edges[i] + k as u64 - 1) as i16)
            all_i16((1 as u64 - edges[i] - k as u64) as i16)
        }
    }
    s = 88172645463325252
    for int i = 0; i < 2000; i += 1 {
        s = s ^ (s << 13)
        s = s ^ (s >> 7)
        s = s ^ (s << 17)
        all_i16((s >> (i as u64 % 15)) as i16)
    }
    for int i = 0; i < 24; i += 1 {
        for int k = 0; k < 3; k += 1 {
            all_u16((edges[i] + k as u64 - 1) as u16)
            all_u16((1 as u64 - edges[i] - k as u64) as u16)
        }
    }
    s = 88172645463325252
    for int i = 0; i < 2000; i += 1 {
        s = s ^ (s << 13)
        s = s ^ (s >> 7)
        s = s ^ (s << 17)
        all_u16((s >> (i as u64 % 15)) as u16)
    }
    for int i = 0; i < 24; i += 1 {
        for int k = 0; k < 3; k += 1 {
            all_i32((edges[i] + k as u64 - 1) as i32)
            all_i32((1 as u64 - edges[i] - k as u64) as i32)
        }
    }
    s = 88172645463325252
    for int i = 0; i < 2000; i += 1 {
        s = s ^ (s << 13)
        s = s ^ (s >> 7)
        s = s ^ (s << 17)
        all_i32((s >> (i as u64 % 31)) as i32)
    }
    for int i = 0; i < 24; i += 1 {
        for int k = 0; k < 3; k += 1 {
            all_u32((edges[i] + k as u64 - 1) as u32)
            all_u32((1 as u64 - edges[i] - k as u64) as u32)
        }
    }
    s = 88172645463325252
    for int i = 0; i < 2000; i += 1 {
        s = s ^ (s << 13)
        s = s ^ (s >> 7)
        s = s ^ (s << 17)
        all_u32((s >> (i as u64 % 31)) as u32)
    }
    for int i = 0; i < 24; i += 1 {
        for int k = 0; k < 3; k += 1 {
            all_i64((edges[i] + k as u64 - 1) as i64)
            all_i64((1 as u64 - edges[i] - k as u64) as i64)
        }
    }
    s = 88172645463325252
    for int i = 0; i < 2000; i += 1 {
        s = s ^ (s << 13)
        s = s ^ (s >> 7)
        s = s ^ (s << 17)
        all_i64((s >> (i as u64 % 63)) as i64)
    }
    for int i = 0; i < 24; i += 1 {
        for int k = 0; k < 3; k += 1 {
            all_u64((edges[i] + k as u64 - 1) as u64)
            all_u64((1 as u64 - edges[i] - k as u64) as u64)
        }
    }
    s = 88172645463325252
    for int i = 0; i < 2000; i += 1 {
        s = s ^ (s << 13)
        s = s ^ (s >> 7)
        s = s ^ (s << 17)
        all_u64((s >> (i as u64 % 63)) as u64)
    }
    println(bad, digits(9081726354), -7 / 2, -7 % 3, 254 as u8 / 3)
}
