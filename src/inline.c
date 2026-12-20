#include "inline.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/agg_opt.h"
#include "src/build/config.h"
#include "src/error.h"
#include "src/lir.h"
#include "utils/custom_links.h"
#include "src/module.h"
#include "src/symbol/symbol.h"
#include "utils/linked.h"
#include "utils/table.h"

/**
 * Unit of the cost model: one arm64 instruction (docs/inline_design.md 4.4).
 */
#define INLINE_THRESHOLD_X 60
#define INLINE_MIN_CALLER_OPS 2000
#define INLINE_GROWTH_FACTOR 8

#define INLINE_THRESHOLD_N 30
#define INLINE_N_CALLEE_FRAME 256 // .n callee: bytes of stack aggregates it may bring along
#define INLINE_N_CALLER_FRAME 1024 // .n caller: bytes of stack aggregates all inlined callees may add together

static int inline_threshold_x = INLINE_THRESHOLD_X;
static int inline_threshold_n = INLINE_THRESHOLD_N;
static int64_t inline_site_count = 0;
static int64_t inline_limit = -1; // NAX_INLINE_LIMIT=<n>: only the first n calls are inlined, to bisect a miscompile

// ---------------------------------------------------------------------------------------------------------------
// callee analysis
// ---------------------------------------------------------------------------------------------------------------

typedef struct {
    const char *reject; // why the closure cannot be cloned into another one, NULL when it can
    lir_op_t *fn_begin;
    slice_t *params; // lir_var_t*
    table_t *defs; // var ident -> number of ops that define it (as the output)
    table_t *lea_agg; // var ident -> stack_agg_t*, a var that a LEA of an aggregate defines
    table_t *labels; // label ident -> 1, the labels the closure defines
    table_t *targets; // label ident -> 1, the labels some branch jumps to
    slice_t *rets; // lir_op_t*, the RETURN ops that carry a value
    bool *param_ro; // the param is only read through (the callee never writes or leaks the aggregate)
    bool *param_fwd; // a scalar param the callee never writes: the arg can stand in for it
    bool *param_imm; // ... and an immediate arg can too, no use of it needs a var
    bool no_store; // no op writes memory and nothing is called: memory does not change while the clone runs
    int cost;
} callee_info_t;

