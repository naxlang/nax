#include "dce.h"

#include <stdlib.h>

#include "src/cfg.h"
#include "src/lir.h"
#include "src/ssa.h"
#include "src/symbol/symbol.h"
#include "utils/table.h"

// one dce pass: the closures and the asm symbols of every module, and what is live
typedef struct {
    int count;
    closure_t **closures;
    bool *live;
    table_t *fn_index; // linkident and symbol_name -> index + 1

    table_t *data_index; // asm symbol name -> asm_global_symbol_t*
    table_t *data_live; // asm symbol name -> 1

    slice_t *work; // closure_t*, live and not scanned yet
} dce_t;

static void dce_mark_fn(dce_t *d, char *name) {
    intptr_t k = (intptr_t) table_get(d->fn_index, name);
    if (k == 0 || d->live[k - 1]) {
        return;
    }
    d->live[k - 1] = true;
    slice_push(d->work, d->closures[k - 1]);
}

static void dce_mark_data(dce_t *d, char *name) {
    asm_global_symbol_t *symbol = table_get(d->data_index, name);
    if (!symbol || table_exist(d->data_live, name)) {
        return;
    }
    table_set(d->data_live, name, (void *) 1);

    // a vtable: every method in it can be called through an interface value
    for (int i = 0; symbol->relocs && i < symbol->relocs->count; ++i) {
        asm_global_reloc_t *reloc = symbol->relocs->take[i];
        if (reloc->is_fn) {
            dce_mark_fn(d, reloc->name);
        } else {
            dce_mark_data(d, reloc->name);
        }
    }
}

static void dce_operand(dce_t *d, lir_operand_t *operand) {
    if (!operand) {
        return;
    }

    switch (operand->assert_type) {
        case LIR_OPERAND_SYMBOL_LABEL:
            dce_mark_fn(d, ((lir_symbol_label_t *) operand->value)->ident);
            return;
        case LIR_OPERAND_SYMBOL_VAR:
            dce_mark_data(d, ((lir_symbol_var_t *) operand->value)->ident);
            return;
        case LIR_OPERAND_INDIRECT_ADDR: {
            lir_indirect_addr_t *addr = operand->value;
            dce_operand(d, addr->base);
            dce_operand(d, addr->index);
            return;
        }
        case LIR_OPERAND_ARGS: {
            slice_t *args = operand->value;
            for (int i = 0; i < args->count; ++i) {
                dce_operand(d, args->take[i]);
            }
            return;
        }
        default:
            return;
    }
}

static void dce_scan(dce_t *d, closure_t *c) {
    LINKED_FOR(c->operations) {
        lir_op_t *op = LINKED_VALUE();
        dce_operand(d, op->first);
        dce_operand(d, op->second);
        dce_operand(d, op->addend);
        dce_operand(d, op->output);
    }
}

static void dce_index_data(dce_t *d, slice_t *symbols) {
    for (int i = 0; symbols && i < symbols->count; ++i) {
        asm_global_symbol_t *symbol = symbols->take[i];
        table_set(d->data_index, symbol->name, symbol);
    }
}

void dce_modules(slice_t *modules, bool final) {
    dce_t d = {0};
    for (int i = 0; i < modules->count; ++i) {
        module_t *m = modules->take[i];
        d.count += m->closures->count;
    }
    if (d.count == 0) {
        return;
    }

    d.closures = calloc(d.count, sizeof(closure_t *));
    d.live = calloc(d.count, sizeof(bool));
    d.fn_index = table_new();
    d.data_index = table_new();
    d.data_live = table_new();
    d.work = slice_new();

    int k = 0;
    for (int i = 0; i < modules->count; ++i) {
        module_t *m = modules->take[i];
        dce_index_data(&d, m->dce_symbols);
        for (int j = 0; j < m->closures->count; ++j) {
            closure_t *c = m->closures->take[j];
            d.closures[k] = c;
            // calls name the linkident; a closure env entry is named by symbol_name
            table_set(d.fn_index, c->linkident, (void *) (intptr_t) (k + 1));
            if (c->fndef->symbol_name && !table_exist(d.fn_index, c->fndef->symbol_name)) {
                table_set(d.fn_index, c->fndef->symbol_name, (void *) (intptr_t) (k + 1));
            }
            dce_index_data(&d, c->asm_symbols);
            k++;
        }
    }

    // roots: the entry, and every fn something outside the nax code may call by name. build_assembler emits a
    // #linkid fn only when nax code names it somewhere (ref_count), dead code included: such a fn stays
    for (int i = 0; i < d.count; ++i) {
        closure_t *c = d.closures[i];
        bool root = str_equal(c->linkident, FN_MAIN_LINKID);
        if (!root && c->fndef->linkid) {
            symbol_t *s = symbol_table_get_noref(c->fndef->symbol_name);
            root = s && s->ref_count > 0;
        }
        if (root && !d.live[i]) {
            d.live[i] = true;
            slice_push(d.work, c);
        }
    }

    while (d.work->count > 0) {
        closure_t *c = d.work->take[--d.work->count];
        dce_scan(&d, c);
    }

    k = 0;
    for (int i = 0; i < modules->count; ++i) {
        module_t *m = modules->take[i];

        // the asm symbols of removed closures stay while live code may reference them
        slice_t *symbols = slice_new();
        for (int j = 0; m->dce_symbols && j < m->dce_symbols->count; ++j) {
            asm_global_symbol_t *symbol = m->dce_symbols->take[j];
            if (table_exist(d.data_live, symbol->name)) {
                slice_push(symbols, symbol);
            }
        }

        slice_t *closures = slice_new();
        for (int j = 0; j < m->closures->count; ++j, ++k) {
            closure_t *c = m->closures->take[j];
            if (d.live[k]) {
                slice_push(closures, c);
                continue;
            }

            // the checks the backend makes are errors of the program, a fn nothing calls has them too: cfg finds a
            // missing return or match result, ssa an asm register read before it is written. A callee inlined
            // everywhere must fail here, its clones in the callers would trip over the missing value first
            char *rel_path = m->rel_path;
            if (c->fndef->rel_path) {
                m->rel_path = c->fndef->rel_path;
            }
            cfg(c);
            if (c->fndef->is_asm) {
                ssa(c);
            }
            m->rel_path = rel_path;
            for (int s = 0; s < c->asm_symbols->count; ++s) {
                asm_global_symbol_t *symbol = c->asm_symbols->take[s];
                if (table_exist(d.data_live, symbol->name)) {
                    slice_push(symbols, symbol);
                }
            }
        }
        m->closures = closures;

        if (final) {
            // assembled with the global vars of the module, see build_assembler
            slice_concat(m->asm_global_symbols, symbols);
            m->dce_symbols = NULL;
        } else {
            m->dce_symbols = symbols;
        }
    }

    free(d.closures);
    free(d.live);
}
