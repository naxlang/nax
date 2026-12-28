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

static int core_count() {
#ifdef _WIN32
    int cores = pthread_num_processors_np();
#else
    int cores = (int) sysconf(_SC_NPROCESSORS_ONLN);
#endif
    return cores > 0 ? cores : 1;
}

static void *parallel_run(void *arg) {
    parallel_t *p = arg;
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
    return NULL;
}

void parallel_for(int n, void (*fn)(void *ctx, int i), void *ctx) {
    parallel_t p = {.n = n, .fn = fn, .ctx = ctx, .failed = mallocz(sizeof(module_t *) * (n + 1))};
    atomic_init(&p.next, 0);

    int threads = VERBOSE ? 1 : core_count();
#if defined(DEBUG_LIR) || defined(DEBUG_ASM) || defined(DEBUG_INTERVAL)
    threads = 1;
#endif
    threads = threads > n ? n : threads;
    threads = threads > PARALLEL_MAX_THREADS ? PARALLEL_MAX_THREADS : threads;

    // this thread works too. A thread that cannot be made leaves its share to the others
    pthread_t made[PARALLEL_MAX_THREADS];
    int count = 0;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, PARALLEL_STACK_SIZE);
    while (count < threads - 1 && pthread_create(&made[count], &attr, parallel_run, &p) == 0) {
        count++;
    }
    pthread_attr_destroy(&attr);

    parallel_run(&p);
    for (int i = 0; i < count; ++i) {
        pthread_join(made[i], NULL);
    }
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
