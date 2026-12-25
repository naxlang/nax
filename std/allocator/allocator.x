mod allocator

import libc
import allocator.types.{allocatable}

type heap_t:allocatable = int

pub heap_t heap = 0

// allocatable interface impl: allocate `size` bytes from the heap
// calloc, as Rust's alloc_zeroed: a large block comes as untouched pages that read as zero. malloc then memset
// touches every page first, and later stores to a buffer touched that way ran about 30% slower (a 7.7 MB pixel fill
// took 97 µs instead of 75 µs on an M4).
fn heap_t.alloc(*self, int size):anyptr {
    var p = libc.calloc(1, size as u64)
    if p == null {
       panic('allocator.alloc failed')
    }

    return p
}

// allocatable interface impl: calloc already gives zeroed memory
fn heap_t.alloc_zeroed(*self, int size):anyptr {
    return self.alloc(size)
}

// allocatable interface impl: deallocate memory at `p`
fn heap_t.dealloc(*self, anyptr p) {
    if p == null {
        return
    }

    libc.free(p)
}

// convenience generic helper: allocate and initialize a value of type T
fn heap_t.new<T>(*self, T value):ptr<T> {
    int size = @sizeof(T)
    if size <= 0 {
        panic('allocator.new invalid type size')
    }

    ptr<T> p = self.alloc(size) as ptr<T>
    libc.memmove(p as anyptr, &value as anyptr, size as u64)
    return p
}

// convenience generic helper: free a typed pointer
fn heap_t.free<T>(*self, ptr<T> p) {
    self.dealloc(p as anyptr)
}

// a vec or string header has room for one pointer to its allocator: a box of the allocatable, in memory from the
// allocator itself, or HEAP for the heap, which takes no box, so an empty vec of the heap allocates nothing, as a
// Rust Vec::new() of the global allocator does
pub const HEAP = 1

// the allocator field of a header for a
pub fn box(allocatable a):anyptr {
    if a is ptr<heap_t> {
        return HEAP as anyptr
    }

    ptr<allocatable> ap = a.alloc(@sizeof(allocatable)) as ptr<allocatable>
    *ap = a
    return ap as anyptr
}

// the allocatable behind the allocator field of a header
pub fn unbox(anyptr box):allocatable {
    if box == HEAP as anyptr {
        return &heap
    }

    return *(box as ptr<allocatable>)
}

// frees the allocator field of a header, a box from a
pub fn free_box(allocatable a, anyptr box) {
    if box != HEAP as anyptr {
        a.dealloc(box)
    }
}

pub fn new<T>(T value):ptr<T> {
    return heap.new(value)
}

pub fn free<T>(ptr<T> p) {
    return heap.free(p)
}
