// atomic operations on memory that threads share, under one name and with one meaning on arm64 and amd64:
// `i64 old = atomic.ADD64 p, v`. p is the address of an integer of 32 or 64 bits, aligned to its size.
//
// ADD, CAS and SWAP are in order with everything around them and give what was there before. arm64: the LSE atomics,
// which every Apple chip has and every arm64 server since 2018.

// amd64: prefix (0 for none), rex, op, modrm of a register and the memory at base
const fn mem(u8 prefix, u32 rex, [u8] op, u32 reg, u32 base):[u8] {
    [u8] code = []
    if prefix != 0 { code.push(prefix) }
    code.push((rex | ((reg >> 3) << 2) | (base >> 3)) as u8)
    for b in op { code.push(b) }
    code.push((0x40 | ((reg & 7) << 3) | (base & 7)) as u8)
    if (base & 7) == 4 { code.push(0x24) }
    code.push(0)
    return code
}

// adds v to what is at p
#target arm64
pub inst ADD32(reg64 p, reg32 v):(reg32 old) -> {
    return 0xb8e00000 | (v.id << 16) | (p.id << 5) | old.id
}

#target amd64
pub inst ADD32(reg64 p, amd64.EAX v):(amd64.EAX old) -> {
    return mem(0xf0, 0x40, [0x0f, 0xc1], 0, p.id)
}

#target arm64
pub inst ADD64(reg64 p, reg64 v):(reg64 old) -> {
    return 0xf8e00000 | (v.id << 16) | (p.id << 5) | old.id
}

#target amd64
pub inst ADD64(reg64 p, amd64.RAX v):(amd64.RAX old) -> {
    return mem(0xf0, 0x48, [0x0f, 0xc1], 0, p.id)
}

// stores v at p if `want` is there; it did when old is want
#target arm64
pub inst CAS32(reg64 p, arm64.W17 want, reg32 v):(arm64.W17 old) -> {
    return 0x88e0fc00 | (17 << 16) | (p.id << 5) | v.id
}

#target amd64
pub inst CAS32(reg64 p, amd64.EAX want, reg32 v):(amd64.EAX old) -> {
    return mem(0xf0, 0x40, [0x0f, 0xb1], v.id, p.id)
}

#target arm64
pub inst CAS64(reg64 p, arm64.X17 want, reg64 v):(arm64.X17 old) -> {
    return 0xc8e0fc00 | (17 << 16) | (p.id << 5) | v.id
}

#target amd64
pub inst CAS64(reg64 p, amd64.RAX want, reg64 v):(amd64.RAX old) -> {
    return mem(0xf0, 0x48, [0x0f, 0xb1], v.id, p.id)
}

// stores v at p
#target arm64
pub inst SWAP32(reg64 p, reg32 v):(reg32 old) -> {
    return 0xb8e08000 | (v.id << 16) | (p.id << 5) | old.id
}

#target amd64
pub inst SWAP32(reg64 p, amd64.EAX v):(amd64.EAX old) -> {
    return mem(0, 0x40, [0x87], 0, p.id)
}

#target arm64
pub inst SWAP64(reg64 p, reg64 v):(reg64 old) -> {
    return 0xf8e08000 | (v.id << 16) | (p.id << 5) | old.id
}

#target amd64
pub inst SWAP64(reg64 p, amd64.RAX v):(amd64.RAX old) -> {
    return mem(0, 0x48, [0x87], 0, p.id)
}

// what is at p. It sees everything that the thread which put it there with STOREREL had written before
#target arm64
pub inst LOADACQ32(reg64 p):(reg32 d) -> {
    return 0x88dffc00 | (p.id << 5) | d.id
}

#target amd64
pub inst LOADACQ32(reg64 p):(reg32 d) -> {
    return mem(0, 0x40, [0x8b], d.id, p.id)
}

#target arm64
pub inst LOADACQ64(reg64 p):(reg64 d) -> {
    return 0xc8dffc00 | (p.id << 5) | d.id
}

#target amd64
pub inst LOADACQ64(reg64 p):(reg64 d) -> {
    return mem(0, 0x48, [0x8b], d.id, p.id)
}

// stores v at p, after everything that was written before
#target arm64
pub inst STOREREL32(reg32 v, reg64 p) -> {
    return 0x889ffc00 | (p.id << 5) | v.id
}

#target amd64
pub inst STOREREL32(reg32 v, reg64 p) -> {
    return mem(0, 0x40, [0x89], v.id, p.id)
}

#target arm64
pub inst STOREREL64(reg64 v, reg64 p) -> {
    return 0xc89ffc00 | (p.id << 5) | v.id
}

#target amd64
pub inst STOREREL64(reg64 v, reg64 p) -> {
    return mem(0, 0x48, [0x89], v.id, p.id)
}

// what a loop that waits for another thread does each time round: it saves power and lets the other thread of the core
// run
#target arm64
pub inst PAUSE() -> {
    // isb, as yield does nothing on most CPUs
    return 0xd5033fdf as u32
}

#target amd64
pub inst PAUSE() -> {
    return [0xf3 as u8, 0x90]
}
