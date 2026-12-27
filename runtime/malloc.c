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

#define ARENA_SIZE ((size_t) 64 << 20)
#define ARENA_ALIGN ((size_t) 256 << 20) // MI_PAGE_META_ALIGNMENT

/**
 * The first arena has no huge pages: mimalloc asks for them, and a program of a few hundred KB then takes 2 to 8 MB. One that needs
 * more than this goes on in arenas mimalloc makes itself, with huge pages. Only the memory that is used counts for the program
 */
static void malloc_first_arena(void) {
    char *mem = mmap(NULL, ARENA_SIZE + ARENA_ALIGN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (mem == MAP_FAILED) {
        return;
    }
    char *arena = (char *) (((uintptr_t) mem + ARENA_ALIGN - 1) & ~(uintptr_t) (ARENA_ALIGN - 1));
    if (arena > mem) {
        munmap(mem, arena - mem);
    }
    munmap(arena + ARENA_SIZE, mem + ARENA_ALIGN - arena);
    madvise(arena, ARENA_SIZE, MADV_NOHUGEPAGE);
    if (!mi_manage_os_memory(arena, ARENA_SIZE, true, false, true, -1)) {
        munmap(arena, ARENA_SIZE);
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
        prctl(PR_SET_THP_DISABLE, 0, 0, 0, 0);
    }
}

// Put where musl looks for constructors: a gcc made without init_array support puts them in .ctors, where nothing in a musl program
// calls them. The name keeps it when the linker drops what nothing reaches
__attribute__((section(".init_array.00101"))) void (*malloc_start)(void) = malloc_init;

#endif
