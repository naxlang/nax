pub type allocatable = interface{
    fn alloc(int size):anyptr
    fn dealloc(anyptr p):void
    // size bytes that read as zero, as Rust's alloc_zeroed: vec.alloc with a zero default takes them and writes
    // nothing, so a large heap block stays untouched pages until it is used
    fn alloc_zeroed(int size):anyptr
}
