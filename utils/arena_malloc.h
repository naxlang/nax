#ifndef NAX_UTILS_ARENA_MALLOC_H
#define NAX_UTILS_ARENA_MALLOC_H

// A source of the compiler includes this after the headers of the system: every allocation in it comes from the arena,
// see arena.h
#include "arena.h"
// musl's sched.h (included by pthread.h) declares calloc and free: include it before they become macros
#include <sched.h>
#define malloc(size) arena_alloc(size)
#define calloc(count, size) arena_calloc(count, size)
#define realloc(ptr, size) arena_realloc(ptr, size)
#define free(ptr) ((void) (ptr))
#undef strdup
#define strdup(str) arena_strdup(str)
#undef strndup
#define strndup(str, max) arena_strndup(str, max)

#endif // NAX_UTILS_ARENA_MALLOC_H
