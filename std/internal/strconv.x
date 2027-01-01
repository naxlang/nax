// Numbers to text and text to numbers, for fmt, strings and json.
//
// Floats after Russ Cox, "Floating-Point Printing and Parsing Can Be Simple And Fast", https://research.swtch.com/fp,
// with its names where there are some. Go's strconv works the same way.
import arch.bits
import internal.ascii
import internal.pow10
import libc

const F64_BITS = 52
const F32_BITS = 23

const PAIRS = '00010203040506070809101112131415161718192021222324252627282930313233343536373839404142434445464748495051525354555657585960616263646566676869707172737475767778798081828384858687888990919293949596979899'

// the high half of a * b
#target arm64, amd64
#inline always
asm mulhi(u64 a, u64 b):u64 {
    u64 hi = bits.MULHI64 a, b
    RET hi
}

#target riscv64
fn mulhi(u64 a, u64 b):u64 {
    u64 a0 = a & 0xffffffff
    u64 a1 = a >> 32
    u64 b0 = b & 0xffffffff
    u64 b1 = b >> 32
    u64 mid = a1 * b0 + ((a0 * b0) >> 32)
    u64 mid2 = a0 * b1 + (mid & 0xffffffff)
    return a1 * b1 + (mid >> 32) + (mid2 >> 32)
}

// how many 0 bits are above the highest 1 of a, which is not 0
#target arm64, amd64
#inline always
asm clz(u64 a):u64 {
    u64 n = bits.CLZ64 a
    RET n
}

#target riscv64
fn clz(u64 a):u64 {
    u64 n = 0
    for a >> 63 == 0 {
        a = a << 1
        n += 1
    }
    return n
}

// floor(log2 10^p)
fn log2_pow10(int p):int { return (p * 108853) >> 15 }

// floor(log10 2^e)
fn log10_pow2(int e):int { return (e * 78913) >> 18 }

fn put(anyptr p, int i, u8 c) { *((p + i as anyptr) as ptr<u8>) = c }

// ---------------------------------------------- whole numbers --------------------------------------------------------

fn count_digits(u64 v):int {
    v = v | 1
    int n = log10_pow2(64 - clz(v) as int)
    return v >= *((pow10.WHOLE.ref() + (n * 8) as anyptr) as ptr<u64>) ? n + 1 : n
}

// writes v to p, with zeros in front when it has less than min digits, and returns how many bytes that are
pub fn write_uint(anyptr p, u64 v, int min):int {
    int n = count_digits(v)
    if n < min {
        n = min
    }
    write_digits(p, v, n)
    return n
}

// writes the n lowest digits of v
fn write_digits(anyptr p, u64 v, int n) {
    anyptr pairs = PAIRS.ref()
    for n >= 2 {
        n -= 2
        u64 rest = v / 100
        int pair = (v - rest * 100) as int
        *((p + n as anyptr) as ptr<u16>) = *((pairs + (pair * 2) as anyptr) as ptr<u16>)
        v = rest
    }
    if n == 1 {
        put(p, 0, (v % 10) as u8 + 48)
    }
}

// the digits at the start of a text
pub type uint_t = struct {
    u64 value
    int len             // how many bytes it has
    bool overflow       // it does not fit a u64
}

// Whether 8 bytes are all decimal digits, and the number that they are. After Daniel Lemire, "Number Parsing at a Gigabyte
// per Second", https://arxiv.org/abs/2101.11408, as in Rust's dec2flt
fn is_8_digits(u64 bytes):bool {
    return (((bytes + 0x4646464646464646) | (bytes - 0x3030303030303030)) & 0x8080808080808080) == 0
}

fn read_8_digits(u64 bytes):u64 {
    u64 mask = 0x000000ff000000ff
    u64 x = bytes - 0x3030303030303030
    x = x * 10 + (x >> 8)
    return (((x & mask) * 0x000f424000000064 + ((x >> 16) & mask) * 0x0000271000000001) >> 32) & 0xffffffff
}

