pub type allocatable = interface{
    fn alloc(int size):anyptr
    fn dealloc(anyptr p):void
    // size bytes that read as zero, as Rust's alloc_zeroed: vec.alloc with a zero default takes them and writes
    // nothing, so a large heap block stays untouched pages until it is used
    fn alloc_zeroed(int size):anyptr
}

// a vec or string header, as reflect.vec_t, with its allocator as the allocatable value itself, as a Zig managed
// ArrayList keeps its Allocator; a vec or string the gc owns has 0 there
pub type vec_header_t = struct{
    anyptr data
    i64 length
    i64 capacity
    i64 element_size
    i64 hash
    allocatable allocator
}