typedef struct {
    closure_t *c;
    int index; // tarjan
    int low;
    bool visited;
    bool on_stack;
    bool recursive; // in a cycle of the call graph, a call to itself is one
    slice_t *edges; // int, closure indexes
    callee_info_t *info; // built once the closure has done its own inlining
    int original_ops;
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
        case LIR_OPCODE_CALL: {
            int nargs = 0;
            if (op->second && op->second->assert_type == LIR_OPERAND_ARGS) {
                nargs = ((slice_t *) op->second->value)->count;
            }
            return 8 + nargs;
        }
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

static void table_incr(table_t *t, char *key) {
    intptr_t n = (intptr_t) table_get(t, key);
    table_set(t, key, (void *) (n + 1));
}

static int table_count(table_t *t, char *key) {
    return (int) (intptr_t) table_get(t, key);
}

static bool is_ind(type_t t) {
    return t.storage_kind == STORAGE_KIND_IND && t.storage_size > 0;
}

// the vars an operand names, nested ones included
static void operand_vars(lir_operand_t *o, slice_t *out) {
    if (!o) {
        return;
    }
    switch (o->assert_type) {
        case LIR_OPERAND_VAR:
            slice_push(out, o->value);
            break;
        case LIR_OPERAND_INDIRECT_ADDR: {
            lir_indirect_addr_t *addr = o->value;
            operand_vars(addr->base, out);
            operand_vars(addr->index, out);
            break;
        }
        case LIR_OPERAND_ARGS: {
            slice_t *args = o->value;
            for (int i = 0; i < args->count; ++i) {
                operand_vars(args->take[i], out);
            }
            break;
        }
        default:
            break;
    }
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

static const char *operand_reject(lir_operand_t *o, bool lea_first) {
    if (!o) {
        return NULL;
    }
    switch (o->assert_type) {
        case LIR_OPERAND_VAR:
        case LIR_OPERAND_IMM:
        case LIR_OPERAND_SYMBOL_LABEL:
        case LIR_OPERAND_SYMBOL_VAR:
        case LIR_OPERAND_SYMBOL_TLS:
            return NULL;
        case LIR_OPERAND_STACK: {
            lir_stack_t *stack = o->value;
            if (!lea_first || !stack->agg) {
                return "stack slot outside a LEA";
            }
            return NULL;
        }
        case LIR_OPERAND_INDIRECT_ADDR: {
            lir_indirect_addr_t *addr = o->value;
            const char *r = operand_reject(addr->base, false);
            return r ? r : operand_reject(addr->index, false);
        }
        case LIR_OPERAND_ARGS: {
            slice_t *args = o->value;
            for (int i = 0; i < args->count; ++i) {
                const char *r = operand_reject(args->take[i], false);
                if (r) {
                    return r;
                }
            }
            return NULL;
        }
        default:
            return "register operand";
    }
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
    operand_vars(o, vars);
    for (int i = 0; i < vars->count; ++i) {
        if (str_equal(((lir_var_t *) vars->take[i])->ident, param->ident)) {
            return true;
        }
    }
    return false;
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
    info->lea_agg = table_new();
    info->labels = table_new();
    info->targets = table_new();
    info->rets = slice_new();
    info->cost = closure_cost(c);

    ast_fndef_t *fndef = c->fndef;
    if (fndef->is_asm || fndef->is_naked) {
        info->reject = "asm";
        return info;
    }
    if (fndef->captures && fndef->captures->length > 0) {
        info->reject = "captures";
        return info;
    }
    if (fndef->is_async) {
        info->reject = "async";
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
            case LIR_OPCODE_PUSH:
            case LIR_OPCODE_POP:
            case LIR_OPCODE_RET:
            case LIR_OPCODE_RAW_ASM:
                info->reject = "raw op";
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
        if (op->raw_call) {
            info->reject = "raw call";
            return info;
        }

        bool lea_stack = op->code == LIR_OPCODE_LEA;
        const char *r = NULL;
        if (op->code != LIR_OPCODE_FN_BEGIN) {
            r = operand_reject(op->first, lea_stack);
            if (!r) r = operand_reject(op->second, false);
            if (!r) r = operand_reject(op->addend, false);
            if (!r) r = operand_reject(op->output, false);
        }
        if (r) {
            info->reject = r;
            return info;
        }

        if (op->code != LIR_OPCODE_LABEL && op->output && op->output->assert_type == LIR_OPERAND_SYMBOL_LABEL) {
            table_set(info->targets, ((lir_symbol_label_t *) op->output->value)->ident, (void *) 1);
        }

        if (op->output && op->output->assert_type == LIR_OPERAND_VAR) {
            table_incr(info->defs, ((lir_var_t *) op->output->value)->ident);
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

    if (!info->fn_begin) {
        info->reject = "no body";
        return info;
    }
    if (info->fn_begin->output->assert_type != LIR_OPERAND_PARAMS) {
        info->reject = "unexpected fn_begin";
        return info;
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
    int callee_file; // callee 与 caller 不在同一文件时的路径编号，否则 0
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
        // 保留 callee 自己的源码位置（panic 文件:行:列）; 跨文件时把文件编号打包进 column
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

static void count_operand(caller_counts_t *k, lir_operand_t *o, bool output) {
    slice_t *vars = slice_new();
    operand_vars(o, vars);
    for (int i = 0; i < vars->count; ++i) {
        table_incr(k->occ, ((lir_var_t *) vars->take[i])->ident);
    }
    (void) output;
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
        count_operand(k, op->first, false);
        count_operand(k, op->second, false);
        count_operand(k, op->addend, false);
        count_operand(k, op->output, true);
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
                linked_t *copy = lir_memory_mov(sp.m, param->type.storage_size, dst, arg);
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
                linked_t *copy = lir_memory_mov(sp.m, return_type.storage_size, copy_dst, src);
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

    if (ret_mode == RET_COPY) {
        // the clone of the result var
        *result_fresh = true;
    } else if (ret_mode == RET_RENAME) {
        *result_fresh = true;
    }

    free(modes);
    return out;
}

// ---------------------------------------------------------------------------------------------------------------
// driver
// ---------------------------------------------------------------------------------------------------------------

typedef struct {
    graph_t g;
} inline_ctx_t;

static bool caller_eligible(closure_t *c) {
    ast_fndef_t *f = c->fndef;
    if (f->is_asm || f->is_naked) {
        return false;
    }
    return f->is_x || INLINE_N_ENABLED;
}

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

// marks the ops of [label ... backward branch] spans, the `.n` safepoint of a callee must stay polled there
static bool *loop_marks(closure_t *c) {
    int n = (int) c->operations->count;
    bool *marks = calloc(n + 1, sizeof(bool));
    table_t *label_pos = table_new();
    int pos = 0;
    LINKED_FOR(c->operations) {
        lir_op_t *op = LINKED_VALUE();
        if (op->code == LIR_OPCODE_LABEL) {
            table_set(label_pos, ((lir_symbol_label_t *) op->output->value)->ident, (void *) (intptr_t) (pos + 1));
        }
        pos++;
    }
    pos = 0;
    LINKED_FOR(c->operations) {
        lir_op_t *op = LINKED_VALUE();
        if (op->code != LIR_OPCODE_LABEL && op->output && op->output->assert_type == LIR_OPERAND_SYMBOL_LABEL) {
            char *ident = ((lir_symbol_label_t *) op->output->value)->ident;
            if (table_exist(label_pos, ident)) {
                int start = (int) (intptr_t) table_get(label_pos, ident) - 1;
                if (start <= pos) {
                    for (int i = start; i <= pos; ++i) {
                        marks[i] = true;
                    }
                }
            }
        }
        pos++;
    }
    return marks;
}

static void log_site(closure_t *caller, char *callee, const char *verdict, int cost, int credit, const char *why) {
    if (!INLINE_LOG) {
        return;
    }
    fprintf(stderr, "inline: %s <- %s: %s (cost=%d credit=%d threshold=%d)%s%s\n", caller->linkident, callee, verdict,
            cost, credit, caller->fndef->is_x ? inline_threshold_x : inline_threshold_n, why ? " " : "", why ? why : "");
}

// a call that stays a call; one of a #inline fn is an error
static void site_no(closure_t *caller, closure_t *callee, lir_op_t *call, char *target, int cost, int credit,
                    const char *why) {
    log_site(caller, target, "no", cost, credit, why);
    if (callee && callee->fndef->inline_kind == AST_INLINE_FORCE) {
        module_t *m = caller->module;
        if (caller->fndef->rel_path) {
            m->rel_path = caller->fndef->rel_path;
        }
        dump_errorf(m, CT_STAGE_LINEAR, call->line, call->column, "cannot inline the call of #inline fn '%s': %s",
                    callee->fndef->fn_name ? callee->fndef->fn_name : target, why);
    }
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

static void inline_closure(graph_t *g, inode_t *node) {
    closure_t *caller = node->c;
    if (!caller_eligible(caller)) {
        // a call of a #inline fn needs a caller that can take it
        LINKED_FOR(caller->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op->code == LIR_OPCODE_CALL && !op->raw_call && op->first->assert_type == LIR_OPERAND_SYMBOL_LABEL) {
                char *target = ((lir_symbol_label_t *) op->first->value)->ident;
                int idx = graph_find(g, target);
                if (idx >= 0 && g->nodes[idx].c->fndef->inline_kind == AST_INLINE_FORCE) {
                    site_no(caller, g->nodes[idx].c, op, target, 0, 0,
                            "the caller cannot take inlined code (asm, naked, or .n inlining is off)");
                }
            }
        }
        return;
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
    int threshold = caller_x ? inline_threshold_x : inline_threshold_n;
    int frame_added = 0;
    bool *marks = caller_x ? NULL : loop_marks(caller);
    int pos = -1;

    for (linked_node *n = caller->operations->front; n != caller->operations->rear; n = n->succ) {
        lir_op_t *op = n->value;
        pos++;
        st.in_loop = marks && marks[pos];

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
                    site_no(caller, callee, op, target, 0, 0, "recursive");
                    break;
                }
                if (callee->fndef->inline_kind == AST_INLINE_NEVER) {
                    log_site(caller, target, "no", 0, 0, "#noinline");
                    break;
                }
                if (caller_x && !callee->fndef->is_x) {
                    site_no(caller, callee, op, target, 0, 0, "the callee is not in x mode");
                    break;
                }
                if (!callee_node->info) {
                    callee_node->info = callee_analyze(callee);
                }
                callee_info_t *info = callee_node->info;
                if (info->reject) {
                    site_no(caller, callee, op, target, info->cost, 0, info->reject);
                    break;
                }

                slice_t *args = op->second->value;
                if (args->count != info->params->count) {
                    site_no(caller, callee, op, target, info->cost, 0, "arg count");
                    break;
                }
                bool ok = true;
                for (int i = 0; i < args->count && ok; ++i) {
                    lir_var_t *param = info->params->take[i];
                    lir_operand_t *arg = args->take[i];
                    if (is_ind(param->type) && arg->assert_type != LIR_OPERAND_VAR) {
                        ok = false;
                    } else if (!is_ind(param->type) && !scalar_compatible(arg, param)) {
                        ok = false;
                    }
                }
                if (!ok) {
                    site_no(caller, callee, op, target, info->cost, 0, "arg shape");
                    break;
                }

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
                    site_no(caller, callee, op, target, info->cost, 0, "module-local symbol");
                    break;
                }

                int credit = call_credit(info, args, callee->fndef->return_type, op->output != NULL);
                int cost = info->cost;
                bool force = callee->fndef->inline_kind == AST_INLINE_FORCE;
                bool take = force || cost - credit <= threshold;
                if (inline_limit >= 0 && inline_site_count >= inline_limit) {
                    take = false;
                }
                if (!take) {
                    site_no(caller, callee, op, target, cost, credit, "too big");
                    break;
                }
                int callee_frame = caller_x ? 0 : closure_agg_bytes(callee);
                if (!force && !caller_x &&
                    (callee_frame > INLINE_N_CALLEE_FRAME || frame_added + callee_frame > INLINE_N_CALLER_FRAME)) {
                    site_no(caller, callee, op, target, cost, credit, "frame too big");
                    break;
                }
                if (!force && ops + cost > limit) {
                    site_no(caller, callee, op, target, cost, credit, "caller too big");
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
                if (fresh && op->output && op->output->assert_type == LIR_OPERAND_VAR) {
                    table_set(st.fresh, ((lir_var_t *) op->output->value)->ident, (void *) (intptr_t) (st.epoch + 1));
                }
                log_site(caller, target, "yes", cost, credit, NULL);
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
    }
}

void inline_modules(slice_t *modules) {
    if (!INLINE_ENABLED && !AGG_OPT_ENABLED) {
        return;
    }

    const char *threshold = getenv("NAX_INLINE_THRESHOLD");
    if (threshold && threshold[0]) {
        inline_threshold_x = atoi(threshold);
    }
    const char *limit = getenv("NAX_INLINE_LIMIT");
    if (limit && limit[0]) {
        inline_limit = atoll(limit);
    }
    threshold = getenv("NAX_INLINE_THRESHOLD_N");
    if (threshold && threshold[0]) {
        inline_threshold_n = atoi(threshold);
    }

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
        if (INLINE_ENABLED) {
            inline_closure(&g, &g.nodes[v]);
        }
        // the aggregates the closure keeps are scalars from here on, also in the clones of it
        agg_opt(g.nodes[v].c);
    }
}
