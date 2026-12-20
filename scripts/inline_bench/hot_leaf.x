// small leaf fns with constant args in a hot loop (.x)
fn clamp(int v, int lo, int hi):int {
    if v < lo {
        return lo
    }
    if v > hi {
        return hi
    }
    return v
}

fn main() {
    int acc = 0
    for int i = 0; i < 500000000; i += 1 {
        acc += clamp(i % 11, 2, 5)
    }
    println(acc)
}
