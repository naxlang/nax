type style_t = struct {
    int w
    int p
    int gap
    int f3
    int f4
    int f5
    int f6
    int f7
    int f8
    int f9
    int f10
    int f11
    int f12
    int f13
    int f14
    int f15
    int f16
    int f17
    int f18
    int f19
    int f20
    int f21
    int f22
    int f23
    int f24
    int f25
    int f26
    int f27
    int f28
    int f29
    int f30
    int f31
    int f32
    int f33
    int f34
    int f35
    int f36
    int f37
    int f38
    int f39
}

fn style_w(style_t s, int n):style_t {
    s.w = n
    return s
}

fn style_p(style_t s, int n):style_t {
    s.p = n
    return s
}

fn style_gap(style_t s, int n):style_t {
    s.gap = n
    return s
}

fn build(int a):int {
    style_t s0 = style_t{}
    var s = style_gap(style_p(style_w(s0, a), 24), 14)
    return s.w + s.p + s.gap
}

fn main() {
    println(build(7))
}
