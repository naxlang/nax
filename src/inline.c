#include "inline.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/agg_opt.h"
#include "src/build/config.h"
#include "src/error.h"
#include "src/lir.h"
#include "src/module.h"
#include "src/symbol/symbol.h"
#include "utils/custom_links.h"
#include "utils/linked.h"
#include "utils/table.h"

/**
 * Unit of the cost model: about one arm64 instruction. A callee is inlined when its cost, less what the call itself
 * costs (call_credit), is within the threshold of the caller's mode.
 */
#define INLINE_THRESHOLD_X 60
#define INLINE_MIN_CALLER_OPS 2000
#define INLINE_GROWTH_FACTOR 8

#define INLINE_THRESHOLD_N 30
#define INLINE_N_CALLEE_FRAME 256 // .n callee: bytes of stack aggregates it may bring along
#define INLINE_N_CALLER_FRAME 1024 // .n caller: bytes of stack aggregates all inlined callees may add together

static int64_t inline_site_count = 0;

// ---------------------------------------------------------------------------------------------------------------
// callee analysis
// ---------------------------------------------------------------------------------------------------------------

typedef struct {
    const char *reject; // why the closure cannot be cloned into another one, NULL when it can
    lir_op_t *fn_begin;
    slice_t *params; // lir_var_t*
    table_t *defs; // var ident -> number of ops that define it (as the output)
    table_t *def_op; // var ident -> the first op that defines it
    table_t *lea_agg; // var ident -> stack_agg_t*, a var that a LEA of an aggregate defines
    table_t *labels; // label ident -> 1, the labels the closure defines
    table_t *targets; // label ident -> 1, the labels some branch jumps to
    slice_t *rets; // lir_op_t*, the RETURN ops that carry a value
    bool *param_ro; // the param is only read through (the callee never writes or leaks the aggregate)
    bool *param_fwd; // a scalar param the callee never writes: the arg can stand in for it
    bool *param_imm; // ... and an immediate arg can too, no use of it needs a var
    bool no_store; // no op writes memory and nothing is called: memory does not change while the clone runs
    int cost;
    uint8_t *param_flags; // PARAM_FEEDS_IF, PARAM_MAY_FEED_IF; NULL when no param is a scalar it never assigns
    bool never_returns; // the body goes straight into a call that does not return
    bool ret_const; // every return gives the same constant
} callee_info_t;

typedef struct {
    closure_t *c;
    int index; // tarjan
    int low;
    bool visited;
    bool on_stack;
    bool recursive; // in a cycle of the call graph, a call to itself is one
    slice_t *edges; // int, closure indexes
    callee_info_t *info; // built when first asked for, after the closure has done its own inlining
    bool done; // the closure has done its own inlining
} inode_t;

static int op_cost(lir_op_t *op) {
    switch (op->code) {
        case LIR_OPCODE_LABEL:
        case LIR_OPCODE_NOP:
        case LIR_OPCODE_FN_BEGIN:
        case LIR_OPCODE_FN_END:
        case LIR_OPCODE_SAFEPOINT:
        case LIR_OPCODE_PHI:
            return 0;
        case LIR_OPCODE_CALL:
            return 8 + ((slice_t *) op->second->value)->count;
        case LIR_OPCODE_RT_CALL:
        case LIR_OPCODE_MEMCPY:
            return 6;
        default:
            return 1;
    }
}

static int closure_cost(closure_t *c) {
    int cost = 0;
    LINKED_FOR(c->operations) {
        cost += op_cost(LINKED_VALUE());
    }
    return cost;
}

static bool is_ind(type_t t) {
    return t.storage_kind == STORAGE_KIND_IND && t.storage_size > 0;
}

// a var that only appears as the base of a scalar load keeps the aggregate it points to unchanged
static bool operand_read_only_use(lir_op_t *op, lir_operand_t *operand, lir_var_t *param) {
    if (!operand) {
        return true;
    }

    if (operand->assert_type == LIR_OPERAND_VAR) {
        lir_var_t *v = operand->value;
        // `return p` hands the aggregate to the caller, which makes the alias visible there
        return !str_equal(v->ident, param->ident) || op->code == LIR_OPCODE_RETURN;
    }

    if (operand->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
        lir_indirect_addr_t *addr = operand->value;
        bool base_is_param = addr->base && addr->base->assert_type == LIR_OPERAND_VAR &&
                             str_equal(((lir_var_t *) addr->base->value)->ident, param->ident);
        bool index_is_param = addr->index && addr->index->assert_type == LIR_OPERAND_VAR &&
                              str_equal(((lir_var_t *) addr->index->value)->ident, param->ident);
        if (index_is_param) {
            return false;
        }
        if (!base_is_param) {
            return true;
        }
        // reading a scalar through it is fine, an aggregate address could be written through later
        return !is_ind(addr->type) && op->code != LIR_OPCODE_LEA && operand != op->output;
    }

    if (operand->assert_type == LIR_OPERAND_ARGS) {
        slice_t *args = operand->value;
        for (int i = 0; i < args->count; ++i) {
            lir_operand_t *a = args->take[i];
            if (a->assert_type == LIR_OPERAND_VAR && str_equal(((lir_var_t *) a->value)->ident, param->ident)) {
                return false;
            }
            if (!operand_read_only_use(op, a, param)) {
                return false;
            }
        }
        return true;
    }

    return true;
}

static bool op_param_read_only(lir_op_t *op, lir_var_t *param) {
    // the param is an input of the op only, never its output
    if (op->output && op->output->assert_type == LIR_OPERAND_VAR &&
        str_equal(((lir_var_t *) op->output->value)->ident, param->ident)) {
        return false;
    }

    return operand_read_only_use(op, op->first, param) && operand_read_only_use(op, op->second, param) &&
           operand_read_only_use(op, op->addend, param) && operand_read_only_use(op, op->output, param);
}

// a symbol of another module that is local to it cannot be reached from this one
static bool symbol_reachable(module_t *from, module_t *callee_module, lir_operand_t *o) {
    if (from == callee_module) {
        return true;
    }
    char *ident = NULL;
    if (o->assert_type == LIR_OPERAND_SYMBOL_LABEL) {
        ident = ((lir_symbol_label_t *) o->value)->ident;
    } else if (o->assert_type == LIR_OPERAND_SYMBOL_VAR) {
        ident = ((lir_symbol_var_t *) o->value)->ident;
    }
    if (!ident) {
        return true;
    }
    symbol_t *s = symbol_table_get_noref(ident);
    return !s || !s->is_local;
}

static void collect_symbol_operands(lir_operand_t *o, slice_t *out) {
    if (!o) {
        return;
    }
    if (o->assert_type == LIR_OPERAND_SYMBOL_LABEL || o->assert_type == LIR_OPERAND_SYMBOL_VAR) {
        slice_push(out, o);
    } else if (o->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
        lir_indirect_addr_t *addr = o->value;
        collect_symbol_operands(addr->base, out);
        collect_symbol_operands(addr->index, out);
    } else if (o->assert_type == LIR_OPERAND_ARGS) {
        slice_t *args = o->value;
        for (int i = 0; i < args->count; ++i) {
            collect_symbol_operands(args->take[i], out);
        }
    }
}

static bool names_param(lir_operand_t *o, lir_var_t *param) {
    return o && o->assert_type == LIR_OPERAND_VAR && str_equal(((lir_var_t *) o->value)->ident, param->ident);
}

// the operand tree mentions the param anywhere
static bool param_used_by(lir_operand_t *o, lir_var_t *param) {
    slice_t *vars = slice_new();
    lir_operand_vars(o, vars);
    bool used = false;
    for (int i = 0; i < vars->count && !used; ++i) {
        used = str_equal(((lir_var_t *) vars->take[i])->ident, param->ident);
    }
    slice_free(vars);
    return used;
}

// an immediate can take the place of the param at this operand slot (0 first, 1 second, 2 addend, 3 output)
static bool imm_position_ok(lir_op_t *op, int slot, lir_operand_t *o, lir_var_t *param) {
    if (o->assert_type == LIR_OPERAND_ARGS) {
        slice_t *args = o->value;
        for (int i = 0; i < args->count; ++i) {
            lir_operand_t *a = args->take[i];
            if (a->assert_type != LIR_OPERAND_VAR && param_used_by(a, param)) {
                return false;
            }
        }
        return op->code == LIR_OPCODE_CALL || op->code == LIR_OPCODE_RT_CALL;
    }
    if (!names_param(o, param)) {
        return false; // the base or index of an access
    }
    if (slot == 0) {
        return op->code == LIR_OPCODE_MOVE || op->code == LIR_OPCODE_RETURN;
    }
    if (slot != 1) {
        return false;
    }
    switch (op->code) {
        case LIR_OPCODE_ADD:
        case LIR_OPCODE_SUB:
        case LIR_OPCODE_MUL:
        case LIR_OPCODE_AND:
        case LIR_OPCODE_OR:
        case LIR_OPCODE_XOR:
        case LIR_OPCODE_USHL:
        case LIR_OPCODE_USHR:
        case LIR_OPCODE_SSHR:
        case LIR_OPCODE_SLT:
        case LIR_OPCODE_USLT:
        case LIR_OPCODE_SLE:
        case LIR_OPCODE_USLE:
        case LIR_OPCODE_SGT:
        case LIR_OPCODE_USGT:
        case LIR_OPCODE_SGE:
        case LIR_OPCODE_USGE:
        case LIR_OPCODE_SEE:
        case LIR_OPCODE_SNE:
            return true;
        default:
            return lir_op_branch_cmp(op);
    }
}

