import libc

// The fns C calls back. C may only be given .x fns.
pub type floats_t = struct {
    f32 x
    f32 y
    f32 z
}

#linkid on_stack
pub fn on_stack(i64 a, i64 b, i64 c, i64 d, i64 e, i64 f, i64 g, i64 h, bool i, i32 j, i16 k, i32 l, i64 m, i8 n):i64

#linkid floats_on_stack
pub fn floats_on_stack(f64 a, f64 b, f64 c, f64 d, f64 e, f64 f, f64 g, f64 h, f32 i, f32 j, floats_t k, f32 l, f64 m):f64

fn ints(i64 a, i64 b, i64 c, i64 d, i64 e, i64 f, i64 g, i64 h, bool i, i32 j, i16 k, i32 l, i64 m, i8 n):i64 {
    println(h, i, j, k, l, m, n)
    return on_stack(a, b, c, d, e, f, g, h, i, j, k, l, m, n)
}

fn reals(f64 a, f64 b, f64 c, f64 d, f64 e, f64 f, f64 g, f64 h, f32 i, f32 j, floats_t k, f32 l, f64 m):f64 {
    println(h, i, j, k.x, k.y, k.z, l, m)
    return floats_on_stack(a, b, c, d, e, f, g, h, i, j, k, l, m)
}

pub fn ints_to_c():anyptr {
    return libc.to_cfn(ints as anyptr)
}

pub fn reals_to_c():anyptr {
    return libc.to_cfn(reals as anyptr)
}
