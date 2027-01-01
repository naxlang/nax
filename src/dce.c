#include "dce.h"

#include <stdlib.h>

#include "src/cfg.h"
#include "src/lir.h"
#include "src/parallel.h"
#include "src/ssa.h"
#include "src/symbol/symbol.h"
#include "utils/table.h"

// what the ops of a closure name
typedef struct {
    int *fns; // the numbers of the closures
    int *data; // the numbers of the asm symbols
    int fn_count;
    int fn_cap;
    int data_count;
    int data_cap;
} dce_refs_t;

// one dce pass: the closures and the asm symbols of every module, and what is live
typedef struct {
    int count;
    closure_task_t *tasks;
    dce_refs_t *refs;
    bool *live;
    table_t *fn_index; // linkident and symbol_name -> index + 1

    int data_count;
    int data_cap;
    asm_global_symbol_t **data;
    bool *data_live;
    table_t *data_index; // asm symbol name -> index + 1

    int *work; // the closures that are live and not looked at yet
    int work_count;

    int *dead; // the closures no other one needs
    int dead_count;
} dce_t;

static void dce_ref(int **list, int *count, int *cap, int k) {
    if (*count == *cap) {
        *cap = *cap ? *cap * 2 : 16;
        *list = realloc(*list, *cap * sizeof(int));
    }
    (*list)[(*count)++] = k;
}

static void dce_mark_fn(dce_t *d, int k) {
    if (!d->live[k]) {
        d->live[k] = true;
        d->work[d->work_count++] = k;
    }
}

static void dce_mark_data(dce_t *d, int k) {
    if (d->data_live[k]) {
        return;
    }
    d->data_live[k] = true;

    // a vtable: every method in it can be called through an interface value
    asm_global_symbol_t *symbol = d->data[k];
    for (int i = 0; symbol->relocs && i < symbol->relocs->count; ++i) {
        asm_global_reloc_t *reloc = symbol->relocs->take[i];
        int to = table_count(reloc->is_fn ? d->fn_index : d->data_index, reloc->name);
        if (to && reloc->is_fn) {
            dce_mark_fn(d, to - 1);
        } else if (to) {
            dce_mark_data(d, to - 1);
        }
    }
}

static void dce_operand(dce_t *d, dce_refs_t *refs, lir_operand_t *operand) {
    if (!operand) {
        return;
    }

    switch (operand->assert_type) {
        case LIR_OPERAND_SYMBOL_LABEL: {
            int k = table_count(d->fn_index, ((lir_symbol_label_t *) operand->value)->ident);
            if (k) {
                dce_ref(&refs->fns, &refs->fn_count, &refs->fn_cap, k - 1);
            }
            return;
        }
        case LIR_OPERAND_SYMBOL_VAR: {
            int k = table_count(d->data_index, ((lir_symbol_var_t *) operand->value)->ident);
            if (k) {
                dce_ref(&refs->data, &refs->data_count, &refs->data_cap, k - 1);
            }
            return;
        }
        case LIR_OPERAND_INDIRECT_ADDR: {
            lir_indirect_addr_t *addr = operand->value;
            dce_operand(d, refs, addr->base);
            dce_operand(d, refs, addr->index);
            return;
        }
        case LIR_OPERAND_ARGS: {
            slice_t *args = operand->value;
            for (int i = 0; i < args->count; ++i) {
                dce_operand(d, refs, args->take[i]);
            }
            return;
        }
        default:
            return;
    }
}

static void dce_ops(dce_t *d, dce_refs_t *refs, linked_t *operations) {
    LINKED_FOR(operations) {
        lir_op_t *op = LINKED_VALUE();
        if (op->code == LIR_OPCODE_LABEL) {
            continue; // names itself
        }
        if (op->asm_body) {
            dce_ops(d, refs, op->asm_body->operations); // what inline_asm puts in place of the call
        } else {
            dce_operand(d, refs, op->first);
        }
        dce_operand(d, refs, op->second);
        dce_operand(d, refs, op->addend);
        dce_operand(d, refs, op->output);
    }
}

static void dce_scan(void *ctx, int i) {
    dce_t *d = ctx;
    dce_ops(d, &d->refs[i], d->tasks[i].closure->operations);
}

static void dce_index_data(dce_t *d, slice_t *symbols) {
    for (int i = 0; i < symbols->count; ++i) {
        asm_global_symbol_t *symbol = symbols->take[i];
        if (d->data_count == d->data_cap) {
            d->data_cap = d->data_cap ? d->data_cap * 2 : 1024;
            d->data = realloc(d->data, d->data_cap * sizeof(asm_global_symbol_t *));
        }
        d->data[d->data_count++] = symbol;
        table_set(d->data_index, symbol->name, (void *) (intptr_t) d->data_count);
    }
}

static bool dce_data_live(dce_t *d, char *name) {
    return d->data_live[table_count(d->data_index, name) - 1];
}