static callee_info_t *callee_analyze(closure_t *c) {
    callee_info_t *info = NEW(callee_info_t);
    info->defs = table_new();
    info->def_op = table_new();
    info->lea_agg = table_new();
    info->labels = table_new();
    info->targets = table_new();
    info->rets = slice_new();
    info->cost = closure_cost(c);

    // before cfg the ops of a fn that is not asm name vars, immediates, symbols, memory through a var, and stack
    // slots only in the LEA that makes an aggregate: all of it can be cloned
    ast_fndef_t *fndef = c->fndef;
    if (fndef->is_asm) {
        info->reject = "asm";
        return info;
    }
    if (fndef->captures->length > 0) {
        info->reject = "captures";
        return info;
    }

    info->no_store = true;
    LINKED_FOR(c->operations) {
        lir_op_t *op = LINKED_VALUE();
        if (lir_op_call(op) || op->code == LIR_OPCODE_MEMCPY || op->code == LIR_OPCODE_VSTORE ||
            (op->output && op->output->assert_type == LIR_OPERAND_INDIRECT_ADDR)) {
            info->no_store = false;
        }

        switch (op->code) {
            case LIR_OPCODE_RET:
                info->reject = "ret in a match";
                return info;
            case LIR_OPCODE_FN_BEGIN:
                info->fn_begin = op;
                break;
            case LIR_OPCODE_LABEL:
                table_set(info->labels, ((lir_symbol_label_t *) op->output->value)->ident, (void *) 1);
                break;
            default:
                break;
        }
        if (op->code != LIR_OPCODE_LABEL && op->output && op->output->assert_type == LIR_OPERAND_SYMBOL_LABEL) {
            table_set(info->targets, ((lir_symbol_label_t *) op->output->value)->ident, (void *) 1);
        }

        if (op->output && op->output->assert_type == LIR_OPERAND_VAR) {
            char *ident = ((lir_var_t *) op->output->value)->ident;
            table_incr(info->defs, ident);
            if (!table_get(info->def_op, ident)) {
                table_set(info->def_op, ident, op);
            }
            if (op->code == LIR_OPCODE_LEA && op->first->assert_type == LIR_OPERAND_STACK) {
                lir_stack_t *stack = op->first->value;
                if (stack->agg) {
                    table_set(info->lea_agg, ((lir_var_t *) op->output->value)->ident, stack->agg);
                }
            }
        }

        if (op->code == LIR_OPCODE_RETURN && op->first) {
            slice_push(info->rets, op);
        }
    }

    info->params = info->fn_begin->output->value;

    info->param_ro = calloc(info->params->count + 1, sizeof(bool));
    for (int i = 0; i < info->params->count; ++i) {
        lir_var_t *param = info->params->take[i];
        bool ro = is_ind(param->type) && !table_exist(c->stack_pins, param->old);
        LINKED_FOR(c->operations) {
            if (!ro) {
                break;
            }
            lir_op_t *op = LINKED_VALUE();
            if (op->code == LIR_OPCODE_FN_BEGIN) {
                continue;
            }
            ro = op_param_read_only(op, param);
        }
        info->param_ro[i] = ro;
    }

    info->param_fwd = calloc(info->params->count + 1, sizeof(bool));
    info->param_imm = calloc(info->params->count + 1, sizeof(bool));
    for (int i = 0; i < info->params->count; ++i) {
        lir_var_t *param = info->params->take[i];
        if (is_ind(param->type) || table_exist(c->stack_pins, param->old) || table_count(info->defs, param->ident) > 0) {
            continue;
        }
        info->param_fwd[i] = true;
        info->param_imm[i] = true;
        LINKED_FOR(c->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op->code == LIR_OPCODE_FN_BEGIN) {
                continue;
            }
            lir_operand_t *slots[4] = {op->first, op->second, op->addend, op->output};
            for (int k = 0; k < 4; ++k) {
                if (!slots[k] || !param_used_by(slots[k], param)) {
                    continue;
                }
                if (!imm_position_ok(op, k, slots[k], param)) {
                    info->param_imm[i] = false;
                }
            }
        }
    }
    return info;
}

// ---------------------------------------------------------------------------------------------------------------
// call graph
// ---------------------------------------------------------------------------------------------------------------

typedef struct {
    inode_t *nodes;
    int count;
    table_t *index; // linkident -> index + 1
    int next_index;
    slice_t *stack; // int
    slice_t *order; // int, callee first
} graph_t;

static int graph_find(graph_t *g, char *ident) {
    return (int) (intptr_t) table_get(g->index, ident) - 1;
}

