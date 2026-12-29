mod allocator

import libc
import allocator.types.{allocatable}

pub type heap_t:allocatable = int

pub heap_t heap = 0

// allocatable interface impl: allocate `size` bytes from the heap
// calloc, as Rust's alloc_zeroed: a large block comes as untouched pages that read as zero. malloc then memset
// touches every page first, and later stores to a buffer touched that way ran about 30% slower (a 7.7 MB pixel fill
// took 97 µs instead of 75 µs on an M4).
pub fn heap_t.alloc(*self, int size):anyptr {
    var p = libc.calloc(1, size as u64)
    if p == null {
       panic('allocator.alloc failed')
    }

    return p
}

// allocatable interface impl: calloc already gives zeroed memory
pub fn heap_t.alloc_zeroed(*self, int size):anyptr {
    return self.alloc(size)
}

// allocatable interface impl: deallocate memory at `p`
pub fn heap_t.dealloc(*self, anyptr p) {
    if p == null {
        return
    }

    libc.free(p)
}

// convenience generic helper: allocate and initialize a value of type T
pub fn heap_t.new<T>(*self, T value):ptr<T> {
    int size = @sizeof(T)
    if size <= 0 {
        panic('allocator.new invalid type size')
    }

    ptr<T> p = self.alloc(size) as ptr<T>
    libc.memmove(p as anyptr, &value as anyptr, size as u64)
    return p
}

// convenience generic helper: free a typed pointer
pub fn heap_t.free<T>(*self, ptr<T> p) {
    self.dealloc(p as anyptr)
}

pub fn new<T>(T value):ptr<T> {
    return heap.new(value)
}

pub fn free<T>(ptr<T> p) {
    return heap.free(p)
}