// reads the digits of base 8, 10 or 16 at the start of the n bytes at p
pub fn read_uint(ptr<uint_t> out, anyptr p, int n, u64 base) {
    u64 value = 0
    bool overflow = false
    int i = 0
    for base == 10 && i <= 8 && i + 8 <= n {
        u64 bytes = *((p + i as anyptr) as ptr<u64>)
        if !is_8_digits(bytes) {
            break
        }
        value = value * 100000000 + read_8_digits(bytes)
        i += 8
    }
    for i < n {
        u64 digit = *((p + i as anyptr) as ptr<u8>) as u64 - 48
        if digit > 9 {
            digit = (digit | 32) - 39       // 'a' and 'A' to 10
            if digit < 10 {
                break
            }
        }
        if digit >= base {
            break
        }
        if i >= 16 && (mulhi(value, base) != 0 || value * base > 0xffffffffffffffff - digit) {
            overflow = true
        }
        value = value * base + digit
        i += 1
    }
    out.value = value
    out.len = i
    out.overflow = overflow
}

// ---------------------------------------------- floats --------------------------------------------------------------

// x * 2^e * 10^p for s = scale_shift(e, p), as four times the value with its last bit set when anything was cut off:
// that is enough to round it in any way. x has its highest bit set, and s is in 0..63
fn scale(u64 x, int p, int s):u64 {
    anyptr at = pow10.POWERS.ref() + ((p - pow10.MIN) * 16) as anyptr
    u64 power = *(at as ptr<u64>)
    u64 hi = mulhi(x, power)
    if hi >> (s as u64) << (s as u64) != hi {
        return hi >> (s as u64) | 1
    }

    // the low half of the power decides only when all the bits to cut off are 0
    u64 mid = x * power
    u64 mid2 = mulhi(x, *((at + 8) as ptr<u64>))
    if mid < mid2 {
        hi -= 1
    }
    return hi >> (s as u64) | (mid - mid2 > 1 ? 1 : 0)
}

fn scale_shift(int e, int p):int { return -(e + log2_pow10(p) + 3) }

// half to even, of what scale gives
fn round(u64 scaled):u64 { return (scaled + 1 + ((scaled >> 2) & 1)) >> 2 }

fn f64_bits(f64 v):u64 { return *(&v as anyptr as ptr<u64>) }

// A finite number: mantissa * 2^exp, with the highest bit of the mantissa set, or 0
type binary_t = struct {
    u64 mantissa
    int exp
    bool negative
}

fn unpack(ptr<binary_t> out, f64 v, int mantissa_bits) {
    u64 bits = f64_bits(v)
    out.negative = bits >> 63 == 1
    int bias = 1075
    int exp = (bits >> 52) as int & 0x7ff
    if mantissa_bits == F32_BITS {
        f32 single = v as f32
        bits = *(&single as anyptr as ptr<u32>) as u64
        bias = 150
        exp = (bits >> 23) as int & 0xff
    }

    u64 hidden = (1 as u64) << (mantissa_bits as u64)
    u64 mantissa = bits & (hidden - 1)
    if exp == 0 {
        exp = 1
    } else {
        mantissa = mantissa | hidden
    }
    if mantissa == 0 {
        out.mantissa = 0
        return
    }
    u64 shift = clz(mantissa)
    out.mantissa = mantissa << shift
    out.exp = exp - bias - shift as int
}

