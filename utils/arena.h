#ifndef NAX_UTILS_ARENA_H
#define NAX_UTILS_ARENA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/**
 * The memory of the compiler. One build is one short process, what it allocates lives until it exits, so an allocation
 * is a pointer bump in the chunk of the thread and free does nothing, as tcc's TinyAlloc and the arenas of the Zig and
 * Go compilers do it. arena_malloc.h maps malloc and its family here for every source that includes it, as helper.h does:
 * all but those of the runtime, which shares utils/. These keep the allocator of libc.
 */
typedef struct {
    uint8_t *cur;
    uint8_t *end;
} arena_t;

extern _Thread_local arena_t arena_thread;

/**
 * The scratch of a thread, for work whose memory is not needed after it: between begin and end the allocations of the
 * thread come from chunks that the next begin of the thread uses again, as each worker of the Go compiler keeps its
 * ssa.Cache from one fn to the next. What must stay is allocated between arena_keep_begin and arena_keep_end. A block
 * from before begin that grows in between moves into the scratch, so such a growth belongs in a keep too.
 */
void arena_scratch_begin(void);

// keep: what was allocated stays after all, the next begin takes new chunks
void arena_scratch_end(bool keep);

// both may be used outside of the scratch, where they do nothing
void arena_keep_begin(void);
void arena_keep_end(void);

// the size of the block is in the word before it, for realloc
#define ARENA_HEADER 8

void *arena_alloc_chunk(size_t size);

// size zeroed bytes: a chunk comes zeroed from calloc and is handed out once
static inline void *arena_alloc(size_t size) {
    size_t need = ((size + 7) & ~(size_t) 7) + ARENA_HEADER;
    arena_t *a = &arena_thread;
    if (__builtin_expect(need < size || need > (size_t) (a->end - a->cur), 0)) {
        return arena_alloc_chunk(size);
    }
    uint8_t *ptr = a->cur;
    a->cur += need;
    *(uint64_t *) ptr = size;
    return ptr + ARENA_HEADER;
}

static inline void *arena_calloc(size_t count, size_t size) {
    size_t total;
    if (__builtin_mul_overflow(count, size, &total)) {
        return NULL;
    }
    return arena_alloc(total);
}

void *arena_realloc(void *ptr, size_t size);

static inline char *arena_strndup(const char *str, size_t max) {
    size_t len = strnlen(str, max);
    char *copy = arena_alloc(len + 1);
    memcpy(copy, str, len);
    return copy;
}

static inline char *arena_strdup(const char *str) {
    size_t len = strlen(str);
    char *copy = arena_alloc(len + 1);
    memcpy(copy, str, len);
    return copy;
}

#endif // NAX_UTILS_ARENA_H