static void tarjan(graph_t *g, int v) {
    inode_t *n = &g->nodes[v];
    n->visited = true;
    n->index = n->low = g->next_index++;
    slice_push(g->stack, (void *) (intptr_t) v);
    n->on_stack = true;

    for (int i = 0; i < n->edges->count; ++i) {
        int w = (int) (intptr_t) n->edges->take[i];
        inode_t *wn = &g->nodes[w];
        if (w == v) {
            n->recursive = true;
            continue;
        }
        if (!wn->visited) {
            tarjan(g, w);
            if (wn->low < n->low) n->low = wn->low;
        } else if (wn->on_stack && wn->index < n->low) {
            n->low = wn->index;
        }
    }

    if (n->low == n->index) {
        slice_t *comp = slice_new();
        while (true) {
            int w = (int) (intptr_t) g->stack->take[g->stack->count - 1];
            g->stack->count--;
            g->nodes[w].on_stack = false;
            slice_push(comp, (void *) (intptr_t) w);
            if (w == v) break;
        }
        for (int i = 0; i < comp->count; ++i) {
            int w = (int) (intptr_t) comp->take[i];
            if (comp->count > 1) g->nodes[w].recursive = true;
            slice_push(g->order, (void *) (intptr_t) w);
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------
// splice
// ---------------------------------------------------------------------------------------------------------------

typedef struct {
    closure_t *caller;
    closure_t *callee;
    callee_info_t *info;
    module_t *m;
    int64_t site;
    table_t *var_map; // callee var ident -> new ident
    table_t *label_map; // callee label ident -> new ident
    table_t *agg_map; // "<agg id>" -> stack_agg_t* of the caller
    table_t *forward; // callee param ident -> the arg operand that stands in for it
    int line;
    int column;
    int callee_file; // the number of the path of the callee when its file is not the caller's, else 0
} splice_t;

static char *splice_suffix(splice_t *s, char *ident, char *kind) {
    size_t size = strlen(ident) + 48;
    char *r = mallocz(size);
    snprintf(r, size, "%s.%s%" PRId64, ident, kind, s->site);
    return r;
}

static char *map_var_ident(splice_t *s, lir_var_t *v) {
    char *mapped = table_get(s->var_map, v->ident);
    if (mapped) {
        return mapped;
    }
    char *fresh = splice_suffix(s, v->ident, "i");
    symbol_table_set_var(fresh, v->type, s->m);
    table_set(s->var_map, v->ident, fresh);
    if (table_exist(s->callee->stack_pins, v->old)) {
        // the address of the callee's var is taken, so is the address of the clone
        table_set(s->caller->stack_pins, fresh, (void *) 1);
    }
    return fresh;
}

// lir_operand_copy shares the lir_imm_t, and lower rewrites it in place (an arm64 float imm becomes its fmov encoding),
// so every use of an immediate needs an imm of its own
static lir_operand_t *copy_operand(lir_operand_t *o) {
    lir_operand_t *r = lir_operand_copy(o);
    if (r && r->assert_type == LIR_OPERAND_IMM) {
        lir_imm_t *imm = NEW(lir_imm_t);
        *imm = *(lir_imm_t *) o->value;
        r->value = imm;
    }
    return r;
}

static lir_operand_t *clone_operand(splice_t *s, lir_operand_t *o) {
    if (!o) {
        return NULL;
    }

    switch (o->assert_type) {
        case LIR_OPERAND_VAR: {
            lir_var_t *fv = o->value;
            lir_operand_t *fwd = table_get(s->forward, fv->ident);
            if (fwd) {
                lir_operand_t *r = copy_operand(fwd);
                r->pos = o->pos;
                return r;
            }
            lir_operand_t *n = lir_operand_copy(o);
            lir_var_t *v = n->value;
            char *ident = map_var_ident(s, o->value);
            v->ident = ident;
            v->old = ident;
            n->pos = o->pos;
            return n;
        }
        case LIR_OPERAND_INDIRECT_ADDR: {
            lir_indirect_addr_t *addr = o->value;
            lir_indirect_addr_t *n = NEW(lir_indirect_addr_t);
            n->base = clone_operand(s, addr->base);
            n->index = clone_operand(s, addr->index);
            n->offset = addr->offset;
            n->type = addr->type;
            n->scale = addr->scale;
            lir_operand_t *r = lir_operand_copy(o);
            r->value = n;
            r->pos = o->pos;
            return r;
        }
        case LIR_OPERAND_ARGS: {
            slice_t *args = o->value;
            slice_t *n = slice_new();
            for (int i = 0; i < args->count; ++i) {
                slice_push(n, clone_operand(s, args->take[i]));
            }
            lir_operand_t *r = operand_new(LIR_OPERAND_ARGS, n);
            r->pos = o->pos;
            return r;
        }
        case LIR_OPERAND_SYMBOL_LABEL: {
            lir_symbol_label_t *label = o->value;
            char *mapped = table_get(s->label_map, label->ident);
            lir_operand_t *r = mapped ? lir_label_operand(mapped, true) : lir_copy_label_operand(o);
            r->pos = o->pos;
            return r;
        }
        default: {
            lir_operand_t *r = copy_operand(o);
            r->pos = o->pos;
            return r;
        }
    }
}

static lir_op_t *new_op_like(splice_t *s, lir_op_t *op) {
    lir_op_t *n = NEW(lir_op_t);
    n->code = op->code;
    n->resolve_char = op->resolve_char;
    n->raw_call = op->raw_call;
    n->raw = op->raw;
    if (op->line > 0) {
        // the callee keeps its own source position (file:line:column of a panic); the number of its file goes into
        // the column when it is not the caller's
        n->line = op->line;
        n->column = s->callee_file && !lir_col_file(op->column) ? lir_col_pack(op->column, s->callee_file) : op->column;
    } else {
        n->line = s->line;
        n->column = s->column;
    }
    n->first = clone_operand(s, op->first);
    n->second = clone_operand(s, op->second);
    n->addend = clone_operand(s, op->addend);
    n->output = clone_operand(s, op->output);
    set_operand_flag(n->first);
    set_operand_flag(n->second);
    set_operand_flag(n->addend);
    set_operand_flag(n->output);
    return n;
}

static void push_op(splice_t *s, linked_t *out, lir_op_t *op) {
    op->line = s->line;
    op->column = s->column;
    linked_push(out, op);
}

static stack_agg_t *agg_lookup(splice_t *s, stack_agg_t *agg) {
    char key[32];
    snprintf(key, sizeof(key), "%d", agg->id);
    return table_get(s->agg_map, key);
}

static void agg_record(splice_t *s, stack_agg_t *agg, stack_agg_t *mapped) {
    char key[32];
    snprintf(key, sizeof(key), "%d", agg->id);
    table_set(s->agg_map, key, mapped);
}

// a LEA of a new aggregate of the caller into the var `dst`, the first one makes the aggregate
static lir_op_t *agg_lea(splice_t *s, type_t type, lir_operand_t *dst, stack_agg_t *callee_agg) {
    stack_agg_t *mapped = callee_agg ? agg_lookup(s, callee_agg) : NULL;
    if (mapped) {
        return lir_op_lea(dst, mapped->operand);
    }

    lir_op_t *lea = lir_stack_alloc(s->caller, type, dst);
    if (callee_agg) {
        agg_record(s, callee_agg, ((lir_stack_t *) lea->first->value)->agg);
    }
    return lea;
}

typedef enum {
    PARAM_MOVE, // a scalar
    PARAM_FORWARD, // a scalar the callee only reads: the arg takes its place, no move
    PARAM_TAKE, // the aggregate of an argument nobody else uses
    PARAM_ALIAS, // the callee only reads the aggregate of the argument
    PARAM_COPY,
} param_mode_t;

typedef struct {
    table_t *occ; // var ident -> operands that name it
    table_t *defs; // var ident -> ops that define it
    table_t *def_op; // var ident -> the first op that defines it
    table_t *params; // var ident of the caller's own params
} caller_counts_t;

static void count_operand(caller_counts_t *k, lir_operand_t *o) {
    slice_t *vars = slice_new();
    lir_operand_vars(o, vars);
    for (int i = 0; i < vars->count; ++i) {
        table_incr(k->occ, ((lir_var_t *) vars->take[i])->ident);
    }
    slice_free(vars);
}

static caller_counts_t *caller_count(closure_t *c) {
    caller_counts_t *k = NEW(caller_counts_t);
    k->occ = table_new();
    k->defs = table_new();
    k->def_op = table_new();
    k->params = table_new();

    LINKED_FOR(c->operations) {
        lir_op_t *op = LINKED_VALUE();
        if (op->code == LIR_OPCODE_FN_BEGIN) {
            slice_t *params = op->output->value;
            for (int i = 0; i < params->count; ++i) {
                table_set(k->params, ((lir_var_t *) params->take[i])->ident, (void *) 1);
            }
            continue;
        }
        count_operand(k, op->first);
        count_operand(k, op->second);
        count_operand(k, op->addend);
        count_operand(k, op->output);
        if (op->output && op->output->assert_type == LIR_OPERAND_VAR) {
            char *ident = ((lir_var_t *) op->output->value)->ident;
            table_incr(k->defs, ident);
            if (!table_get(k->def_op, ident)) {
                table_set(k->def_op, ident, op);
            }
        }
    }
    return k;
}

typedef struct {
    closure_t *c;
    caller_counts_t *counts;
    table_t *fresh; // var ident -> epoch + 1, the var holds an aggregate nobody else references
    int epoch; // grows at every label and branch of the caller itself
    bool in_loop; // the call site sits inside a loop of the caller
} caller_state_t;

static bool arg_takeable(caller_state_t *st, lir_operand_t *arg) {
    if (arg->assert_type != LIR_OPERAND_VAR) {
        return false;
    }
    char *ident = ((lir_var_t *) arg->value)->ident;
    // defined once, by a call that made the aggregate, and used only by the call that takes it
    return table_count(st->counts->occ, ident) == 2 && table_count(st->counts->defs, ident) == 1 &&
           (int) (intptr_t) table_get(st->fresh, ident) == st->epoch + 1;
}

static bool arg_aliasable(caller_state_t *st, lir_operand_t *arg) {
    if (arg->assert_type != LIR_OPERAND_VAR) {
        return false;
    }
    lir_var_t *v = arg->value;
    if (table_exist(st->c->stack_pins, v->old)) {
        return false;
    }

    // a param of the caller is its own copy of the aggregate
    if (table_exist(st->counts->params, v->ident)) {
        return table_count(st->counts->defs, v->ident) == 0;
    }

    if (table_count(st->counts->defs, v->ident) != 1) {
        return false;
    }
    lir_op_t *def = table_get(st->counts->def_op, v->ident);
    return def && def->code == LIR_OPCODE_LEA && def->first->assert_type == LIR_OPERAND_STACK &&
           ((lir_stack_t *) def->first->value)->agg != NULL;
}

static bool scalar_compatible(lir_operand_t *arg, lir_var_t *param) {
    if (arg->assert_type != LIR_OPERAND_VAR) {
        return true;
    }
    type_t a = ((lir_var_t *) arg->value)->type;
    type_t b = param->type;
    return a.storage_size == b.storage_size &&
           type_kind_trans_alloc(a.map_imm_kind) == type_kind_trans_alloc(b.map_imm_kind);
}

// the operand that can stand in for the scalar param of the callee: an immediate (an arg var that is made once by
// moving one counts), or a var that nothing in the clone writes. NULL when the param needs its own var.
static lir_operand_t *forwardable(splice_t *s, caller_state_t *st, callee_info_t *info, int i, lir_operand_t *arg,
                                  lir_operand_t *result) {
    lir_var_t *param = info->params->take[i];
    if (!info->param_fwd[i]) {
        return NULL;
    }

    lir_operand_t *imm = NULL;
    if (arg->assert_type == LIR_OPERAND_IMM) {
        imm = arg;
    } else if (arg->assert_type == LIR_OPERAND_VAR) {
        lir_var_t *v = arg->value;
        lir_op_t *def = table_get(st->counts->def_op, v->ident);
        if (def && table_count(st->counts->defs, v->ident) == 1 && !table_exist(st->counts->params, v->ident) &&
            !table_exist(s->caller->stack_pins, v->old) && def->code == LIR_OPCODE_MOVE && def->first &&
            def->first->assert_type == LIR_OPERAND_IMM) {
            imm = def->first;
        }
    }
    if (imm) {
        lir_imm_t *value = imm->value;
        if (info->param_imm[i] && value->kind != TYPE_STRING &&
            type_kind_trans_alloc(value->kind) == type_kind_trans_alloc(param->type.kind)) {
            return imm;
        }
    }
    if (arg->assert_type != LIR_OPERAND_VAR) {
        return NULL;
    }

    lir_var_t *v = arg->value;
    if (table_exist(s->caller->stack_pins, v->old) || !scalar_compatible(arg, param)) {
        return NULL;
    }
    // the result is written while the callee may still read the param
    if (result && result->assert_type == LIR_OPERAND_VAR && str_equal(((lir_var_t *) result->value)->ident, v->ident)) {
        return NULL;
    }
    return arg;
}

typedef enum {
    RET_NONE,
    RET_SCALAR,
    RET_RENAME, // the aggregate the callee builds is the result
    RET_COPY,
} ret_mode_t;

/**
 * An aggregate the callee returns is built in storage the callee owns: a local one, or a param that got a copy of its
 * own. The root names it, -1 when the var is not such storage.
 */
static int ret_root(splice_t *s, lir_var_t *v, param_mode_t *modes) {
    callee_info_t *info = s->info;
    if (table_exist(s->callee->stack_pins, v->old)) {
        return -1;
    }

    stack_agg_t *agg = table_get(info->lea_agg, v->ident);
    if (agg && table_count(info->defs, v->ident) == 1) {
        return agg->id;
    }

    for (int i = 0; i < info->params->count; ++i) {
        lir_var_t *p = info->params->take[i];
        if (str_equal(p->ident, v->ident)) {
            if (table_count(info->defs, v->ident) != 0) {
                return -1;
            }
            if (modes[i] == PARAM_TAKE || modes[i] == PARAM_COPY) {
                return 100000 + i;
            }
            return -1;
        }
    }
    return -1;
}

/**
 * Replace the call by a clone of the callee. Returns the operations that take the place of the call.
 */
static linked_t *splice_call(closure_t *caller, closure_t *callee, callee_info_t *info, lir_op_t *call,
                             caller_state_t *st, bool *result_fresh) {
    splice_t sp = {0};
    sp.caller = caller;
    sp.callee = callee;
    sp.info = info;
    sp.m = caller->module;
    sp.site = inline_site_count++;
    sp.var_map = table_new();
    sp.label_map = table_new();
    sp.agg_map = table_new();
    sp.forward = table_new();
    sp.line = call->line;
    sp.column = call->column;
    sp.callee_file = 0;
    if (callee->fndef->rel_path && (!caller->fndef->rel_path || strcmp(callee->fndef->rel_path, caller->fndef->rel_path) != 0)) {
        sp.callee_file = inline_path_index(callee->fndef->rel_path);
    }

    slice_t *args = call->second->value;
    linked_t *out = linked_new();
    lir_operand_t *result = call->output;
    type_t return_type = callee->fndef->return_type;
    *result_fresh = false;

    // labels of the callee are local to the clone
    for (linked_node *n = callee->operations->front; n != callee->operations->rear; n = n->succ) {
        lir_op_t *op = n->value;
        if (op->code == LIR_OPCODE_LABEL) {
            char *ident = ((lir_symbol_label_t *) op->output->value)->ident;
            table_set(sp.label_map, ident, splice_suffix(&sp, ident, "L"));
        }
    }

    // how each param gets its value
    param_mode_t *modes = calloc(info->params->count + 1, sizeof(param_mode_t));
    for (int i = 0; i < info->params->count; ++i) {
        lir_var_t *param = info->params->take[i];
        lir_operand_t *arg = args->take[i];
        if (!is_ind(param->type)) {
            modes[i] = PARAM_MOVE;
            lir_operand_t *fwd = forwardable(&sp, st, info, i, arg, call->output);
            if (fwd) {
                modes[i] = PARAM_FORWARD;
                table_set(sp.forward, param->ident, fwd);
            }
        } else if (arg_takeable(st, arg)) {
            modes[i] = PARAM_TAKE;
        } else if (info->param_ro[i] && (arg_aliasable(st, arg) || (info->no_store && arg->assert_type == LIR_OPERAND_VAR))) {
            // a callee that writes no memory reads the aggregate as it was at the call, wherever it is
            modes[i] = PARAM_ALIAS;
        } else {
            modes[i] = PARAM_COPY;
        }
    }

    // the result: a var the callee builds in is named after the result var
    ret_mode_t ret_mode = RET_NONE;
    if (result && info->rets->count > 0) {
        if (!is_ind(return_type)) {
            ret_mode = RET_SCALAR;
        } else {
            int root = -2;
            bool same = true;
            for (int i = 0; i < info->rets->count && same; ++i) {
                lir_op_t *ret = info->rets->take[i];
                if (ret->first->assert_type != LIR_OPERAND_VAR) {
                    same = false;
                    break;
                }
                int r = ret_root(&sp, ret->first->value, modes);
                if (r < 0 || (root != -2 && r != root)) {
                    same = false;
                }
                root = r;
            }
            ret_mode = same ? RET_RENAME : RET_COPY;
            if (ret_mode == RET_RENAME) {
                char *res_ident = ((lir_var_t *) result->value)->ident;
                for (int i = 0; i < info->rets->count; ++i) {
                    lir_op_t *ret = info->rets->take[i];
                    table_set(sp.var_map, ((lir_var_t *) ret->first->value)->ident, res_ident);
                }
            }
        }
    }

    // params
    for (int i = 0; i < info->params->count; ++i) {
        lir_var_t *param = info->params->take[i];
        lir_operand_t *arg = args->take[i];
        lir_operand_t *dst = clone_operand(&sp, operand_new(LIR_OPERAND_VAR, param));

        switch (modes[i]) {
            case PARAM_FORWARD:
                break;
            case PARAM_MOVE:
            case PARAM_TAKE:
            case PARAM_ALIAS:
                push_op(&sp, out, lir_op_move(dst, arg));
                break;
            case PARAM_COPY: {
                push_op(&sp, out, lir_stack_alloc(caller, param->type, dst));
                linked_t *copy = lir_memory_mov_type(sp.m, param->type, dst, arg);
                for (linked_node *n = copy->front; n != copy->rear; n = n->succ) {
                    push_op(&sp, out, n->value);
                }
                break;
            }
        }
    }

    lir_operand_t *copy_dst = NULL;
    if (ret_mode == RET_COPY) {
        copy_dst = operand_new(LIR_OPERAND_VAR, lir_operand_copy(result)->value);
        push_op(&sp, out, lir_stack_alloc(caller, return_type, copy_dst));
    }

    // body
    // the error label of a callee that never throws is dead code: it would be a path on which the result has no value
    bool dead_error = !table_exist(info->targets, callee->error_label);
    bool skipping = false;
    for (linked_node *n = callee->operations->front; n != callee->operations->rear; n = n->succ) {
        lir_op_t *op = n->value;

        if (op->code == LIR_OPCODE_LABEL) {
            char *ident = ((lir_symbol_label_t *) op->output->value)->ident;
            if (dead_error && str_equal(ident, callee->error_label)) {
                skipping = true;
            } else if (skipping && str_equal(ident, callee->end_label)) {
                skipping = false;
            }
        }
        if (skipping) {
            continue;
        }

        // a path to the end that returns no value (an error path, the end of a loop) still defines the result
        if (ret_mode != RET_NONE) {
            lir_op_t *prev = n->prev ? n->prev->value : NULL;
            bool jumps_end = op->code == LIR_OPCODE_BAL && op->output->assert_type == LIR_OPERAND_SYMBOL_LABEL &&
                             str_equal(((lir_symbol_label_t *) op->output->value)->ident, callee->end_label);
            bool valueless_return = op->code == LIR_OPCODE_RETURN && !op->first;
            if (valueless_return || (jumps_end && !(prev && prev->code == LIR_OPCODE_RETURN && prev->first))) {
                push_op(&sp, out, lir_op_nop_def(result));
            }
        }

        switch (op->code) {
            case LIR_OPCODE_FN_BEGIN:
            case LIR_OPCODE_SAFEPOINT:
            case LIR_OPCODE_FN_END:
                continue;
            case LIR_OPCODE_LABEL: {
                char *ident = ((lir_symbol_label_t *) op->output->value)->ident;
                if (str_equal(ident, callee->linkident)) {
                    continue; // the entry
                }
                break;
            }
            case LIR_OPCODE_RETURN: {
                if (!op->first || ret_mode == RET_NONE || ret_mode == RET_RENAME) {
                    continue;
                }
                if (ret_mode == RET_SCALAR) {
                    push_op(&sp, out, lir_op_move(result, clone_operand(&sp, op->first)));
                    continue;
                }
                // RET_COPY
                lir_operand_t *src = clone_operand(&sp, op->first);
                if (src->assert_type == LIR_OPERAND_SYMBOL_VAR) {
                    lir_operand_t *ref = temp_var_operand(sp.m, type_kind_new(TYPE_ANYPTR));
                    push_op(&sp, out, lir_op_lea(ref, src));
                    src = ref;
                }
                linked_t *copy = lir_memory_mov_type(sp.m, return_type, copy_dst, src);
                for (linked_node *c = copy->front; c != copy->rear; c = c->succ) {
                    push_op(&sp, out, c->value);
                }
                continue;
            }
            case LIR_OPCODE_LEA: {
                if (op->first->assert_type == LIR_OPERAND_STACK) {
                    lir_stack_t *stack = op->first->value;
                    lir_operand_t *dst = clone_operand(&sp, op->output);
                    push_op(&sp, out, agg_lea(&sp, stack->agg->type, dst, stack->agg));
                    continue;
                }
                break;
            }
            default:
                break;
        }

        linked_push(out, new_op_like(&sp, op));
    }

    // the result is an aggregate the clone made: a copy, or the callee's own storage renamed
    *result_fresh = ret_mode == RET_COPY || ret_mode == RET_RENAME;

    free(modes);
    return out;
}

// ---------------------------------------------------------------------------------------------------------------
// driver
// ---------------------------------------------------------------------------------------------------------------

static int closure_agg_bytes(closure_t *c) {
    int total = 0;
    if (c->stack_aggs) {
        for (int i = 0; i < c->stack_aggs->count; ++i) {
            stack_agg_t *agg = c->stack_aggs->take[i];
            total += (int) agg->type.storage_size;
        }
    }
    return total;
}

// a call that stays a call; one of a #inline always fn is an error
static void site_no(closure_t *caller, closure_t *callee, lir_op_t *call, char *target, const char *why) {
    if (callee->fndef->inline_kind == AST_INLINE_ALWAYS) {
        module_t *m = caller->module;
        if (caller->fndef->rel_path) {
            m->rel_path = caller->fndef->rel_path;
        }
        dump_errorf(m, CT_STAGE_LINEAR, call->line, lir_col(call->column), "cannot inline the call of #inline always fn '%s': %s",
                    callee->fndef->fn_name ? callee->fndef->fn_name : target, why);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// call site scoring, after Go's inline heuristics (cmd/compile/internal/inline/inlheur, GOEXPERIMENT=newinliner)
//
// A callee may be up to twice the threshold (inlheur.BudgetExpansion), and a call site of it is inlined when its
// score, the callee's net cost moved by the adjustments below, is at most the threshold (inlineCostOK). Each
// adjustment applies once per site, a "must" one in place of its "may" one (adjustScore). The values are Go's,
// scaled from its budget of 80 to the threshold of the caller's mode.
//
// Not carried over, as nothing here would gain from them: the interface and indirect call adjustments (no pass
// turns a call through an interface or a fn value into a direct one), and initFuncAdj (globals are evaluated
// while compiling, there is no init function).
// ---------------------------------------------------------------------------------------------------------------

#define HEUR_BUDGET 80 // inlineMaxBudget, the scale of the values below

// the adjustments, a bit each in the mask of a site
enum {
    ADJ_PANIC_PATH, // panicPathAdj
    ADJ_IN_LOOP, // inLoopAdj
    ADJ_CONST_TO_IF, // passConstToIfAdj
    ADJ_CONST_TO_NESTED_IF, // passConstToNestedIfAdj
    ADJ_RETURN_CONST_TO_IF, // returnFeedsConstToIfAdj
};

static const int heur_adj[] = {40, -5, -20, -15, -15}; // Go's values, by the adjustment

#define PARAM_FEEDS_IF 1 // ParamFeedsIfOrSwitch: a branch every run of the callee takes folds if the param is constant
#define PARAM_MAY_FEED_IF 2 // ParamMayFeedIfOrSwitch: a branch some runs take does

// Go's value of the adjustment, scaled to the threshold and rounded half away from zero
static int heur_value(int adj, int threshold) {
    int v = heur_adj[adj] * threshold;
    return v >= 0 ? (v + HEUR_BUDGET / 2) / HEUR_BUDGET : -((-v + HEUR_BUDGET / 2) / HEUR_BUDGET);
}

// adjustScore: an adjustment counts once per site, a "must" one replaces its "may" one
static void heur_apply(int adj, int threshold, int *score, int *mask) {
    if (adj == ADJ_CONST_TO_IF && (*mask & (1 << ADJ_CONST_TO_NESTED_IF))) {
        *score -= heur_value(ADJ_CONST_TO_NESTED_IF, threshold);
        *mask &= ~(1 << ADJ_CONST_TO_NESTED_IF);
    } else if (adj == ADJ_CONST_TO_NESTED_IF && (*mask & (1 << ADJ_CONST_TO_IF))) {
        return;
    }
    if (!(*mask & (1 << adj))) {
        *score += heur_value(adj, threshold);
        *mask |= 1 << adj;
    }
}

// the kinds Go's heuristics look at: a scalar or a pointer (IsScalar || HasNil), no float
static bool heur_scalar(type_kind k) {
    return is_integer_or_anyptr(k) || k == TYPE_BOOL || k == TYPE_PTR || k == TYPE_REF;
}

typedef enum {
    DISP_NOINFO,
    DISP_LITERALS,
    DISP_SIMPLE,
} disp_t;

static disp_t disp_combine(disp_t a, disp_t b) {
    if (a == DISP_NOINFO || b == DISP_NOINFO) {
        return DISP_NOINFO;
    }
    return a == DISP_LITERALS && b == DISP_LITERALS ? DISP_LITERALS : DISP_SIMPLE;
}

/**
 * ShouldFoldIfNameConstant: whether o is made of the var `name`, constants and integer or bool operators only, so
 * that it folds to a constant if `name` is one. Through vars one op defines (defs: ident -> count, def_op: ident ->
 * op); no float, no shift or division (their range or traps), no memory.
 */
static disp_t heur_classify(lir_operand_t *o, char *name, table_t *defs, table_t *def_op, int depth, bool *seen) {
    if (o->assert_type == LIR_OPERAND_IMM) {
        return heur_scalar(((lir_imm_t *) o->value)->kind) ? DISP_LITERALS : DISP_NOINFO;
    }
    if (o->assert_type != LIR_OPERAND_VAR) {
        return DISP_NOINFO;
    }
    lir_var_t *v = o->value;
    if (str_equal(v->ident, name)) {
        *seen = true;
        return DISP_SIMPLE;
    }
    if (depth > 8 || table_count(defs, v->ident) != 1) {
        return DISP_NOINFO;
    }
    if (!heur_scalar(v->type.kind)) {
        return DISP_NOINFO;
    }
    lir_op_t *def = table_get(def_op, v->ident);
    switch (def->code) {
        case LIR_OPCODE_MOVE:
        case LIR_OPCODE_UEXT:
        case LIR_OPCODE_SEXT:
        case LIR_OPCODE_TRUNC:
        case LIR_OPCODE_NOT:
        case LIR_OPCODE_NEG:
            return heur_classify(def->first, name, defs, def_op, depth + 1, seen);
        case LIR_OPCODE_ADD:
        case LIR_OPCODE_SUB:
        case LIR_OPCODE_MUL:
        case LIR_OPCODE_AND:
        case LIR_OPCODE_OR:
        case LIR_OPCODE_XOR:
        case LIR_OPCODE_SEE:
        case LIR_OPCODE_SNE:
        case LIR_OPCODE_SLT:
        case LIR_OPCODE_SLE:
        case LIR_OPCODE_SGT:
        case LIR_OPCODE_SGE:
        case LIR_OPCODE_USLT:
        case LIR_OPCODE_USLE:
        case LIR_OPCODE_USGT:
        case LIR_OPCODE_USGE:
            return disp_combine(heur_classify(def->first, name, defs, def_op, depth + 1, seen),
                                heur_classify(def->second, name, defs, def_op, depth + 1, seen));
        default:
            return DISP_NOINFO;
    }
}

// the branch folds away when `name` is a constant
static bool heur_branch_folds(lir_op_t *op, char *name, table_t *defs, table_t *def_op) {
    if (!lir_op_branch_cmp(op)) {
        return false;
    }
    bool seen = false;
    disp_t d = disp_combine(heur_classify(op->first, name, defs, def_op, 0, &seen),
                            heur_classify(op->second, name, defs, def_op, 0, &seen));
    return d == DISP_SIMPLE && seen;
}

static callee_info_t *node_info(graph_t *g, int idx);

static const char *heur_exit_symbols[] = {"rt_panic", RT_CALL_THROW_INDEX_OUT_ERROR, "exit", "_exit", "abort", NULL};

// a call that does not return: os.Exit and runtime.throw in Go, here the runtime's panics, exit, and a closure
// that goes straight into one of them
static bool heur_exit_call(graph_t *g, lir_op_t *op) {
    if ((op->code != LIR_OPCODE_CALL && op->code != LIR_OPCODE_RT_CALL) || op->first->assert_type != LIR_OPERAND_SYMBOL_LABEL) {
        return false;
    }
    char *ident = ((lir_symbol_label_t *) op->first->value)->ident;
    for (int i = 0; heur_exit_symbols[i]; ++i) {
        if (strcmp(ident, heur_exit_symbols[i]) == 0) {
            return true;
        }
    }
    int idx = graph_find(g, ident);
    callee_info_t *info = idx >= 0 ? node_info(g, idx) : NULL;
    return info && info->never_returns; // FuncPropNeverReturns
}

// the ops from `from` on, up to a label or a branch, reach a call that does not return
static bool heur_straight_to_exit(graph_t *g, lir_op_t **ops, int n, int from) {
    for (int i = from; i < n; ++i) {
        lir_op_t *op = ops[i];
        if (op->code == LIR_OPCODE_LABEL || lir_op_branch(op) || op->code == LIR_OPCODE_RETURN) {
            return false;
        }
        if (heur_exit_call(g, op)) {
            return true;
        }
    }
    return false;
}

// the constant an operand is: an immediate, or a var one move of an immediate defines
static bool heur_const(lir_operand_t *o, table_t *defs, table_t *def_op, int64_t *value) {
    if (o->assert_type == LIR_OPERAND_VAR) {
        char *ident = ((lir_var_t *) o->value)->ident;
        if (table_count(defs, ident) != 1) {
            return false;
        }
        lir_op_t *def = table_get(def_op, ident);
        if (def->code != LIR_OPCODE_MOVE) {
            return false;
        }
        o = def->first;
    }
    if (o->assert_type != LIR_OPERAND_IMM) {
        return false;
    }
    lir_imm_t *imm = o->value;
    if (imm->kind == TYPE_BOOL) {
        *value = imm->bool_value;
        return true;
    }
    if (!heur_scalar(imm->kind)) {
        return false;
    }
    *value = imm->int_value;
    return true;
}

/**
 * The properties of a callee Go's heuristics look at: what its params feed (analyze_func_params.go), whether it
 * returns at all (analyze_func_flags.go) and whether it always returns the same constant
 * (analyze_func_returns.go).
 */
static void heur_callee(graph_t *g, closure_t *c, callee_info_t *info) {
    int n;
    lir_op_t **ops = lir_op_array(c->operations, &n);
    table_t *def_op = info->def_op;

    // FuncPropNeverReturns: the body goes straight into a call that does not return
    for (int i = 0; i < n; ++i) {
        if (ops[i]->code == LIR_OPCODE_FN_BEGIN) {
            info->never_returns = heur_straight_to_exit(g, ops, n, i + 1);
            break;
        }
    }

    // ResultAlwaysSameConstant
    if (info->rets->count > 0) {
        bool same = true;
        int64_t first = 0;
        for (int i = 0; i < info->rets->count; ++i) {
            lir_op_t *ret = info->rets->take[i];
            int64_t v;
            if (!heur_const(ret->first, info->defs, def_op, &v) || (i > 0 && v != first)) {
                same = false;
                break;
            }
            first = v;
        }
        info->ret_const = same;
    }

    bool any = false;
    for (int i = 0; i < info->params->count; ++i) {
        lir_var_t *p = info->params->take[i];
        // a scalar the callee never assigns (paramsAnalyzer: IsScalar or HasNil, not Reassigned)
        if (info->param_fwd[i] && heur_scalar(p->type.kind)) {
            any = true;
        }
    }
    if (!any) {
        free(ops);
        return;
    }
    info->param_flags = calloc(info->params->count + 1, sizeof(uint8_t));

    // condLevelTracker: a branch is conditional inside a loop, or between a forward jump and its label; a jump
    // to the end or the error label (a return) does not make the code after it conditional
    table_t *label_pos = table_new();
    for (int i = 0; i < n; ++i) {
        if (ops[i]->code == LIR_OPCODE_LABEL) {
            table_set(label_pos, ((lir_symbol_label_t *) ops[i]->output->value)->ident, (void *) (intptr_t) (i + 1));
        }
    }
    bool *loops = lir_loop_spans(ops, NULL, n);
    table_t *pending = table_new();
    int open = 0;
    for (int i = 0; i < n; ++i) {
        lir_op_t *op = ops[i];
        if (op->code == LIR_OPCODE_LABEL) {
            char *ident = ((lir_symbol_label_t *) op->output->value)->ident;
            open -= table_count(pending, ident);
            table_set(pending, ident, (void *) 0);
            continue;
        }
        bool cond = open > 0 || loops[i];
        if (lir_op_branch_cmp(op)) {
            for (int k = 0; k < info->params->count; ++k) {
                lir_var_t *p = info->params->take[k];
                if (info->param_fwd[k] && heur_branch_folds(op, p->ident, info->defs, def_op)) {
                    info->param_flags[k] |= cond ? PARAM_MAY_FEED_IF : PARAM_FEEDS_IF;
                }
            }
        } else if (op->code == LIR_OPCODE_CALL && !op->raw_call && op->first->assert_type == LIR_OPERAND_SYMBOL_LABEL) {
            // deriveFlagsFromCallee: a param passed on as it is to a callee whose param feeds a branch (Go has no
            // props of the fn it analyzes, a call to itself gives none)
            int idx = graph_find(g, ((lir_symbol_label_t *) op->first->value)->ident);
            callee_info_t *inner = idx >= 0 && g->nodes[idx].c != c ? node_info(g, idx) : NULL;
            slice_t *args = op->second->value;
            if (inner && inner->param_flags) {
                for (int a = 0; a < args->count; ++a) {
                    lir_operand_t *arg = args->take[a];
                    uint8_t pf = inner->param_flags[a];
                    if (!pf || arg->assert_type != LIR_OPERAND_VAR) {
                        continue;
                    }
                    char *ident = ((lir_var_t *) arg->value)->ident;
                    if (table_count(info->defs, ident) == 1) {
                        lir_op_t *def = table_get(def_op, ident);
                        if (def && def->code == LIR_OPCODE_MOVE && def->first->assert_type == LIR_OPERAND_VAR) {
                            ident = ((lir_var_t *) def->first->value)->ident;
                        }
                    }
                    for (int k = 0; k < info->params->count; ++k) {
                        lir_var_t *p = info->params->take[k];
                        if (!info->param_fwd[k] || !str_equal(p->ident, ident)) {
                            continue;
                        }
                        if ((pf & PARAM_FEEDS_IF) && !cond) {
                            info->param_flags[k] |= PARAM_FEEDS_IF;
                        } else {
                            info->param_flags[k] |= PARAM_MAY_FEED_IF;
                        }
                    }
                }
            }
        }
        if (lir_op_branch(op) && op->output && op->output->assert_type == LIR_OPERAND_SYMBOL_LABEL) {
            char *target = ((lir_symbol_label_t *) op->output->value)->ident;
            int at = (int) (intptr_t) table_get(label_pos, target) - 1;
            if (at > i && !str_equal(target, c->end_label) && !(c->error_label && str_equal(target, c->error_label))) {
                table_set(pending, target, (void *) (intptr_t) (table_count(pending, target) + 1));
                open++;
            }
        }
    }
    free(loops);
    free(ops);
}

/**
 * computeCallSiteScore: the net cost of inlining the call at ops[pos] of the caller, moved by the adjustments of
 * the call site.
 */
static int heur_score(graph_t *g, closure_t *caller, lir_op_t **ops, int n, int pos, bool in_loop, table_t *defs,
                      table_t *def_op, callee_info_t *info, int base, int threshold) {
    int score = base;
    int mask = 0;
    lir_op_t *call = ops[pos];
    // CallSiteOnPanicPath (Go leaves main.main out, to not annoy its users)
    if (!str_equal(caller->fndef->symbol_name ? caller->fndef->symbol_name : "", "main.main") &&
        heur_straight_to_exit(g, ops, n, pos + 1)) {
        heur_apply(ADJ_PANIC_PATH, threshold, &score, &mask);
    }
    if (in_loop) {
        heur_apply(ADJ_IN_LOOP, threshold, &score, &mask);
    }
    slice_t *args = call->second->value;
    if (info->param_flags) {
        for (int i = 0; i < args->count; ++i) {
            int64_t v;
            uint8_t pf = info->param_flags[i];
            if (!pf || !heur_const(args->take[i], defs, def_op, &v)) {
                continue;
            }
            if (pf & PARAM_MAY_FEED_IF) {
                heur_apply(ADJ_CONST_TO_NESTED_IF, threshold, &score, &mask);
            }
            if (pf & PARAM_FEEDS_IF) {
                heur_apply(ADJ_CONST_TO_IF, threshold, &score, &mask);
            }
        }
    }
    // rescoreBasedOnCallResultUses: a result that is always the same constant and feeds a branch
    if (info->ret_const && call->output && call->output->assert_type == LIR_OPERAND_VAR &&
        table_count(defs, ((lir_var_t *) call->output->value)->ident) == 1) {
        char *r = ((lir_var_t *) call->output->value)->ident;
        for (int i = pos + 1; i < n; ++i) {
            if (heur_branch_folds(ops[i], r, defs, def_op)) {
                heur_apply(ADJ_RETURN_CONST_TO_IF, threshold, &score, &mask);
                break;
            }
        }
    }
    return score;
}

// the info of a closure that has done its own inlining, NULL before that
static callee_info_t *node_info(graph_t *g, int idx) {
    inode_t *node = &g->nodes[idx];
    if (!node->info && node->done) {
        // set before heur_callee: a call back into this closure finds the info as it is so far
        node->info = callee_analyze(node->c);
        if (!node->info->reject) {
            heur_callee(g, node->c, node->info);
        }
    }
    return node->info;
}

static int call_credit(callee_info_t *info, slice_t *args, type_t return_type, bool has_result) {
    int credit = 6 + 2 * args->count;
    for (int i = 0; i < info->params->count; ++i) {
        lir_var_t *p = info->params->take[i];
        if (is_ind(p->type)) {
            credit += 2 * (int) ((p->type.storage_size + 7) / 8);
        }
    }
    if (has_result && is_ind(return_type)) {
        credit += 2 * (int) ((return_type.storage_size + 7) / 8);
    }
    return credit;
}

// ---------------------------------------------------------------------------------------------------------------
// folding the branches of inlined code that constants decide
//
// An argument that is a constant leaves a compare of constants in the inlined callee, BEE IMM[false], IMM[true]:
// the branch goes away when it is not taken and becomes a jump when it is, and the code no path reaches then goes.
// This is what passConstToIfAdj above counts on. Only branches to a label of the inliner are folded, and only while
// a path still gets through each inlined body: when the constants make one an endless loop, the caller keeps its
// branches, or its code after the body would become unreachable, and with it the missing return cfg reports there
// and the end of the fn, where native puts the safepoint stubs.
// ---------------------------------------------------------------------------------------------------------------

// the label a LABEL, a jump or a branch names
static char *op_label(lir_op_t *op) {
    return ((lir_symbol_label_t *) op->output->value)->ident;
}

// `<ident>.L<site>`: a label the inliner made (splice_suffix); linear names its labels `<ident>_<n>`
static bool clone_label(const char *ident) {
    size_t n = strlen(ident);
    size_t i = n;
    while (i > 0 && ident[i - 1] >= '0' && ident[i - 1] <= '9') {
        i--;
    }
    return i < n && i >= 2 && ident[i - 1] == 'L' && ident[i - 2] == '.';
}

// the ops a path from the entry reaches, as cfg_build links them: on past each op but a jump, and to the label of
// each branch; at gives the index of each label, plus one
static bool *reached_ops(lir_op_t **ops, int n, bool *dead, table_t *at) {
    bool *seen = calloc(n + 1, sizeof(bool));
    int *todo = malloc((n + 1) * sizeof(int));
    int top = 0;
    todo[top++] = 0;
    while (top > 0) {
        for (int i = todo[--top]; i < n && !seen[i]; ++i) {
            seen[i] = true;
            if (dead[i] || !lir_op_branch(ops[i])) {
                continue;
            }
            int to = (int) (intptr_t) table_get(at, op_label(ops[i])) - 1;
            assert(to >= 0);
            if (!seen[to]) {
                todo[top++] = to;
            }
            if (ops[i]->code == LIR_OPCODE_BAL) {
                break;
            }
        }
    }
    free(todo);
    return seen;
}

// the value an integer or bool of kind holds: cut to its size, then sign or zero extended
static bool fold_normalize(type_kind kind, int64_t v, int64_t *out) {
    if (kind == TYPE_BOOL) {
        *out = v != 0;
        return true;
    }
    if (!is_integer(kind)) {
        return false;
    }
    int64_t size = type_kind_sizeof(kind);
    if (size < 8) {
        int bits = (int) size * 8;
        uint64_t mask = (1ULL << bits) - 1;
        uint64_t u = (uint64_t) v & mask;
        if (is_signed(kind) && (u >> (bits - 1))) {
            u |= ~mask;
        }
        v = (int64_t) u;
    }
    *out = v;
    return true;
}

// the value of an integer or bool operand: an immediate, or a var in consts
static bool fold_value(table_t *consts, lir_operand_t *o, int64_t *out) {
    if (!o) {
        return false;
    }
    if (o->assert_type == LIR_OPERAND_IMM) {
        lir_imm_t *imm = o->value;
        if (imm->kind == TYPE_BOOL) {
            *out = imm->bool_value;
            return true;
        }
        return fold_normalize(imm->kind, imm->int_value, out);
    }
    if (o->assert_type == LIR_OPERAND_VAR && table_exist(consts, ((lir_var_t *) o->value)->ident)) {
        *out = *(int64_t *) table_get(consts, ((lir_var_t *) o->value)->ident);
        return true;
    }
    return false;
}

// a and b as the compare code compares them; false when code is not a compare
static bool fold_compare(lir_opcode_t code, int64_t a, int64_t b, bool *out) {
    uint64_t ua = (uint64_t) a, ub = (uint64_t) b;
    switch (code) {
        case LIR_OPCODE_SEE:
        case LIR_OPCODE_BEE:
            *out = a == b;
            return true;
        case LIR_OPCODE_SNE:
        case LIR_OPCODE_BNE:
            *out = a != b;
            return true;
        case LIR_OPCODE_SLT:
        case LIR_OPCODE_BLT:
            *out = a < b;
            return true;
        case LIR_OPCODE_SLE:
        case LIR_OPCODE_BLE:
            *out = a <= b;
            return true;
        case LIR_OPCODE_SGT:
        case LIR_OPCODE_BGT:
            *out = a > b;
            return true;
        case LIR_OPCODE_SGE:
        case LIR_OPCODE_BGE:
            *out = a >= b;
            return true;
        case LIR_OPCODE_USLT:
        case LIR_OPCODE_BULT:
            *out = ua < ub;
            return true;
        case LIR_OPCODE_USLE:
        case LIR_OPCODE_BULE:
            *out = ua <= ub;
            return true;
        case LIR_OPCODE_USGT:
        case LIR_OPCODE_BUGT:
            *out = ua > ub;
            return true;
        case LIR_OPCODE_USGE:
        case LIR_OPCODE_BUGE:
            *out = ua >= ub;
            return true;
        default:
            return false;
    }
}

// the value op makes from constant operands; integer and bool ops that cannot trap only
static bool fold_op(table_t *consts, lir_op_t *op, int64_t *out) {
    type_kind kind = ((lir_var_t *) op->output->value)->type.kind;
    if (kind != TYPE_BOOL && !is_integer(kind)) {
        return false;
    }
    int64_t a, b;
    bool cmp;
    switch (op->code) {
        case LIR_OPCODE_MOVE:
        case LIR_OPCODE_UEXT:
        case LIR_OPCODE_SEXT:
        case LIR_OPCODE_TRUNC: {
            if (!fold_value(consts, op->first, &a)) {
                return false;
            }
            type_kind from = op->first->assert_type == LIR_OPERAND_IMM ? ((lir_imm_t *) op->first->value)->kind
                                                                       : ((lir_var_t *) op->first->value)->type.kind;
            if (op->code == LIR_OPCODE_MOVE && from != kind && !(is_integer(from) && is_integer(kind))) {
                return false;
            }
            if (op->code == LIR_OPCODE_UEXT && is_integer(from) && type_kind_sizeof(from) < 8) {
                a &= (int64_t) ((1ULL << (type_kind_sizeof(from) * 8)) - 1);
            }
            return fold_normalize(kind, a, out);
        }
        case LIR_OPCODE_NOT:
            if (!fold_value(consts, op->first, &a)) {
                return false;
            }
            return fold_normalize(kind, kind == TYPE_BOOL ? !a : ~a, out);
        case LIR_OPCODE_NEG:
            if (kind == TYPE_BOOL || !fold_value(consts, op->first, &a)) {
                return false;
            }
            return fold_normalize(kind, (int64_t) (0 - (uint64_t) a), out);
        default:
            break;
    }
    if (!fold_value(consts, op->first, &a) || !fold_value(consts, op->second, &b)) {
        return false;
    }
    if (fold_compare(op->code, a, b, &cmp)) {
        return kind == TYPE_BOOL && fold_normalize(kind, cmp, out);
    }
    if (kind == TYPE_BOOL) {
        return false;
    }
    uint64_t ua = (uint64_t) a, ub = (uint64_t) b;
    switch (op->code) {
        case LIR_OPCODE_ADD:
            return fold_normalize(kind, (int64_t) (ua + ub), out);
        case LIR_OPCODE_SUB:
            return fold_normalize(kind, (int64_t) (ua - ub), out);
        case LIR_OPCODE_MUL:
            return fold_normalize(kind, (int64_t) (ua * ub), out);
        case LIR_OPCODE_AND:
            return fold_normalize(kind, a & b, out);
        case LIR_OPCODE_OR:
            return fold_normalize(kind, a | b, out);
        case LIR_OPCODE_XOR:
            return fold_normalize(kind, a ^ b, out);
        default:
            return false; // shifts and divisions: their range and traps differ by target
    }
}

/**
 * Folds the compare branches to a label of the inliner whose operands are constants: immediates, and vars one
 * reached op makes from constants. A branch not taken is marked dead, a taken one becomes a jump. True when it folded
 * one.
 */
static bool fold_round(closure_t *c, lir_op_t **ops, int n, bool *dead, bool *reached) {
    // the defs of each var a path reaches: the params, and every op that writes it
    table_t *defs = table_new();
    for (int i = 0; i < n; ++i) {
        lir_op_t *op = ops[i];
        if (!reached[i] || dead[i]) {
            continue;
        }
        if (op->code == LIR_OPCODE_FN_BEGIN) {
            slice_t *params = op->output->value;
            for (int k = 0; k < params->count; ++k) {
                table_incr(defs, ((lir_var_t *) params->take[k])->ident);
            }
        } else if (op->output && op->output->assert_type == LIR_OPERAND_VAR) {
            table_incr(defs, ((lir_var_t *) op->output->value)->ident);
        }
    }

    // the vars one reached op makes from constants, and that no address reaches
    table_t *consts = table_new();
    bool grew;
    do {
        grew = false;
        for (int i = 0; i < n; ++i) {
            lir_op_t *op = ops[i];
            if (!reached[i] || dead[i] || !op->output || op->output->assert_type != LIR_OPERAND_VAR) {
                continue;
            }
            lir_var_t *v = op->output->value;
            if (table_exist(consts, v->ident) || table_count(defs, v->ident) != 1 ||
                table_exist(c->stack_pins, v->old)) {
                continue;
            }
            int64_t value;
            if (!fold_op(consts, op, &value)) {
                continue;
            }
            int64_t *slot = NEW(int64_t);
            *slot = value;
            table_set(consts, v->ident, slot);
            grew = true;
        }
    } while (grew);

    bool folded = false;
    for (int i = 0; i < n; ++i) {
        lir_op_t *op = ops[i];
        int64_t a, b;
        bool taken;
        if (!reached[i] || dead[i] || !lir_op_branch_cmp(op) || !clone_label(op_label(op)) ||
            !fold_value(consts, op->first, &a) || !fold_value(consts, op->second, &b)) {
            continue;
        }
        fold_compare(op->code, a, b, &taken);
        if (taken) {
            ops[i] = lir_op_bal(op->output);
        } else {
            dead[i] = true;
        }
        folded = true;
    }
    table_free(defs);
    table_free(consts);
    return folded;
}

/**
 * After the inlining of c, ends holding the index of the last op of each inlined body: folds until no branch folds,
 * as a branch folded away can leave another one with constant operands when the code it cut off defined a var twice.
 * The folds stay when a path still reaches the end of each inlined body it reached before, so the code of the caller
 * a path reaches is the same; the code no path reaches then goes, as cfg_pruning would drop it.
 */
static void fold_inlined(closure_t *c, slice_t *ends) {
    int n;
    lir_op_t **ops = lir_op_array(c->operations, &n);
    bool *dead = calloc(n + 1, sizeof(bool));
    table_t *at = table_new();
    for (int i = 0; i < n; ++i) {
        if (ops[i]->code == LIR_OPCODE_LABEL) {
            table_set(at, op_label(ops[i]), (void *) (intptr_t) (i + 1));
        }
    }

    bool *before = reached_ops(ops, n, dead, at);
    bool *after = before;
    bool folded = false;
    while (fold_round(c, ops, n, dead, after)) {
        folded = true;
        if (after != before) {
            free(after);
        }
        after = reached_ops(ops, n, dead, at);
    }

    bool kept = true;
    for (int i = 0; i < ends->count && kept; ++i) {
        int e = (int) (intptr_t) ends->take[i];
        kept = !before[e] || after[e];
    }
    if (folded && kept) {
        linked_t *out = linked_new();
        for (int i = 0; i < n; ++i) {
            if (!dead[i] && after[i]) {
                linked_push(out, ops[i]);
            }
        }
        c->operations = out;
    }

    if (after != before) {
        free(after);
    }
    free(before);
    table_free(at);
    free(dead);
    free(ops);
}

static void inline_closure(graph_t *g, inode_t *node) {
    closure_t *caller = node->c;
    if (caller->fndef->is_asm) {
        return; // its calls are machine calls the asm makes itself
    }

    caller_state_t st = {0};
    st.c = caller;
    st.counts = caller_count(caller);
    st.fresh = table_new();

    linked_t *out = linked_new();
    int64_t original_ops = caller->operations->count;
    int64_t limit = original_ops * INLINE_GROWTH_FACTOR;
    if (limit < INLINE_MIN_CALLER_OPS) {
        limit = INLINE_MIN_CALLER_OPS;
    }
    int64_t ops = original_ops;
    int inlined = 0;
    bool caller_x = caller->fndef->is_x;
    int threshold = caller_x ? INLINE_THRESHOLD_X : INLINE_THRESHOLD_N;
    int frame_added = 0;
    int pos = -1;
    int nops = 0;
    slice_t *ends = slice_new(); // the index of the last op of each inlined body
    lir_op_t **cops = lir_op_array(caller->operations, &nops);
    bool *marks = lir_loop_spans(cops, NULL, nops);

    for (linked_node *n = caller->operations->front; n != caller->operations->rear; n = n->succ) {
        lir_op_t *op = n->value;
        pos++;
        st.in_loop = marks[pos];

        if (op->code == LIR_OPCODE_CALL && !op->raw_call && op->first->assert_type == LIR_OPERAND_SYMBOL_LABEL) {
            char *target = ((lir_symbol_label_t *) op->first->value)->ident;
            int idx = graph_find(g, target);
            do {
                if (idx < 0) {
                    break; // not a closure of this build
                }
                inode_t *callee_node = &g->nodes[idx];
                closure_t *callee = callee_node->c;
                if (callee_node->recursive || callee == caller) {
                    site_no(caller, callee, op, target, "recursive");
                    break;
                }
                if (callee->fndef->inline_kind == AST_INLINE_NEVER) {
                    break;
                }
                // a callee that is not recursive comes before its callers: it is done
                callee_info_t *info = node_info(g, idx);
                if (info->reject) {
                    site_no(caller, callee, op, target, info->reject);
                    break;
                }

                // infer matched the args to the params: an aggregate goes in as a var holding its address
                slice_t *args = op->second->value;
                assert(args->count == info->params->count);

                // a symbol the callee reaches must be reachable from here
                bool reachable = true;
                if (callee->module != caller->module) {
                    slice_t *syms = slice_new();
                    for (linked_node *cn = callee->operations->front; cn != callee->operations->rear; cn = cn->succ) {
                        lir_op_t *cop = cn->value;
                        collect_symbol_operands(cop->first, syms);
                        collect_symbol_operands(cop->second, syms);
                        collect_symbol_operands(cop->addend, syms);
                        if (cop->code != LIR_OPCODE_LABEL) {
                            collect_symbol_operands(cop->output, syms);
                        }
                    }
                    for (int i = 0; i < syms->count && reachable; ++i) {
                        lir_operand_t *so = syms->take[i];
                        if (so->assert_type == LIR_OPERAND_SYMBOL_LABEL) {
                            char *id = ((lir_symbol_label_t *) so->value)->ident;
                            if (table_exist(info->labels, id)) {
                                continue;
                            }
                        }
                        reachable = symbol_reachable(caller->module, callee->module, so);
                    }
                }
                if (!reachable) {
                    site_no(caller, callee, op, target, "module-local symbol");
                    break;
                }

                int credit = call_credit(info, args, callee->fndef->return_type, op->output != NULL);
                int cost = info->cost;
                bool force = callee->fndef->inline_kind == AST_INLINE_ALWAYS;
                // Go's scoring: a callee up to twice the threshold, inlined where the score of the site is within it
                if (!force && (cost - credit > 2 * threshold ||
                               heur_score(g, caller, cops, nops, pos, st.in_loop, st.counts->defs, st.counts->def_op,
                                          info, cost - credit, threshold) > threshold)) {
                    site_no(caller, callee, op, target, "too big");
                    break;
                }
                int callee_frame = caller_x ? 0 : closure_agg_bytes(callee);
                if (!force && !caller_x &&
                    (callee_frame > INLINE_N_CALLEE_FRAME || frame_added + callee_frame > INLINE_N_CALLER_FRAME)) {
                    site_no(caller, callee, op, target, "frame too big");
                    break;
                }
                if (!force && ops + cost > limit) {
                    site_no(caller, callee, op, target, "caller too big");
                    break;
                }

                bool fresh = false;
                linked_t *body = splice_call(caller, callee, info, op, &st, &fresh);
                frame_added += callee_frame;
                // the poll of a .n callee is at its entry; inside a loop of the caller that is a poll per round
                if (!caller_x && !callee->fndef->is_x && st.in_loop) {
                    linked_push(out, lir_op_safepoint());
                }
                for (linked_node *bn = body->front; bn != body->rear; bn = bn->succ) {
                    linked_push(out, bn->value);
                }
                ops += body->count;
                inlined++;
                if (body->count > 0) {
                    slice_push(ends, (void *) (intptr_t) (out->count - 1));
                }
                if (fresh && op->output && op->output->assert_type == LIR_OPERAND_VAR) {
                    table_set(st.fresh, ((lir_var_t *) op->output->value)->ident, (void *) (intptr_t) (st.epoch + 1));
                }
                goto next;
            } while (0);
        }

        linked_push(out, op);
        if (op->code == LIR_OPCODE_LABEL || lir_op_branch(op) || op->code == LIR_OPCODE_RETURN) {
            st.epoch++;
        }
        if (op->code == LIR_OPCODE_CALL && op->output && op->output->assert_type == LIR_OPERAND_VAR &&
            is_ind(((lir_var_t *) op->output->value)->type)) {
            table_set(st.fresh, ((lir_var_t *) op->output->value)->ident, (void *) (intptr_t) (st.epoch + 1));
        }
    next:;
    }

    if (inlined > 0) {
        caller->operations = out;
        fold_inlined(caller, ends);
    }
    slice_free(ends);
    free(marks);
    free(cops);
}

void inline_modules(slice_t *modules) {
    graph_t g = {0};
    int count = 0;
    for (int i = 0; i < modules->count; ++i) {
        module_t *m = modules->take[i];
        count += m->closures->count;
    }
    if (count == 0) {
        return;
    }

    g.nodes = calloc(count, sizeof(inode_t));
    g.count = count;
    g.index = table_new();
    g.stack = slice_new();
    g.order = slice_new();

    int k = 0;
    for (int i = 0; i < modules->count; ++i) {
        module_t *m = modules->take[i];
        for (int j = 0; j < m->closures->count; ++j) {
            closure_t *c = m->closures->take[j];
            g.nodes[k].c = c;
            g.nodes[k].edges = slice_new();
            table_set(g.index, c->linkident, (void *) (intptr_t) (k + 1));
            k++;
        }
    }

    for (int i = 0; i < g.count; ++i) {
        closure_t *c = g.nodes[i].c;
        LINKED_FOR(c->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op->code == LIR_OPCODE_CALL && !op->raw_call && op->first->assert_type == LIR_OPERAND_SYMBOL_LABEL) {
                int idx = graph_find(&g, ((lir_symbol_label_t *) op->first->value)->ident);
                if (idx >= 0) {
                    slice_push(g.nodes[i].edges, (void *) (intptr_t) idx);
                }
            }
        }
    }

    for (int i = 0; i < g.count; ++i) {
        if (!g.nodes[i].visited) {
            tarjan(&g, i);
        }
    }

    // callee first
    for (int i = 0; i < g.order->count; ++i) {
        int v = (int) (intptr_t) g.order->take[i];
        inline_closure(&g, &g.nodes[v]);
        // the aggregates the closure keeps are scalars from here on, also in the clones of it
        agg_opt(g.nodes[v].c);
        g.nodes[v].done = true;
    }
}
