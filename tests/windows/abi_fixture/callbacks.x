import libc

// The fn C calls back. C may only be given .x fns.
fn mixed(i64 a, f64 b, i64 c, f64 d, i64 e, f64 f, i64 g, f64 h):i64 {
    return a + b as i64 + c + d as i64 + e + f as i64 + g + h as i64
}

pub fn mixed_to_c():anyptr {
    return libc.to_cfn(mixed as anyptr)
}