// Writes the shortest text that reads back as v, and returns how many bytes that are, at most 25. The form is the one
// of JavaScript and of Go's encoding/json: an exponent below 1e-6 and from 1e21 on. single: v is an f32. v is finite
pub fn write_float(anyptr p, f64 v, bool single):int {
    int mantissa_bits = single ? F32_BITS : F64_BITS
    var b = binary_t{}
    unpack(&b, v, mantissa_bits)
    int n = 0
    if b.negative {
        put(p, 0, ascii.MINUS)
        n = 1
    }
    if b.mantissa == 0 {
        put(p, n, ascii.ZERO)
        return n + 1
    }

    // The numbers from low to high round to v, both included when its mantissa is even. Below a power of two they are
    // closer together
    int zeros = 63 - mantissa_bits
    int lowest = (single ? -149 : -1074) - zeros
    int power = 0
    u64 low = 0
    if b.mantissa == (1 as u64) << 63 && b.exp > lowest {
        power = -(((b.exp + zeros) * 631305 - 261663) >> 21)        // -floor(log10(3/4 * 2^e))
        low = b.mantissa - ((1 as u64) << ((zeros - 2) as u64))
    } else {
        if b.exp < lowest {
            zeros += lowest - b.exp
        }
        power = -log10_pow2(b.exp + zeros)
        low = b.mantissa - ((1 as u64) << ((zeros - 1) as u64))
    }
    u64 high = b.mantissa + ((1 as u64) << ((zeros - 1) as u64))
    u64 odd = (b.mantissa >> (zeros as u64)) & 1

    int shift = scale_shift(b.exp, power)
    u64 min = (scale(low, power, shift) + odd + 3) >> 2
    u64 max = (scale(high, power, shift) - odd) >> 2
    u64 digits = max / 10
    int exp = -power
    if digits * 10 >= min {
        exp += 1
        for digits % 100000000 == 0 {
            digits = digits / 100000000
            exp += 8
        }
        if digits % 10000 == 0 {
            digits = digits / 10000
            exp += 4
        }
        if digits % 100 == 0 {
            digits = digits / 100
            exp += 2
        }
        if digits % 10 == 0 {
            digits = digits / 10
            exp += 1
        }
    } else if min == max {
        digits = min
    } else {
        digits = round(scale(b.mantissa, power, shift))
    }

    anyptr out = p + n as anyptr
    int count = count_digits(digits)
    int whole = count + exp             // digits before the point
    if whole > 21 || whole < -5 {
        write_digits(out + 1, digits, count)
        put(out, 0, *((out + 1) as ptr<u8>))
        n += count
        if count > 1 {
            put(out, 1, ascii.POINT)
            n += 1
        }
        put(p, n, ascii.E)
        put(p, n + 1, whole > 0 ? ascii.PLUS : ascii.MINUS)
        return n + 2 + write_uint(p + (n + 2) as anyptr, (whole > 0 ? whole - 1 : 1 - whole) as u64, 1)
    }
    if exp >= 0 {
        write_digits(out, digits, count)
        for i in count..whole {
            put(out, i, ascii.ZERO)
        }
        return n + whole
    }
    if whole <= 0 {                     // the zeros are digits as well
        count += 1 - whole
        whole = 1
    }
    write_point(out, digits, count, whole)
    return n + count + 1
}

// writes count digits, the first whole of them before the point
fn write_point(anyptr p, u64 digits, int count, int whole) {
    write_digits(p + 1, digits, count)
    for i in 0..whole {
        put(p, i, *((p + (i + 1) as anyptr) as ptr<u8>))
    }
    put(p, whole, ascii.POINT)
}

// Writes v with precision digits after the point, rounded half to even on its exact value as printf does, and returns
// how many bytes that are, at most precision + 21. It returns 0 for a number with more digits than a u64 has, and for
// one that is not finite
pub fn write_fixed(anyptr p, f64 v, int precision):int {
    if precision > 300 || ((f64_bits(v) >> 52) & 0x7ff) == 0x7ff {
        return 0
    }
    var b = binary_t{}
    unpack(&b, v, F64_BITS)
    u64 digits = 0
    if b.mantissa != 0 {
        int shift = scale_shift(b.exp, precision)
        if shift < 1 {
            return 0
        }
        // from 64 on v is so small that only the mark of the bits cut off is left
        digits = shift > 63 ? 0 : round(scale(b.mantissa, precision, shift))
    }

    int n = 0
    if b.negative {
        put(p, 0, ascii.MINUS)
        n = 1
    }
    anyptr out = p + n as anyptr
    int count = count_digits(digits)
    if precision == 0 {
        write_digits(out, digits, count)
        return n + count
    }
    if count <= precision {
        count = precision + 1
    }
    write_point(out, digits, count, count - precision)
    return n + count + 1
}

// the number at the start of a text: digits * 10^exp
pub type decimal_t = struct {
    u64 digits          // the first 19
    int exp
    bool negative
    bool cut            // there are more digits, and not only zeros
    bool strict         // the text is as JSON has it, without `+5`, `05`, `.5` and `5.`
    int len             // how many bytes it has, 0 when there is no number
}

