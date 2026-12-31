// Values computed or loaded before are taken again, the bounds checks a branch before them decided go, and what a loop
// computes the same each round goes before it: each fn here is a case where one of them must not
import allocator as ac
import libc

type head_t = struct {
    anyptr data
    int length
}

type item_t = struct {
    int a
    f32 x
    u8 b
    [int; 3] t
}

type box_t = struct {
    vec<int> list
    vec<item_t> items
    int n
    ptr<int> at
}

fn numbers(int n):vec<int> {
    var v = vec<int>.alloc(&ac.heap, 0, n)
    for int i = 0; i < n; i += 1 {
        v[i] = i * 10
    }
    return v
}

// the length changes behind the vec: through its header, a push, a pointer to the length itself
#inline never
fn shorten(ptr<vec<int>> v, int n) {
    (v as anyptr as ptr<head_t>).length = n
}

#inline never
fn cut_while_reading(ptr<vec<int>> v):int {
    int s = 0
    for int i = 0; i < v.len(); i += 1 {
        s += (*v)[i]
        if i == 2 {
            shorten(v, 4)
        }
    }
    return s
}

#inline never
fn cut_by_store(ptr<vec<int>> v, ptr<int> length):int {
    int n = 0
    for int i = 0; i < v.len(); i += 1 {
        n += 1
        *length = 5
    }
    return n
}

#inline never
fn grow_while_reading(ptr<vec<int>> v, int most):int {
    int s = 0
    for int i = 0; i < v.len() && i < most; i += 1 {
        s += (*v)[i]
        v.push(i)
    }
    return s * 1000 + v.len()
}

// a push in the value or the index moves the data of the vec before the store
#inline never
fn add(ptr<vec<int>> v, int x):int {
    for int i = 0; i < 20; i += 1 {
        v.push(x)
    }
    return v.len()
}

#inline never
fn store_a_push(ptr<vec<int>> v) {
    (*v)[0] = add(v, 7)
    (*v)[add(v, 8) - 1] = 9
    println((*v)[0], (*v)[1], (*v)[v.len() - 1], (*v)[v.len() - 2], v.len())
}

// stores that are to the place, or may be
#inline never
fn overlap(ptr<box_t> b):int {
    int before = b.n
    *(b.at) = 77
    return before * 1000 + b.n
}

#inline never
fn element_overlap(vec<int> v, ptr<int> p, int i):int {
    int before = v[i]
    *p = before + 5
    return v[i] * 1000 + before
}

#inline never
fn low_byte(ptr<int> p, ptr<u8> q):int {
    *p = 0x1234
    *q = 0xff
    return *p
}

#inline never
fn field_of_copy(ptr<box_t> b, int i):int {
    var item = b.items[i]
    b.items[i].a = 500
    item.a += 1
    b.items[i].t[1] = item.a
    return item.a * 1000 + b.items[i].a + b.items[i].t[1]
}

// one of two locals, by a pointer
#inline never
fn either(int which):int {
    int a = 1
    int b = 2
    ptr<int> p = &a
    if which > 3 {
        p = &b
    }
    *p = 40
    return a * 100 + b
}

// a loop that is not started reads nothing
#inline never
fn sum_at(ptr<int> p, int n):int {
    int s = 0
    for int i = 0; i < n; i += 1 {
        s += *p
    }
    return s
}

#inline never
fn sum_far(ptr<box_t> b, int n):int {
    int s = 0
    for int i = 0; i < n; i += 1 {
        if i > 100 {
            s += *(b.at)
        }
        s += 1
    }
    return s
}

// the round after sees what this one stored
#inline never
fn last_stored(ptr<box_t> b, int n):int {
    int s = 0
    for int i = 0; i < n; i += 1 {
        s = s * 10 + b.n
        b.n = i
    }
    return s
}

// i + 1 may be past the biggest int, i - 1 below 0
#inline never
fn next(vec<int> v, int i):int {
    if i + 1 < v.len() {
        return v[i + 1]
    }
    return -1
}

#inline never
fn previous(vec<int> v, int i):int {
    if i < v.len() {
        return v[i - 1]
    }
    return -1
}

// checked for one vec, read of the other
#inline never
fn other(vec<int> a, vec<int> b, int i):int {
    if i >= 0 && i < a.len() {
        return b[i]
    }
    return -1
}

#inline never
fn one_past(vec<int> v):int {
    int s = 0
    for int i = 0; i <= v.len(); i += 1 {
        println(i)
        s += v[i]
    }
    return s
}

#inline never
fn down(vec<int> v, int stop):int {
    int s = 0
    for int i = v.len() - 1; i >= stop; i -= 1 {
        s = s * 2 + v[i]
    }
    return s
}

