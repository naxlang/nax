// x mode part of vec: the allocator backed constructor and the methods that only touch the
// vec_t header or the allocator behind it. an allocator backed vec never takes the gc branch,
// the allocator == 0 guard keeps that path for gc owned vecs built from .n.
import allocator.types.{allocatable}
import reflect.{vec_t}
import libc

pub const VEC_DEFAULT_CAPACITY = 8

// the gc push path is only reachable for a gc owned vec, which x code never builds.
// binding the one symbol here keeps std/runtime out of x mode entirely.
#linkid rt_vec_push
fn vec_gc_push(anyptr list, int element_hash, anyptr val)

pub fn vec<T>.alloc(allocatable a, T default_value, int len):vec<T> {
    if len < 0 {
        panic('len must be greater than 0')
    }

    int cap = len

    // the header has room for a pointer only, so the allocator is boxed, in memory from the allocator
    // itself: deinit frees the box through it, and an arena releases it together with the elements
    ptr<allocatable> ap = a.alloc(@sizeof(allocatable)) as ptr<allocatable>
    *ap = a

    var temp = vec_t{
        data: 0,
        length: len,
        capacity: cap,
        element_size: @sizeof(T),
        hash: @reflect_hash(T),
        allocator: ap as anyptr,
    }

    if len == 0 {
        return temp as anyptr as vec<T>
    }

    // a default of zero bytes takes zeroed memory and writes nothing, as Rust's vec![0; n] does (alloc_zeroed)
    if vec_bytes_zero(&default_value as anyptr, @sizeof(T)) {
        temp.data = a.alloc_zeroed(len * @sizeof(T))
        return temp as anyptr as vec<T>
    }

    temp.data = a.alloc(len * @sizeof(T))
    var result = temp as anyptr as vec<T>
    for i in 0..len {
        result[i] = default_value
    }

    return result
}

fn vec_bytes_zero(anyptr p, int n):bool {
    var at = p as int
    var end = at + n
    for at < end {
        if *(at as anyptr as ptr<u8>) != 0 {
            return false
        }
        at += 1
    }
    return true
}

pub fn vec<T>.grow(*self) {
    ptr<vec_t> rv = self as anyptr as ptr<vec_t>
    assert(rv.allocator > 0)

    if rv.capacity > 0 {
        rv.capacity *= 2
    } else {
        rv.capacity = VEC_DEFAULT_CAPACITY
    }

    anyptr old_data = rv.data
    allocatable a = *(rv.allocator as ptr<allocatable>)
    rv.data = a.alloc(rv.capacity * @sizeof(T))

    if rv.length > 0 {
        libc.memmove(rv.data, old_data, rv.length as u64 * @sizeof(T))
    }
    a.dealloc(old_data)
}

// the gc push takes the address of v, kept out of push so that v stays a value there
#inline never
fn vec<T>.push_gc(*self, T v) {
    ptr<T> ref = &v
    int element_hash = @reflect_hash(T)
    vec_gc_push(self as anyptr, element_hash, ref as anyptr)
}

pub fn vec<T>.push(*self, T v) {
    ptr<vec_t> rv = self as anyptr as ptr<vec_t>
    if rv.allocator == 0 {
        return self.push_gc(v)
    }

    if rv.length == rv.capacity {
        self.grow()
    }

    // a store of the element in place, as an assignment
    var index = rv.length
    rv.length += 1
    var offset = (@sizeof(T) * index) as anyptr
    var p = (rv.data + offset) as ptr<T>
    *p = v
}

pub fn vec<T>.deinit(*self) {
    ptr<vec_t> rv = self as anyptr as ptr<vec_t>
    if rv.allocator == 0 {
        return
    }

    allocatable a = *(rv.allocator as ptr<allocatable>)
    a.dealloc(rv.allocator)
    a.dealloc(rv.data)
}

pub fn vec<T>.len(*self):int {
    var rv = self as anyptr as ptr<vec_t>
    return rv.length
}

pub fn vec<T>.cap(*self):int {
    var rv = self as anyptr as ptr<vec_t>
    return rv.capacity
}