// Reads the number at the start of the n bytes at p: a sign, digits with a point, an exponent
pub fn read_decimal(ptr<decimal_t> out, anyptr p, int n) {
    int i = 0
    out.strict = true
    out.negative = false
    out.len = 0
    if n > 0 {
        u8 sign = *(p as ptr<u8>)
        if sign == ascii.MINUS || sign == ascii.PLUS {
            out.negative = sign == ascii.MINUS
            out.strict = out.negative
            i = 1
        }
    }

    u64 digits = 0
    int room = 19
    int exp = 0
    bool cut = false
    int start = i
    for i < n {
        u64 digit = *((p + i as anyptr) as ptr<u8>) as u64 - 48
        if digit > 9 {
            break
        }
        if room > 0 {
            digits = digits * 10 + digit
            if digits != 0 {
                room -= 1
            }
        } else {
            exp += 1
            cut = cut || digit != 0
        }
        i += 1
    }
    int count = i - start
    if count == 0 || (count > 1 && *((p + start as anyptr) as ptr<u8>) == ascii.ZERO) {
        out.strict = false
    }

    if i < n && *((p + i as anyptr) as ptr<u8>) == ascii.POINT {
        i += 1
        start = i
        for i < n {
            u64 digit = *((p + i as anyptr) as ptr<u8>) as u64 - 48
            if digit > 9 {
                break
            }
            if room > 0 {
                digits = digits * 10 + digit
                exp -= 1
                if digits != 0 {
                    room -= 1
                }
            } else {
                cut = cut || digit != 0
            }
            i += 1
        }
        if i == start {
            out.strict = false
        }
        count += i - start
    }
    if count == 0 {
        return
    }

    if i < n && (*((p + i as anyptr) as ptr<u8>) | 32) == ascii.E {
        int at = i + 1
        bool negative = false
        if at < n {
            u8 sign = *((p + at as anyptr) as ptr<u8>)
            if sign == ascii.MINUS || sign == ascii.PLUS {
                negative = sign == ascii.MINUS
                at += 1
            }
        }
        start = at
        int value = 0
        for at < n {
            u64 digit = *((p + at as anyptr) as ptr<u8>) as u64 - 48
            if digit > 9 {
                break
            }
            if value < 1000000000000 {          // longer than any text
                value = value * 10 + digit as int
            }
            at += 1
        }
        if at > start {                         // `1e` is the number 1 before an `e`
            exp += negative ? -value : value
            i = at
        }
    }

    out.digits = digits
    out.exp = exp
    out.cut = cut
    out.len = i
}

// The bits of the float next to digits * 10^exp, those of infinity when it is too large
fn nearest(u64 digits, int exp, int mantissa_bits):u64 {
    bool single = mantissa_bits == F32_BITS
    u64 infinity = (single ? 0xff : 0x7ff) << (mantissa_bits as u64)
    if digits == 0 || exp < -345 {
        return 0
    }
    if exp > 310 {
        return infinity
    }

    int shift = clz(digits) as int
    int bias = single ? 149 : 1074
    int e = mantissa_bits + 1 - (64 - shift) - log2_pow10(exp)
    if e > bias {
        e = bias
    }
    int s = scale_shift(e - shift, exp)
    if s > 63 {
        return 0
    }
    u64 hidden = (1 as u64) << (mantissa_bits as u64)
    u64 scaled = scale(digits << (shift as u64), exp, s)
    if scaled >= hidden * 8 - 2 {               // it rounds to one bit more than there are
        scaled = scaled >> 1 | (scaled & 1)
        e -= 1
    }
    u64 mantissa = round(scaled)
    if mantissa < hidden {
        return mantissa
    }
    u64 result = mantissa - hidden + (((bias + 1 - e) as u64) << (mantissa_bits as u64))
    return result < infinity ? result : infinity
}

// The float next to the number that read_decimal found at p, infinity when it is too large. single: the f32 next to it
pub fn to_float(ptr<decimal_t> d, anyptr p, bool single):f64 {
    int mantissa_bits = single ? F32_BITS : F64_BITS
    u64 bits = nearest(d.digits, d.exp, mantissa_bits)
    if d.cut && nearest(d.digits + 1, d.exp, mantissa_bits) != bits {
        return read_slow(p, d.len, single)
    }

    f64 result = 0.0
    if single {
        u32 half = bits as u32
        result = *(&half as anyptr as ptr<f32>) as f64
    } else {
        result = *(&bits as anyptr as ptr<f64>)
    }
    return d.negative ? -result : result
}

// The digits after the 19th decide, which is rare. The copy is there because C reads up to a zero byte
fn read_slow(anyptr p, int n, bool single):f64 {
    var text = libc.malloc(n as u64 + 1)
    libc.memcpy(text, p, n as u64)
    put(text, n, 0)
    f64 result = single ? libc.strtof(text as libc.cstr, null) as f64 : libc.strtod(text as libc.cstr, null)
    libc.free(text)
    return result
}
