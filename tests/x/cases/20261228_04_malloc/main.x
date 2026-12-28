import libc

const SIZES = 3000

fn put(anyptr p, int n, int seed) {
    for int i = 0; i < n; i += 1 {
        *((p as int + i) as anyptr as ptr<u8>) = ((i * 7 + seed) & 255) as u8
    }
}

fn differs(anyptr p, int n, int seed):int {
    int bad = 0
    for int i = 0; i < n; i += 1 {
        if *((p as int + i) as anyptr as ptr<u8>) != ((i * 7 + seed) & 255) as u8 {
            bad += 1
        }
    }
    return bad
}

fn zeros(anyptr p, int n):bool {
    for int i = 0; i < n; i += 1 {
        if *((p as int + i) as anyptr as ptr<u8>) != 0 {
            return false
        }
    }
    return true
}

// a block of every size, all at once: aligned, none over another, and the same after half of them went and came again
fn sizes():int {
    [anyptr; 3000] all = []
    int bad = 0
    for int i = 0; i < SIZES; i += 1 {
        all[i] = libc.malloc(i as u64)
        if i >= 16 && (all[i] as int & 15) != 0 {
            bad += 1
        }
        put(all[i], i, i)
    }
    for int i = 0; i < SIZES; i += 2 {
        bad += differs(all[i], i, i)
        libc.free(all[i])
    }
    for int i = 0; i < SIZES; i += 2 {
        all[i] = libc.calloc(1, i as u64)
        if !zeros(all[i], i) {
            bad += 1
        }
    }
    for int i = 0; i < SIZES; i += 1 {
        if i % 2 == 1 {
            bad += differs(all[i], i, i)
        }
        libc.free(all[i])
    }
    return bad
}

// what a block holds stays while it grows from a few bytes to 96 MB and shrinks again
fn resized():int {
    int n = 5
    int bad = 0
    var p = libc.malloc(n as u64)
    put(p, n, 3)
    for n < 100000000 {
        int more = n * 3 + 1
        p = libc.realloc(p, more as u64)
        bad += differs(p, n < 5000 ? n : 5000, 3)
        put(p, more < 5000 ? more : 5000, 3)
        n = more
    }
    for n > 5 {
        n = n / 5 + 1
        p = libc.realloc(p, n as u64)
        bad += differs(p, n < 5000 ? n : 5000, 3)
        if n <= 6 {
            break
        }
    }
    libc.free(p)
    return bad
}

// more than one arena holds, zero although the memory was used before
fn large():int {
    [anyptr; 8] all = []
    int bad = 0
    for int round = 0; round < 3; round += 1 {
        for int i = 0; i < 8; i += 1 {
            all[i] = libc.calloc(40, 1048576)
            for int at = 0; at < 41943040; at += 65536 {
                if !zeros((all[i] as int + at) as anyptr, 8) {
                    bad += 1
                }
                put((all[i] as int + at) as anyptr, 8, i + 1)
            }
        }
        for int i = 0; i < 8; i += 1 {
            bad += differs((all[i] as int + 41877504) as anyptr, 8, i + 1)
            libc.free(all[i])
        }
    }
    return bad
}

#target linux, darwin
fn aligned():int {
    int bad = 0
    for int by = 16; by <= 65536; by *= 2 {
        var p = libc.aligned_alloc(by as u64, (by * 3) as u64)
        if (p as int % by) != 0 {
            bad += 1
        }
        put(p, by * 3, by)
        bad += differs(p, by * 3, by)
        libc.free(p)
    }
    libc.free(0 as anyptr)
    return bad
}

// its C library has no aligned_alloc
#target windows
fn aligned():int {
    return 0
}

fn main() {
    println(sizes(), resized(), large(), aligned())
}
