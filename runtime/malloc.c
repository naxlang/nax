// malloc, calloc, realloc and free of a Linux program are those of mimalloc: runtime/mimalloc holds src and include of its release
// 3.7.3 as they are. Programs are linked with musl, whose malloc gives memory back to the system so readily that a small block made
// and freed again and again takes 30 times as long. What musl allocates for itself (__libc_malloc) is mimalloc's too.
#ifdef __linux__

#define MI_MALLOC_OVERRIDE 1
#define MI_LIBC_MUSL 1
// for a debugger and a profiler, a third of its size
#define MI_DEBUG 0
#define MI_PROFILE 0
#define MI_STATS 0
#define MI_USDT 0
// its start is malloc_init, below, and no constructor of its own, which would come before that or not at all, as the compiler likes
#define MI_PRIM_HAS_PROCESS_ATTACH 1
#include "mimalloc/src/static.c"

#include <sys/mman.h>
#include <sys/prctl.h>

/**
 * The first arena, 64 MB, has no huge pages: mimalloc asks for them, and a program of a few hundred KB then takes 2 to 8 MB. One that
 * needs more goes on in arenas mimalloc makes itself, with huge pages. Only the memory that is used counts for the program
 */
static void malloc_first_arena(void) {
    mi_arena_id_t id;
    if (mi_reserve_os_memory_ex((size_t) 64 << 20, _mi_os_has_overcommit(), false, false, &id) == 0) {
        size_t size;
        void *arena = mi_arena_area(id, &size);
        madvise(arena, size, MADV_NOHUGEPAGE);
    }
}

static void malloc_init(void) {
    // Without huge pages until all is set up: the table of its pages, 4.4 MB of which a small program touches a few KB, gets one in
    // some of the runs, where the system happens to put it over a whole one
    bool thp = prctl(PR_GET_THP_DISABLE, 0, 0, 0, 0) == 0 && prctl(PR_SET_THP_DISABLE, 1, 0, 0, 0) == 0;
    // It allocates while it starts, for its fork handlers, and would make an arena of its own for that, which then serves everything
    mi_option_enable(mi_option_disallow_arena_alloc);
    _mi_auto_process_init();
    malloc_first_arena();
    mi_option_disable(mi_option_disallow_arena_alloc);
    if (thp) {
        mi_page_map_t *map = mi_page_map();
        madvise(map, map->reserved_size, MADV_NOHUGEPAGE);
        // not where MIMALLOC_ALLOW_THP=0 asks for none, which mimalloc has done the same way
        if (mi_option_is_enabled(mi_option_allow_thp)) prctl(PR_SET_THP_DISABLE, 0, 0, 0, 0);
    }
}

// Put where musl looks for constructors: a gcc made without init_array support puts them in .ctors, which nax's linker makes a part of
// .init_array but others do not. The name keeps it when the linker drops what nothing reaches
__attribute__((section(".init_array.00101"))) void (*malloc_start)(void) = malloc_init;

#endif