#inline never
fn thirds(ptr<box_t> b, int i, int k):int {
    b.items[i].t[k] = k
    return b.items[i].t[k] + b.items[i].t[0]
}

// compares of the same two values, signed and not
#inline never
fn compares(int a, int b):int {
    int r = 0
    if a < b {
        r += 1
        if a <= b {
            r += 10
        }
        if a > b {
            r += 100
        }
        if (a as u64) < (b as u64) {
            r += 1000
        }
        if a == b {
            r += 10000
        }
    } else if a != b {
        if (b as u64) < (a as u64) {
            r += 5
        }
    } else {
        r = 7
    }
    return r
}

#inline never
fn bytes(u8 a, u8 b, i8 c):int {
    u8 s = a + b
    int r = s as int
    if a + b > 200 {
        r += 1000
    }
    if c < 0 {
        r += c as int
    }
    bool same = a == b
    return r * 2 + (same ? 1 : 0)
}

type range_t = struct {
    int from
    int to
}

// a node is a vec or a range: the word that is the length of the one is a field of the other, which may be negative and
// which a store to an element changes
#inline never
fn node_stored(bool list, anyptr node, vec<range_t> ranges):int {
    if list {
        return (node as ptr<box_t>).list[0]
    }
    var r = node as ptr<range_t>
    var before = r.to
    ranges[0].to = before + 1
    return before * 100 + r.to
}

#inline never
fn node_last(bool list, anyptr node, vec<int> v):int {
    if list {
        return (node as ptr<box_t>).list[0]
    }
    var r = node as ptr<range_t>
    if r.to < v.len() {
        return v[r.to]
    }
    return -1
}

#inline always
fn right(u64 x, u64 n):u64 {
    return x >> n
}

// a shift by the width of the value or more is none by zero bits less
#inline never
fn shifted_far(vec<int> v, u64 x):int {
    var i = right(x, 64) as int
    if i < v.len() {
        return v[i]
    }
    return -1
}

fn main() {
    var b = box_t{
        list: numbers(8), items: vec<item_t>.alloc(&ac.heap, item_t{a: 3, x: 1.5, b: 2, t: [1, 2, 3]}, 4), n: 6,
        at: 0 as anyptr as ptr<int>,
    }
    println(cut_while_reading(&b.list), b.list.len())
    shorten(&b.list, 8)
    println(cut_by_store(&b.list, ((&b.list as anyptr as int) + 8) as anyptr as ptr<int>), b.list.len())
    println(grow_while_reading(&b.list, 6))
    store_a_push(&b.list)

    b.at = &b.n
    println(overlap(&b))
    println(element_overlap(b.list, &b.list[3], 3), element_overlap(b.list, &b.list[4], 3))
    int word = 0
    println(low_byte(&word, &word as anyptr as ptr<u8>))
    println(field_of_copy(&b, 2), b.items[2].a)
    println(either(1), either(4))

    println(sum_at(0 as anyptr as ptr<int>, 0), sum_at(&b.n, 3))
    b.at = 8 as anyptr as ptr<int>
    println(sum_far(&b, 50))
    println(last_stored(&b, 6))

    var v = numbers(5)
    println(next(v, 3), next(v, 4), next(v, -1))
    println(previous(v, 4), previous(v, 5), other(v, b.list, 4))
    println(down(v, 0), down(v, 5), down(v, 2))
    println(thirds(&b, 1, 2))
    println(compares(1, 2), compares(-1, 2), compares(2, -1), compares(2, 1), compares(3, 3), compares(-5, -4))
    println(bytes(200, 100, -3), bytes(120, 90, 3), bytes(7, 7, -128))

    var ranges = vec<range_t>.alloc(&ac.heap, range_t{from: 1, to: 4}, 2)
    println(node_stored(false, &ranges[0] as anyptr, ranges), node_last(false, &ranges[1] as anyptr, v))

    int which = libc.atoi(libc.getenv('CASE'.to_cstr())) as int
    if which == 1 {
        println(one_past(v))
    } else if which == 2 {
        println(next(v, 0x7fffffffffffffff))
    } else if which == 3 {
        println(previous(v, 0))
    } else if which == 4 {
        println(other(b.list, v, 5))
    } else if which == 5 {
        println(down(v, -1))
    } else if which == 6 {
        println(thirds(&b, 1, 3))
    } else if which == 7 {
        println(thirds(&b, 4, 0))
    } else if which == 8 {
        ranges[1].to = -1
        println(node_last(false, &ranges[1] as anyptr, v))
    } else if which == 9 {
        println(shifted_far(v, 0xffffffffffffff00))
    }
}