// the symbols something live needs, into out
static void dce_live_data(dce_t *d, slice_t *symbols, slice_t *out) {
    for (int i = 0; i < symbols->count; ++i) {
        asm_global_symbol_t *symbol = symbols->take[i];
        if (dce_data_live(d, symbol->name)) {
            slice_push(out, symbol);
        }
    }
}

// the checks the backend makes are errors of the program, a callee inlined everywhere has them too: cfg finds a missing
// return or match result, ssa an asm register read before it is written. It must fail here, its clones in the callers
// would trip over the missing value first
static void dce_check(void *ctx, closure_t *c) {
    (void) ctx;
    arena_scratch_begin();
    if (c->entry) {
        return; // an #inline always asm, inline_modules made its ssa
    }
    if (c->fndef->rel_path) {
        c->module->rel_path = c->fndef->rel_path;
    }
    cfg(c);
    if (c->fndef->is_asm) {
        ssa(c);
    }
}

static void dce_check_run(void *ctx, int i) {
    dce_t *d = ctx;
    closure_task_t *task = &d->tasks[d->dead[i]];
    closure_task_run(task, dce_check, NULL);
    arena_scratch_end(KEEP_LIR || task->view.errors->count > 0);
}

void dce_modules(slice_t *modules, bool is_archive) {
    dce_t d = {0};
    d.tasks = closure_tasks_new(modules, &d.count);
    if (d.count == 0) {
        return;
    }

    d.refs = calloc(d.count, sizeof(dce_refs_t));
    d.live = calloc(d.count, sizeof(bool));
    d.work = calloc(d.count, sizeof(int));
    d.dead = calloc(d.count, sizeof(int));
    d.fn_index = table_new();
    d.data_index = table_new();

    int k = 0;
    for (int i = 0; i < modules->count; ++i) {
        module_t *m = modules->take[i];
        for (int j = 0; j < m->closures->count; ++j) {
            closure_t *c = m->closures->take[j];
            // calls name the linkident; a closure env entry is named by symbol_name
            table_set(d.fn_index, c->linkident, (void *) (intptr_t) (k + 1));
            if (c->fndef->symbol_name && !table_exist(d.fn_index, c->fndef->symbol_name)) {
                table_set(d.fn_index, c->fndef->symbol_name, (void *) (intptr_t) (k + 1));
            }
            dce_index_data(&d, c->asm_symbols);
            k++;
        }
        dce_index_data(&d, m->asm_global_symbols);
    }
    d.data_live = calloc(d.data_count + 1, sizeof(bool));

    // roots: the entry, and every fn something outside the nax code may call by name. In a program that is a #linkid fn
    // nax code names somewhere (is_used): a fn in any body, a method in one the program can reach, its name is known only
    // when the body is inferred. An archive is linked into code this build does not see, each #linkid fn of it stays
    for (int i = 0; i < d.count; ++i) {
        closure_t *c = d.tasks[i].closure;
        bool root = str_equal(c->linkident, FN_MAIN_LINKID);
        if (!root && c->fndef->linkid) {
            symbol_t *s = symbol_table_get_noref(c->fndef->symbol_name);
            root = is_archive || (s && s->is_used);
        }
        if (root) {
            dce_mark_fn(&d, i);
        }
    }

    parallel_for(d.count, dce_scan, &d);
    while (d.work_count > 0) {
        dce_refs_t *refs = &d.refs[d.work[--d.work_count]];
        for (int i = 0; i < refs->fn_count; ++i) {
            dce_mark_fn(&d, refs->fns[i]);
        }
        for (int i = 0; i < refs->data_count; ++i) {
            dce_mark_data(&d, refs->data[i]);
        }
    }

    for (int i = 0; i < d.count; ++i) {
        if (!d.live[i]) {
            d.dead[d.dead_count++] = i;
        }
    }
    parallel_for(d.dead_count, dce_check_run, &d);

    k = 0;
    for (int i = 0; i < modules->count; ++i) {
        module_t *m = modules->take[i];
        slice_t *global_vars = m->asm_global_symbols;
        m->asm_global_symbols = slice_new();
        dce_live_data(&d, global_vars, m->asm_global_symbols);

        slice_t *closures = slice_new();
        for (int j = 0; j < m->closures->count; ++j, ++k) {
            closure_t *c = m->closures->take[j];
            if (d.live[k]) {
                slice_push(closures, c);
                continue;
            }
            m->var_unique_count += closure_task_finish(&d.tasks[k]);
            if (!KEEP_LIR) {
                c->fndef->closure = NULL;
            }
            // a vtable it was the first to make in the module may be used by live code, it is assembled with the global vars
            dce_live_data(&d, c->asm_symbols, m->asm_global_symbols);
        }
        m->closures = closures;
    }

    slice_t *vars = symbol_var_list;
    symbol_var_list = slice_new();
    SLICE_FOR(vars) {
        symbol_t *s = SLICE_VALUE(vars);
        if (dce_data_live(&d, s->ident)) {
            slice_push(symbol_var_list, s);
        }
    }
}
