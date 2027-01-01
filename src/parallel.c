#include "parallel.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#include "src/build/config.h"
#include "src/error.h"
#include "src/module.h"
#include "utils/helper.h"

#define PARALLEL_MAX_THREADS 64
// the passes walk the dominator tree and the expressions by recursion, as deep as on the main thread
#define PARALLEL_STACK_SIZE ((size_t) 16 << 20)

typedef struct {
    int n;
    void (*fn)(void *ctx, int i);
    void *ctx;
    module_t **failed; // by i, the module that holds the error that ended the item
    atomic_int next;
} parallel_t;

// the threads wait here for the next loop, so each goes on with the chunks of its arena
static struct {
    pthread_mutex_t lock;
    pthread_cond_t start;
    pthread_cond_t done;
    int made;
    parallel_t *loop;
    int seats; // how many threads may still join the loop
    int running;
} pool = {.lock = PTHREAD_MUTEX_INITIALIZER, .start = PTHREAD_COND_INITIALIZER, .done = PTHREAD_COND_INITIALIZER};

static int core_count() {
#ifdef _WIN32
    int cores = pthread_num_processors_np();
#else
    int cores = (int) sysconf(_SC_NPROCESSORS_ONLN);
#endif
    return cores > 0 ? cores : 1;
}

static void parallel_run(parallel_t *p) {
    int i;
    while ((i = atomic_fetch_add_explicit(&p->next, 1, memory_order_relaxed)) < p->n) {
        jmp_buf caught;
        error_catch = &caught;
        if (error_setjmp(caught) == 0) {
            p->fn(p->ctx, i);
        } else {
            p->failed[i] = error_module;
        }
        error_catch = NULL;
    }
}

static void *parallel_thread(void *arg) {
    (void) arg;
    pthread_mutex_lock(&pool.lock);
    while (true) {
        while (pool.seats == 0) {
            pthread_cond_wait(&pool.start, &pool.lock);
        }
        pool.seats--;
        pool.running++;
        parallel_t *loop = pool.loop;
        pthread_mutex_unlock(&pool.lock);
        parallel_run(loop);
        pthread_mutex_lock(&pool.lock);
        if (--pool.running == 0) {
            pthread_cond_signal(&pool.done);
        }
    }
    return NULL;
}

static bool parallel_thread_new() {
    pthread_t thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, PARALLEL_STACK_SIZE);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    bool made = pthread_create(&thread, &attr, parallel_thread, NULL) == 0;
    pthread_attr_destroy(&attr);
    return made;
}

void parallel_for(int n, void (*fn)(void *ctx, int i), void *ctx) {
    if (n == 0) {
        return;
    }
    parallel_t p = {.n = n, .fn = fn, .ctx = ctx, .failed = mallocz(sizeof(module_t *) * (n + 1))};
    atomic_init(&p.next, 0);

    int threads = VERBOSE ? 1 : core_count();
#if defined(DEBUG_LIR) || defined(DEBUG_ASM) || defined(DEBUG_INTERVAL)
    threads = 1;
#endif
    threads = threads > n ? n : threads;
    threads = threads > PARALLEL_MAX_THREADS ? PARALLEL_MAX_THREADS : threads;

    // this thread works too. A thread that cannot be made leaves its share to the others
    pthread_mutex_lock(&pool.lock);
    while (pool.made < threads - 1 && parallel_thread_new()) {
        pool.made++;
    }
    pool.loop = &p;
    pool.seats = threads - 1;
    pthread_cond_broadcast(&pool.start);
    pthread_mutex_unlock(&pool.lock);

    parallel_run(&p);

    pthread_mutex_lock(&pool.lock);
    pool.seats = 0;
    while (pool.running > 0) {
        pthread_cond_wait(&pool.done, &pool.lock);
    }
    pthread_mutex_unlock(&pool.lock);

    for (int i = 0; i < n; ++i) {
        if (p.failed[i]) {
            dump_errors_exit(p.failed[i]);
        }
    }
}

closure_task_t *closure_tasks_new(slice_t *modules, int *count) {
    int n = 0;
    SLICE_FOR(modules) {
        n += ((module_t *) SLICE_VALUE(modules))->closures->count;
    }
    closure_task_t *tasks = mallocz(sizeof(closure_task_t) * (n + 1));
    *count = n;

    n = 0;
    SLICE_FOR(modules) {
        module_t *m = SLICE_VALUE(modules);
        for (int j = 0; j < m->closures->count; ++j) {
            closure_t *c = m->closures->take[j];
            c->id = n;
            tasks[n].closure = c;
            tasks[n].module = m;
            n++;
        }
    }
    return tasks;
}

void closure_task_run(closure_task_t *task, void (*fn)(void *ctx, closure_t *c), void *ctx) {
    closure_t *c = task->closure;
    task->view = *task->module;
    task->view.errors = slice_new();
    task->view.current_closure = c;
    task->view.unnamed_unique_count = &task->unnamed_unique_count;
    task->unnamed_unique_count = task->first_unnamed = global_var_unique_count;
    task->first_name = task->view.var_unique_count;
    c->module = &task->view;

    jmp_buf *outer = error_catch;
    jmp_buf caught;
    error_catch = &caught;
    if (error_setjmp(caught) == 0) {
        fn(ctx, c);
    }
    error_catch = outer;
    c->module = task->module;
}

int closure_task_finish(closure_task_t *task) {
    dump_errors_exit(&task->view);
    global_var_unique_count += task->unnamed_unique_count - task->first_unnamed;
    return task->view.var_unique_count - task->first_name;
}
