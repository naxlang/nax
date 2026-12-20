// rect intersection: leaf fns on f32 and a struct return (.x)
type rect_t = struct {
    f32 x0
    f32 y0
    f32 x1
    f32 y1
}

fn fmax(f32 a, f32 b):f32 {
    if a > b {
        return a
    }
    return b
}

fn fmin(f32 a, f32 b):f32 {
    if a < b {
        return a
    }
    return b
}

fn rect_intersect(rect_t a, rect_t b):rect_t {
    rect_t r = rect_t{}
    r.x0 = fmax(a.x0, b.x0)
    r.y0 = fmax(a.y0, b.y0)
    r.x1 = fmin(a.x1, b.x1)
    r.y1 = fmin(a.y1, b.y1)
    return r
}

fn main() {
    rect_t a = rect_t{x0: 0.0, y0: 0.0, x1: 10.0, y1: 10.0}
    rect_t b = rect_t{x0: 5.0, y0: 5.0, x1: 20.0, y1: 20.0}
    f32 acc = 0.0
    for int i = 0; i < 200000000; i += 1 {
        var r = rect_intersect(a, b)
        acc += r.x1 - r.x0
    }
    println(acc)
}
