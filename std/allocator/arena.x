import allocator.types.{allocatable}
import libc

int ALIGN = 8 // default alignment (8 bytes, suitable for most types)

// The blocks are whole pages from the system and go back to it at once, as those of Zig's arena over its page_allocator
#target linux, darwin
fn pages_map(int size):anyptr {
    var p = libc.mmap(null, size, libc.PROT_READ | libc.PROT_WRITE, libc.MAP_PRIVATE | libc.MAP_ANON, -1, 0)
    return p as int == -1 ? null : p // MAP_FAILED
}

#target linux, darwin
fn pages_unmap(anyptr p, int size) {
    libc.munmap(p, size)
}

#target windows
#linkid VirtualAlloc
fn VirtualAlloc(anyptr addr, int size, u32 kind, u32 protect):anyptr

#target windows
#linkid VirtualFree
fn VirtualFree(anyptr addr, int size, u32 kind):i32

#target windows
fn pages_map(int size):anyptr {
    return VirtualAlloc(null, size, 0x3000, 0x04) // MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE
}

#target windows
fn pages_unmap(anyptr p, int size) {
    VirtualFree(p, 0, 0x8000) // MEM_RELEASE
}

// arena block, each block is a contiguous chunk of memory
type block_t = struct{
    ptr<block_t> next  // next block in linked list
    int capacity       // total capacity of this block (bytes)
    int used           // bytes already used
}

pub type arena_t:allocatable = struct{
    ptr<block_t> head    // first block in linked list, the arena itself is at its start
    ptr<block_t> current // current active block for allocation
    int block_size       // default capacity for new blocks
    anyptr last_alloc    // pointer to the last allocation (for tail-free optimization)
    int last_alloc_size  // size of the last allocation
}

// align offset up to the nearest multiple of ALIGN
fn align_up(int offset):int {
    return (offset + ALIGN - 1) & ~(ALIGN - 1)
}

// allocate a new block with the given capacity
fn block_new(int capacity):ptr<block_t> {
    // allocate memory for block header + data area
    int total = @sizeof(block_t) + capacity
    ptr<block_t> b = pages_map(total) as ptr<block_t>
    if b == null {
        panic('arena: out of memory')
    }

    b.next = null
    b.capacity = capacity
    b.used = 0
    return b
}

fn block_free(ptr<block_t> b) {
    pages_unmap(b as anyptr, @sizeof(block_t) + b.capacity)
}

// get the data area start address of a block
fn block_data(ptr<block_t> b):anyptr {
    // data starts right after the block_t header
    return b as anyptr + @sizeof(block_t)
}

// try to allocate size bytes from a block with alignment, returns null on failure
fn block_alloc(ptr<block_t> b, int size):anyptr {
    // align the current used offset
    int aligned_used = align_up(b.used)

    if aligned_used + size > b.capacity {
        return null
    }

    anyptr p = (block_data(b) as int + aligned_used) as anyptr
    b.used = aligned_used + size
    return p
}

pub fn init(int capacity):ptr<arena_t> {
    // ensure minimum block size
    int block_size = capacity
    if block_size <= 0 {
        block_size = 4096
    }

    var first_block = block_new(@sizeof(arena_t) + block_size)
    ptr<arena_t> a = block_alloc(first_block, @sizeof(arena_t)) as ptr<arena_t>
    a.head = first_block
    a.current = first_block
    a.block_size = block_size
    a.last_alloc = null
    a.last_alloc_size = 0

    return a
}

pub fn arena_t.deinit(*self) {
    // walk the linked list and free all blocks, and with the first one the arena struct itself
    var b = self.head
    for b != null {
        var next = b.next
        block_free(b)
        b = next
    }
}

// allocatable interface impl: allocate `size` bytes from the arena
pub fn arena_t.alloc(*self, int size):anyptr {
    if size <= 0 {
        panic('arena: alloc invalid size')
    }

    // try to allocate from current block (with alignment)
    anyptr p = block_alloc(self.current, size)

    // if current block is full, allocate a new block
    if p == null {
        // new block must be at least large enough for this allocation
        int new_cap = self.block_size
        if size > new_cap {
            new_cap = size
        }

        var new_block = block_new(new_cap)
        self.current.next = new_block
        self.current = new_block
        p = block_alloc(new_block, size)
        if p == null {
            panic('arena: alloc failed after expanding')
        }
    }

    // record last allocation for tail-free optimization
    self.last_alloc = p
    self.last_alloc_size = size

    return p
}

// allocatable interface impl: arena memory is reused after a tail free, so it is cleared here
pub fn arena_t.alloc_zeroed(*self, int size):anyptr {
    anyptr p = self.alloc(size)
    libc.memset(p, 0, size as u64)
    return p
}

// allocatable interface impl: deallocate memory at `p`
// arena only supports tail-free optimization
pub fn arena_t.dealloc(*self, anyptr p) {
    // tail-free optimization: if freeing the most recent allocation,
    // rewind the current block's used pointer
    if p == self.last_alloc {
        self.current.used -= self.last_alloc_size
        self.last_alloc = null
        self.last_alloc_size = 0
    }
    // otherwise no-op — arena does not support freeing arbitrary allocations
}

// convenience generic helper: allocate and initialize a value of type T
pub fn arena_t.new<T>(*self, T value):ptr<T> {
    int size = @sizeof(T)
    if size <= 0 {
        panic('arena: new invalid type size')
    }

    anyptr p = self.alloc(size)

    // copy value into the allocated memory
    libc.memmove(p, &value as anyptr, size as u64)
    return p as ptr<T>
}

// convenience generic helper: free a typed pointer
pub fn arena_t.free<T>(*self, ptr<T> p) {
    self.dealloc(p as anyptr)
}

pub fn arena_t.reset(*self) {
    // free all blocks except the first one to release excess memory
    var b = self.head.next
    for b != null {
        var next = b.next
        block_free(b)
        b = next
    }

    // keep only the first block and reset it
    self.head.next = null
    self.head.used = @sizeof(arena_t)
    self.current = self.head

    // clear tail-free state
    self.last_alloc = null
    self.last_alloc_size = 0
}