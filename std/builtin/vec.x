// x mode part of vec: the allocator backed constructor and the methods that only touch the
// vec_t header or the allocator behind it. an allocator backed vec never takes the gc branch,
// the allocator == 0 guard keeps that path for gc owned vecs built from .n.
import allocator.types.{allocatable, vec_header_t}
import reflect.{vec_t}
import libc

// the gc push path is only reachable for a gc owned vec, which x code never builds.
// binding the one symbol here keeps std/runtime out of x mode entirely.
#linkid rt_vec_push
fn vec_gc_push(anyptr list, int element_hash, anyptr val)

pub fn vec<T>.alloc(allocatable a, T default_value, int len):vec<T> {
    var header = vec_header_t{
        data: 0,
        length: len,
        capacity: len,
        allocator: a,
    }
    if len != 0 {
        vec_fill(&header, &default_value as anyptr, @sizeof(T))
    }
    return header as anyptr as vec<T>
}

// the memory of a new vec with every element as the one at `value`: apart from alloc, as it is the same for every T
#inline never
fn vec_fill(ptr<vec_header_t> v, anyptr value, int size) {
    if v.length < 0 {
        panic('len must be greater than 0')
    }
    var bytes = v.length * size

    // a default of zero bytes takes zeroed memory and writes nothing, as Rust's vec![0; n] does (alloc_zeroed)
    if vec_bytes_zero(value, size) {
        v.data = v.allocator.alloc_zeroed(bytes)
        return
    }
    v.data = v.allocator.alloc(bytes)

    // the first one, then what is there already behind itself
    libc.memmove(v.data, value, size as u64)
    var done = size
    for done < bytes {
        var more = done
        if more > bytes - done { more = bytes - done }
        libc.memmove((v.data as int + done) as anyptr, v.data, more as u64)
        done += more
    }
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
    vec_grow_by(self as anyptr as ptr<vec_header_t>, @sizeof(T))
}

// the elements a vec has room for at its first push: fewer of large ones, of which there often are only one or two, as
// Rust's RawVec::MIN_NON_ZERO_CAP
fn vec_first_capacity(int size):int {
    if size == 1 { return 8 }
    if size <= 1024 { return 4 }
    return 1
}

// apart from push, which then is small enough to go into its callers, and the same for every T
#inline never
fn vec_grow_by(ptr<vec_header_t> v, int size) {
    assert((v as anyptr as ptr<vec_t>).allocator > 0)

    if v.capacity > 0 {
        v.capacity *= 2
    } else {
        v.capacity = vec_first_capacity(size)
    }

    var old_data = v.data
    v.data = v.allocator.alloc(v.capacity * size)

    if v.length > 0 {
        libc.memmove(v.data, old_data, (v.length * size) as u64)
    }
    v.allocator.dealloc(old_data)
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

    allocatable a = (self as anyptr as ptr<vec_header_t>).allocator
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
