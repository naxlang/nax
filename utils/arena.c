#include "arena.h"

#ifdef __linux__
#include <sys/mman.h>
#endif

#define ARENA_CHUNK_SIZE ((size_t) 4 << 20)
// a block this large gets a chunk of its own, the rest of the current one stays in use
#define ARENA_LARGE (ARENA_CHUNK_SIZE / 8)

_Thread_local arena_t arena_thread;

// ARENA_CHUNK_SIZE zeroed bytes, in huge pages where the system has them: the kernel hands out the small ones one by one
static void *chunk_new(void) {
#ifdef __linux__
    void *chunk = mmap(NULL, ARENA_CHUNK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (chunk == MAP_FAILED) {
        return NULL;
    }
    madvise(chunk, ARENA_CHUNK_SIZE, MADV_HUGEPAGE);
    return chunk;
#else
    return calloc(1, ARENA_CHUNK_SIZE);
#endif
}

typedef struct scratch_chunk {
    struct scratch_chunk *next;
    uint8_t *end;
} scratch_chunk_t;

static _Thread_local struct {
    arena_t other; // the arena not in use: the one of the thread in the scratch, the one of the scratch in a keep
    scratch_chunk_t *chunks;
    scratch_chunk_t *at; // the chunk in use, the ones after it are zeroed
    scratch_chunk_t *large; // the blocks with a chunk of their own
    bool active;
    int keeps; // how many keeps are open
} scratch;

static void scratch_use(scratch_chunk_t *chunk) {
    scratch.at = chunk;
    arena_thread.cur = (uint8_t *) (chunk + 1);
    arena_thread.end = chunk->end;
}

// arena_alloc_chunk in the scratch
static void *scratch_alloc_chunk(size_t size, size_t need) {
    if (need >= ARENA_LARGE) {
        scratch_chunk_t *own = calloc(1, sizeof(scratch_chunk_t) + need);
        if (!own) {
            return NULL;
        }
        own->end = (uint8_t *) (own + 1) + need;
        own->next = scratch.large;
        scratch.large = own;
        uint64_t *header = (uint64_t *) (own + 1);
        *header = size;
        return (uint8_t *) header + ARENA_HEADER;
    }

    // the rest of the chunk stays unused, it is zero as it is
    scratch_chunk_t *next = scratch.at ? scratch.at->next : scratch.chunks;
    if (!next) {
        next = chunk_new();
        if (!next) {
            return NULL;
        }
        next->end = (uint8_t *) next + ARENA_CHUNK_SIZE;
        if (scratch.at) {
            scratch.at->next = next;
        } else {
            scratch.chunks = next;
        }
    }
    scratch_use(next);
    return arena_alloc(size);
}

void arena_scratch_begin(void) {
    scratch.active = true;
    scratch.keeps = 0;
    scratch.other = arena_thread;
    arena_thread = (arena_t) {0};
    if (scratch.chunks) {
        scratch_use(scratch.chunks);
    }
}

void arena_scratch_end(bool keep) {
    // an error may leave a keep open
    if (scratch.keeps > 0) {
        scratch.keeps = 1;
        arena_keep_end();
    }
    uint8_t *cur = arena_thread.cur;
    arena_thread = scratch.other;
    scratch.active = false;

    if (keep) {
        scratch.chunks = NULL;
    } else {
        for (scratch_chunk_t *c = scratch.chunks; c && scratch.at; c = c->next) {
            uint8_t *from = (uint8_t *) (c + 1);
            uint8_t *to = c == scratch.at ? cur : c->end;
#ifdef ARENA_POISON
            memset(from, 0xDD, c->end - from);
#else
            memset(from, 0, to - from);
#endif
            if (c == scratch.at) {
                break;
            }
        }
#ifdef ARENA_POISON
        // nobody uses the memory again, a pass that still does finds the poison
        for (scratch_chunk_t *c = scratch.large; c; c = c->next) {
            memset(c + 1, 0xDD, c->end - (uint8_t *) (c + 1));
        }
        scratch.chunks = NULL;
#else
        while (scratch.large) {
            scratch_chunk_t *next = scratch.large->next;
            free(scratch.large);
            scratch.large = next;
        }
#endif
    }
    scratch.large = NULL;
    scratch.at = NULL;
}

static void scratch_swap(void) {
    arena_t in_use = arena_thread;
    arena_thread = scratch.other;
    scratch.other = in_use;
}

void arena_keep_begin(void) {
    if (scratch.active && scratch.keeps++ == 0) {
        scratch_swap();
    }
}

void arena_keep_end(void) {
    if (scratch.active && --scratch.keeps == 0) {
        scratch_swap();
    }
}

void *arena_alloc_chunk(size_t size) {
    size_t need = ((size + 7) & ~(size_t) 7) + ARENA_HEADER;
    if (need < size) {
        return NULL;
    }
    if (scratch.active && scratch.keeps == 0) {
        return scratch_alloc_chunk(size, need);
    }
    if (need >= ARENA_LARGE) {
        uint8_t *own = calloc(1, need);
        if (!own) {
            return NULL;
        }
        *(uint64_t *) own = size;
        return own + ARENA_HEADER;
    }

    uint8_t *chunk = chunk_new();
    if (!chunk) {
        return NULL;
    }
    arena_thread.cur = chunk;
    arena_thread.end = chunk + ARENA_CHUNK_SIZE;
    return arena_alloc(size);
}

void *arena_realloc(void *ptr, size_t size) {
    if (!ptr) {
        return arena_alloc(size);
    }
    uint64_t *header = (uint64_t *) ((uint8_t *) ptr - ARENA_HEADER);
    size_t old = *header;
    size_t old_end = (old + 7) & ~(size_t) 7;
    if (size <= old_end) {
        *header = size > old ? size : old;
        return ptr;
    }

    // the last block of the chunk grows where it is
    arena_t *a = &arena_thread;
    size_t new_end = (size + 7) & ~(size_t) 7;
    if ((uint8_t *) ptr + old_end == a->cur && new_end >= size && new_end - old_end <= (size_t) (a->end - a->cur)) {
        a->cur += new_end - old_end;
        *header = size;
        return ptr;
    }

    void *copy = arena_alloc(size);
    if (copy) {
        memcpy(copy, ptr, old);
    }
    return copy;
}
