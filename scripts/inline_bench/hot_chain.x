// builder chain in a hot loop (.x)
type style_t = struct {
    int w
    int p
    int gap
    int f3
    int f4
    int f5
    int f6
    int f7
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
    int acc = 0
    for int i = 0; i < 200000000; i += 1 {
        acc += build(i)
    }
    println(acc)
}
