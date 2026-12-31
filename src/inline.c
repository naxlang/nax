#include "inline.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/agg_opt.h"
#include "src/build/config.h"
#include "src/cfg.h"
#include "src/error.h"
#include "src/lir.h"
#include "src/lower/abi.h"
#include "src/module.h"
#include "src/parallel.h"
#include "src/register/register.h"
#include "src/ssa.h"
#include "src/ssa_opt.h"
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

// ---------------------------------------------------------------------------------------------------------------
// callee analysis
// ---------------------------------------------------------------------------------------------------------------

typedef struct {
    const char *reject; // why the closure cannot be cloned into another one, NULL when it can
    lir_op_t *fn_begin;
    slice_t *params; // lir_var_t*
    op_index_t *index; // of its ops
    int nops;
    table_t *labels; // label ident -> its number + 1, the labels the closure defines
    bool throws; // some branch jumps to the error label
    bool local_symbol; // it names a symbol only its own module reaches
    int aggs; // the highest id of an aggregate its ops take the address of, + 1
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
    int level; // the longest way down the calls, a cycle counts as one closure
    int turn; // the place of the closure in graph_t.turns
    int64_t first_site; // the number of its first call site, no other closure has the numbers of its sites
    int file; // the number of its path, see inline_path_index
    callee_info_t *info; // of the closure as it is after its own inlining
    atomic_bool done; // the closure and its info do not change any more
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
        // a copy of a var: ssa takes it out, as LLVM's inline cost takes a cast that makes no instruction for free.
        // sroa leaves one for each field it keeps in a var, abi_explode one for each field of a result
        case LIR_OPCODE_MOVE:
            return op->first->assert_type == LIR_OPERAND_VAR && op->output->assert_type == LIR_OPERAND_VAR ? 0 : 1;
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

static bool names_var(closure_t *c, lir_operand_t *o, uint32_t id) {
    return o && o->assert_type == LIR_OPERAND_VAR && lir_var_id(c, o->value) == id;
}

// a var that only appears as the base of a scalar load keeps the aggregate it points to unchanged
static bool operand_read_only_use(closure_t *c, lir_op_t *op, lir_operand_t *operand, uint32_t param) {
    if (!operand) {
        return true;
    }

    if (operand->assert_type == LIR_OPERAND_VAR) {
        // `return p` hands the aggregate to the caller, which makes the alias visible there
        return !names_var(c, operand, param) || op->code == LIR_OPCODE_RETURN;
    }

    if (operand->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
        lir_indirect_addr_t *addr = operand->value;
        if (names_var(c, addr->index, param)) {
            return false;
        }
        if (!names_var(c, addr->base, param)) {
            return true;
        }
        // reading a scalar through it is fine, an aggregate address could be written through later
        return !is_ind(addr->type) && op->code != LIR_OPCODE_LEA && operand != op->output;
    }

    if (operand->assert_type == LIR_OPERAND_ARGS) {
        slice_t *args = operand->value;
        for (int i = 0; i < args->count; ++i) {
            if (names_var(c, args->take[i], param) || !operand_read_only_use(c, op, args->take[i], param)) {
                return false;
            }
        }
        return true;
    }

    return true;
}

static bool op_param_read_only(closure_t *c, lir_op_t *op, uint32_t param) {
    // the param is an input of the op only, never its output
    return !names_var(c, op->output, param) && operand_read_only_use(c, op, op->first, param) &&
           operand_read_only_use(c, op, op->second, param) && operand_read_only_use(c, op, op->addend, param) &&
           operand_read_only_use(c, op, op->output, param);
}

// a symbol that is local to its module cannot be reached from another one
static bool symbol_local(lir_operand_t *o) {
    char *ident = NULL;
    if (o->assert_type == LIR_OPERAND_SYMBOL_LABEL) {
        ident = ((lir_symbol_label_t *) o->value)->ident;
    } else if (o->assert_type == LIR_OPERAND_SYMBOL_VAR) {
        ident = ((lir_symbol_var_t *) o->value)->ident;
    }
    if (!ident) {
        return false;
    }
    symbol_t *s = symbol_table_get_noref(ident);
    return s && s->is_local;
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

// the operand tree mentions the param anywhere
static bool param_used_by(closure_t *c, lir_operand_t *o, uint32_t param) {
    if (!o || o->assert_type == LIR_OPERAND_VAR) {
        return names_var(c, o, param);
    }
    slice_t *vars = slice_new();
    lir_operand_vars(o, vars);
    bool used = false;
    for (int i = 0; i < vars->count && !used; ++i) {
        used = lir_var_id(c, vars->take[i]) == param;
    }
    slice_free(vars);
    return used;
}

// an immediate can take the place of the param at this operand slot (0 first, 1 second, 2 addend, 3 output)
static bool imm_position_ok(closure_t *c, lir_op_t *op, int slot, lir_operand_t *o, uint32_t param) {
    if (o->assert_type == LIR_OPERAND_ARGS) {
        slice_t *args = o->value;
        for (int i = 0; i < args->count; ++i) {
            lir_operand_t *a = args->take[i];
            if (a->assert_type != LIR_OPERAND_VAR && param_used_by(c, a, param)) {
                return false;
            }
        }
        return op->code == LIR_OPCODE_CALL || op->code == LIR_OPCODE_RT_CALL;
    }
    if (!names_var(c, o, param)) {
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

static bool always_asm(closure_t *c) {
    return c->fndef->is_asm && c->fndef->inline_kind == AST_INLINE_ALWAYS;
}

// why the lines of an #inline always asm cannot stand in a fn, NULL when they can
static const char *asm_reject(closure_t *c) {
    if (c->fndef->is_naked) {
        return "it is #naked";
    }

    slice_t *regs = slice_new();
    LINKED_FOR(c->operations) {
        lir_op_t *op = LINKED_VALUE();
        if (op->code == LIR_OPCODE_CALL) {
            return "it makes a call";
        }
        lir_op_operands(op, FLAG(LIR_OPERAND_REG), regs);
        for (int i = 0; i < regs->count; ++i) {
            // sp, fp and lr belong to the frame of the fn, the current coroutine to the runtime
            reg_t *reg = ((lir_operand_t *) regs->take[i])->value;
            reg_t *whole = covert_alloc_reg(reg);
            if (!whole || !whole->alloc_id) {
                return dsprintf("it names the reserved register %s", reg->name);
            }
        }
    }

    // cfg dropped the end when no path reaches it
    SLICE_FOR(c->blocks) {
        if (str_equal(((basic_block_t *) SLICE_VALUE(c->blocks))->name, c->end_label)) {
            return NULL;
        }
    }
    return "it never returns";
}

static callee_info_t *callee_analyze(closure_t *c) {
    callee_info_t *info = NEW(callee_info_t);
    info->labels = table_new();
    info->rets = slice_new();
    info->cost = closure_cost(c);

    // before cfg the ops of a fn that is not asm name vars, immediates, symbols, memory through a var, and stack
    // slots only in the LEA that makes an aggregate: all of it can be cloned
    ast_fndef_t *fndef = c->fndef;
    if (fndef->is_asm) {
        info->reject = always_asm(c) ? asm_reject(c) : "asm";
        return info;
    }
    if (fndef->captures->length > 0) {
        info->reject = "captures";
        return info;
    }

    info->no_store = true;
    slice_t *symbols = slice_new();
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
                table_set(info->labels, ((lir_symbol_label_t *) op->output->value)->ident,
                          (void *) (intptr_t) (info->labels->count + 1));
                break;
            default:
                break;
        }
        if (op->code != LIR_OPCODE_LABEL) {
            if (op->output && op->output->assert_type == LIR_OPERAND_SYMBOL_LABEL &&
                str_equal(((lir_symbol_label_t *) op->output->value)->ident, c->error_label)) {
                info->throws = true;
            }
            collect_symbol_operands(op->output, symbols);
        }
        collect_symbol_operands(op->first, symbols);
        collect_symbol_operands(op->second, symbols);
        collect_symbol_operands(op->addend, symbols);

        if (op->code == LIR_OPCODE_LEA && op->first->assert_type == LIR_OPERAND_STACK) {
            stack_agg_t *agg = ((lir_stack_t *) op->first->value)->agg;
            if (agg && agg->id >= info->aggs) {
                info->aggs = agg->id + 1;
            }
        }

        if (op->code == LIR_OPCODE_RETURN && (op->first || op->exploded)) {
            slice_push(info->rets, op);
        }
    }

    for (int i = 0; i < symbols->count && !info->local_symbol; ++i) {
        lir_operand_t *o = symbols->take[i];
        bool own = o->assert_type == LIR_OPERAND_SYMBOL_LABEL &&
                   table_exist(info->labels, ((lir_symbol_label_t *) o->value)->ident);
        info->local_symbol = !own && symbol_local(o);
    }

    lir_op_t **ops = lir_op_array(c->operations, &info->nops);
    info->index = op_index_new(c);
    op_index_build(info->index, ops, NULL, info->nops, true);

    info->params = info->fn_begin->output->value;
    info->param_ro = calloc(info->params->count + 1, sizeof(bool));
    info->param_fwd = calloc(info->params->count + 1, sizeof(bool));
    info->param_imm = calloc(info->params->count + 1, sizeof(bool));
    for (int i = 0; i < info->params->count; ++i) {
        lir_var_t *param = info->params->take[i];
        uint32_t id = lir_var_id(c, param);
        var_ops_t named = op_index_get(info->index, id);
        if (table_exist(c->stack_pins, param->old)) {
            continue;
        }
        if (is_ind(param->type)) {
            bool ro = true;
            for (uint32_t u = named.uses; u < named.uses_end && ro; ++u) {
                ro = op_param_read_only(c, ops[info->index->places[u]], id);
            }
            info->param_ro[i] = ro;
            continue;
        }
        if (named.defs > 0) {
            continue;
        }
        info->param_fwd[i] = true;
        info->param_imm[i] = true;
        for (uint32_t u = named.uses; u < named.uses_end && info->param_imm[i]; ++u) {
            lir_op_t *op = ops[info->index->places[u]];
            lir_operand_t *slots[4] = {op->first, op->second, op->addend, op->output};
            for (int k = 0; k < 4; ++k) {
                if (param_used_by(c, slots[k], id) && !imm_position_ok(c, op, k, slots[k], id)) {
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
    slice_t *cycles; // int, how many closures of the order each cycle has, 1 for a closure that is in none

    closure_task_t *tasks;
    int *turns; // the closures in the order the threads take them
    pthread_mutex_t lock;
    pthread_cond_t finished; // some closure is done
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
        slice_push(g->cycles, (void *) (intptr_t) comp->count);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// splice
// ---------------------------------------------------------------------------------------------------------------

// what a var of the callee is in the clone
typedef struct {
    char *ident; // its new name, NULL until it is first met
    uint32_t id; // the number of that name in the caller
    lir_operand_t *forward; // the arg operand that stands in for the param
} clone_var_t;

typedef struct {
    closure_t *caller;
    closure_t *callee;
    callee_info_t *info;
    module_t *m;
    char var_suffix[24]; // ".i<site>"
    char label_suffix[24]; // ".L<site>"
    clone_var_t *vars; // by the lir_var_id of the callee
    char **labels; // the new name of each label, by its number in callee_info_t.labels
    stack_agg_t **aggs; // the aggregate of the caller for each of the callee, by id
    int line;
    int column;
    int callee_file; // the number of the path of the callee when its file is not the caller's, else 0
} splice_t;

static char *splice_name(const char *ident, const char *suffix) {
    size_t len = strlen(ident);
    size_t suffix_len = strlen(suffix);
    char *r = mallocz(len + suffix_len + 1);
    memcpy(r, ident, len);
    memcpy(r + len, suffix, suffix_len);
    return r;
}

static clone_var_t *clone_var(splice_t *s, lir_var_t *v) {
    clone_var_t *to = &s->vars[lir_var_id(s->callee, v)];
    if (to->ident) {
        return to;
    }
    to->ident = splice_name(v->ident, s->var_suffix);
    if (table_exist(s->callee->stack_pins, v->old)) {
        // the address of the callee's var is taken, so is the address of the clone
        table_set(s->caller->stack_pins, to->ident, (void *) 1);
    }
    lir_var_t named = {.ident = to->ident};
    to->id = lir_var_id(s->caller, &named);
    return to;
}

// v, a copy of the callee's var `of`, becomes the var of the clone
static void rename_clone(splice_t *s, lir_var_t *v, lir_var_t *of) {
    clone_var_t *to = clone_var(s, of);
    v->ident = to->ident;
    v->old = to->ident;
    v->id = to->id;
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

// the label number k of the callee, ident, in the clone
static char *clone_label_name(splice_t *s, int k, char *ident) {
    if (!s->labels[k]) {
        s->labels[k] = splice_name(ident, s->label_suffix);
    }
    return s->labels[k];
}

static lir_operand_t *clone_operand(splice_t *s, lir_operand_t *o) {
    if (!o) {
        return NULL;
    }

    switch (o->assert_type) {
        case LIR_OPERAND_VAR: {
            lir_operand_t *fwd = s->vars[lir_var_id(s->callee, o->value)].forward;
            if (fwd) {
                lir_operand_t *r = copy_operand(fwd);
                r->pos = o->pos;
                return r;
            }
            lir_operand_t *n = lir_operand_copy(o);
            rename_clone(s, n->value, o->value);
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
            n->vec_part = addr->vec_part;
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
        case LIR_OPERAND_VARS: // the fields a call gives (abi_explode)
        case LIR_OPERAND_PHI_BODY: {
            slice_t *vars = o->value;
            slice_t *n = slice_new();
            for (int i = 0; i < vars->count; ++i) {
                slice_push(n, clone_operand(s, operand_new(LIR_OPERAND_VAR, vars->take[i]))->value);
            }
            lir_operand_t *r = operand_new(o->assert_type, n);
            r->pos = o->pos;
            return r;
        }
        case LIR_OPERAND_REG: {
            // a register an asm names, its var has the type: every closure numbers that var for itself
            lir_operand_t *r = lir_operand_copy(o);
            r->ref_var = COPY_NEW(lir_var_t, o->ref_var);
            r->pos = o->pos;
            return r;
        }
        case LIR_OPERAND_SYMBOL_LABEL: {
            lir_symbol_label_t *label = o->value;
            int own = table_count(s->info->labels, label->ident);
            lir_operand_t *r = own ? lir_label_operand(clone_label_name(s, own - 1, label->ident), true)
                                   : lir_copy_label_operand(o);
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
    n->exploded = op->exploded;
    n->asm_body = op->asm_body;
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

// a LEA of a new aggregate of the caller into the var `dst`, the first one makes the aggregate
static lir_op_t *agg_lea(splice_t *s, stack_agg_t *callee_agg, lir_operand_t *dst) {
    stack_agg_t **mapped = &s->aggs[callee_agg->id];
    if (*mapped) {
        return lir_op_lea(dst, (*mapped)->operand);
    }
    lir_op_t *lea = lir_stack_alloc(s->caller, callee_agg->type, dst);
    *mapped = ((lir_stack_t *) lea->first->value)->agg;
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
    closure_t *c;
    lir_op_t **ops; // of the caller as it was before it inlined anything
    int nops;
    op_index_t *index; // of those ops
    var_counts_t *fresh; // epoch + 1, the var holds an aggregate nobody else references
    int epoch; // grows at every label and branch of the caller itself
    int64_t site; // the number of the next call it inlines
    bool in_loop; // the call site sits inside a loop of the caller
} caller_state_t;

static var_ops_t caller_var(caller_state_t *st, lir_operand_t *var) {
    return op_index_get(st->index, lir_var_id(st->c, var->value));
}

static bool arg_takeable(caller_state_t *st, lir_operand_t *arg) {
    if (arg->assert_type != LIR_OPERAND_VAR) {
        return false;
    }
    // defined once, by a call that made the aggregate, and used only by the call that takes it
    var_ops_t ops = caller_var(st, arg);
    return ops.names == 2 && ops.defs == 1 && var_counts_get(st->fresh, arg->value) == (uint32_t) st->epoch + 1;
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
    var_ops_t ops = caller_var(st, arg);
    if (ops.params) {
        return ops.defs == 0;
    }

    if (ops.defs != 1) {
        return false;
    }
    lir_op_t *def = st->ops[ops.def - 1];
    return def->code == LIR_OPCODE_LEA && def->first->assert_type == LIR_OPERAND_STACK &&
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
        var_ops_t ops = caller_var(st, arg);
        lir_op_t *def = ops.defs == 1 && !ops.params ? st->ops[ops.def - 1] : NULL;
        if (def && !table_exist(s->caller->stack_pins, v->old) && def->code == LIR_OPCODE_MOVE && def->first &&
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
    if (names_var(s->caller, result, lir_var_id(s->caller, v))) {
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

    uint32_t id = lir_var_id(s->callee, v);
    var_ops_t ops = op_index_get(info->index, id);
    if (ops.defs == 1) {
        lir_op_t *def = info->index->ops[ops.def - 1];
        if (def->code == LIR_OPCODE_LEA && def->first->assert_type == LIR_OPERAND_STACK &&
            ((lir_stack_t *) def->first->value)->agg) {
            return ((lir_stack_t *) def->first->value)->agg->id;
        }
    }

    for (int i = 0; i < info->params->count; ++i) {
        if (lir_var_id(s->callee, info->params->take[i]) == id) {
            if (ops.defs != 0) {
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
static linked_t *splice_call(closure_t *caller, inode_t *callee_node, lir_op_t *call, caller_state_t *st,
                             bool *result_fresh) {
    closure_t *callee = callee_node->c;
    callee_info_t *info = callee_node->info;
    splice_t sp = {0};
    sp.caller = caller;
    sp.callee = callee;
    sp.info = info;
    sp.m = caller->module;
    snprintf(sp.var_suffix, sizeof(sp.var_suffix), ".i%" PRId64, st->site);
    snprintf(sp.label_suffix, sizeof(sp.label_suffix), ".L%" PRId64, st->site);
    st->site++;
    sp.vars = calloc(callee->var_count + 1, sizeof(clone_var_t));
    sp.labels = calloc(info->labels->count + 1, sizeof(char *));
    sp.aggs = calloc(info->aggs + 1, sizeof(stack_agg_t *));
    sp.line = call->line;
    sp.column = call->column;
    sp.callee_file = 0;
    if (callee->fndef->rel_path && (!caller->fndef->rel_path || strcmp(callee->fndef->rel_path, caller->fndef->rel_path) != 0)) {
        sp.callee_file = callee_node->file;
    }

    slice_t *args = call->second->value;
    linked_t *out = linked_new();
    lir_operand_t *result = call->output;
    type_t return_type = callee->fndef->return_type;
    *result_fresh = false;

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
                sp.vars[lir_var_id(callee, param)].forward = fwd;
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
                // a RETURN of the fields of an aggregate that became scalars (abi_explode) returns no var
                if (!ret->first || ret->first->assert_type != LIR_OPERAND_VAR) {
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
                lir_var_t *res = result->value;
                for (int i = 0; i < info->rets->count; ++i) {
                    lir_op_t *ret = info->rets->take[i];
                    clone_var_t *to = &sp.vars[lir_var_id(callee, ret->first->value)];
                    to->ident = res->ident;
                    to->id = lir_var_id(caller, res);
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
    bool dead_error = !info->throws;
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
            bool valueless_return = op->code == LIR_OPCODE_RETURN && !op->first && !op->exploded;
            bool after_return = prev && prev->code == LIR_OPCODE_RETURN && (prev->first || prev->exploded);
            if (valueless_return || (jumps_end && !after_return)) {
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
                if ((!op->first && !op->exploded) || ret_mode == RET_NONE || ret_mode == RET_RENAME) {
                    continue;
                }
                if (ret_mode == RET_SCALAR) {
                    push_op(&sp, out, lir_op_move(result, clone_operand(&sp, op->first)));
                    continue;
                }
                // RET_COPY, of the fields the RETURN gives when it gives them
                if (op->exploded) {
                    abi_field_t fields[ABI_FIELDS_MAX];
                    int nfields = abi_fields(return_type, fields);
                    slice_t *values = op->second->value;
                    assert(values->count == nfields);
                    for (int i = 0; i < nfields; ++i) {
                        lir_operand_t *dst = indirect_addr_operand(sp.m, fields[i].type, copy_dst, fields[i].offset);
                        push_op(&sp, out, lir_op_move(dst, clone_operand(&sp, values->take[i])));
                    }
                    continue;
                }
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
                    push_op(&sp, out, agg_lea(&sp, stack->agg, dst));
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
        dump_errorf(m, CT_STAGE_LINEAR, call->line, lir_col(call->column), "cannot inline the call of #inline always %s '%s': %s",
                    callee->fndef->is_asm ? "asm" : "fn", callee->fndef->fn_name ? callee->fndef->fn_name : target, why);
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
 * ShouldFoldIfNameConstant: whether o is made of the var `id`, constants and integer or bool operators only, so that
 * it folds to a constant if that var is one. Through vars one op of x defines; no float, no shift or division (their
 * range or traps), no memory.
 */
static disp_t heur_classify(op_index_t *x, lir_operand_t *o, uint32_t id, int depth, bool *seen) {
    if (o->assert_type == LIR_OPERAND_IMM) {
        return heur_scalar(((lir_imm_t *) o->value)->kind) ? DISP_LITERALS : DISP_NOINFO;
    }
    if (o->assert_type != LIR_OPERAND_VAR) {
        return DISP_NOINFO;
    }
    lir_var_t *v = o->value;
    if (lir_var_id(x->c, v) == id) {
        *seen = true;
        return DISP_SIMPLE;
    }
    var_ops_t ops = op_index_get(x, lir_var_id(x->c, v));
    if (depth > 8 || ops.defs != 1) {
        return DISP_NOINFO;
    }
    if (!heur_scalar(v->type.kind)) {
        return DISP_NOINFO;
    }
    lir_op_t *def = x->ops[ops.def - 1];
    switch (def->code) {
        case LIR_OPCODE_MOVE:
        case LIR_OPCODE_UEXT:
        case LIR_OPCODE_SEXT:
        case LIR_OPCODE_TRUNC:
        case LIR_OPCODE_NOT:
        case LIR_OPCODE_NEG:
            return heur_classify(x, def->first, id, depth + 1, seen);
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
            return disp_combine(heur_classify(x, def->first, id, depth + 1, seen),
                                heur_classify(x, def->second, id, depth + 1, seen));
        default:
            return DISP_NOINFO;
    }
}

// the branch folds away when the var `id` is a constant
static bool heur_branch_folds(op_index_t *x, lir_op_t *op, uint32_t id) {
    if (!lir_op_branch_cmp(op)) {
        return false;
    }
    bool seen = false;
    disp_t d = disp_combine(heur_classify(x, op->first, id, 0, &seen),
                            heur_classify(x, op->second, id, 0, &seen));
    return d == DISP_SIMPLE && seen;
}

static callee_info_t *node_info(graph_t *g, closure_t *c, int idx);

static const char *heur_exit_symbols[] = {"rt_panic", RT_CALL_THROW_INDEX_OUT_ERROR, "exit", "_exit", "abort", NULL};

// a call that does not return: os.Exit and runtime.throw in Go, here the runtime's panics, exit, and a closure
// that goes straight into one of them
static bool heur_exit_call(graph_t *g, closure_t *c, lir_op_t *op) {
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
    callee_info_t *info = idx >= 0 ? node_info(g, c, idx) : NULL;
    return info && info->never_returns; // FuncPropNeverReturns
}

// the ops of c from `from` on, up to a label or a branch, reach a call that does not return
static bool heur_straight_to_exit(graph_t *g, closure_t *c, lir_op_t **ops, int n, int from) {
    for (int i = from; i < n; ++i) {
        lir_op_t *op = ops[i];
        if (op->code == LIR_OPCODE_LABEL || lir_op_branch(op) || op->code == LIR_OPCODE_RETURN) {
            return false;
        }
        if (heur_exit_call(g, c, op)) {
            return true;
        }
    }
    return false;
}

// the constant an operand is: an immediate, or a var one move of an immediate defines
static bool heur_const(op_index_t *x, lir_operand_t *o, int64_t *value) {
    if (o->assert_type == LIR_OPERAND_VAR) {
        var_ops_t ops = op_index_get(x, lir_var_id(x->c, o->value));
        if (ops.defs != 1) {
            return false;
        }
        lir_op_t *def = x->ops[ops.def - 1];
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
    op_index_t *x = info->index;
    lir_op_t **ops = x->ops;
    int n = info->nops;

    // FuncPropNeverReturns: the body goes straight into a call that does not return
    for (int i = 0; i < n; ++i) {
        if (ops[i]->code == LIR_OPCODE_FN_BEGIN) {
            info->never_returns = heur_straight_to_exit(g, c, ops, n, i + 1);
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
            if (!ret->first || !heur_const(x, ret->first, &v) || (i > 0 && v != first)) {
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
                if (info->param_fwd[k] && heur_branch_folds(x, op, lir_var_id(c, p))) {
                    info->param_flags[k] |= cond ? PARAM_MAY_FEED_IF : PARAM_FEEDS_IF;
                }
            }
        } else if (op->code == LIR_OPCODE_CALL && !op->raw_call && op->first->assert_type == LIR_OPERAND_SYMBOL_LABEL) {
            // deriveFlagsFromCallee: a param passed on as it is to a callee whose param feeds a branch (Go has no
            // props of the fn it analyzes, a call to itself gives none)
            int idx = graph_find(g, ((lir_symbol_label_t *) op->first->value)->ident);
            callee_info_t *inner = idx >= 0 && g->nodes[idx].c != c ? node_info(g, c, idx) : NULL;
            slice_t *args = op->second->value;
            if (inner && inner->param_flags) {
                for (int a = 0; a < args->count; ++a) {
                    lir_operand_t *arg = args->take[a];
                    uint8_t pf = inner->param_flags[a];
                    if (!pf || arg->assert_type != LIR_OPERAND_VAR) {
                        continue;
                    }
                    uint32_t id = lir_var_id(c, arg->value);
                    var_ops_t made = op_index_get(x, id);
                    if (made.defs == 1) {
                        lir_op_t *def = ops[made.def - 1];
                        if (def->code == LIR_OPCODE_MOVE && def->first->assert_type == LIR_OPERAND_VAR) {
                            id = lir_var_id(c, def->first->value);
                        }
                    }
                    for (int k = 0; k < info->params->count; ++k) {
                        lir_var_t *p = info->params->take[k];
                        if (!info->param_fwd[k] || lir_var_id(c, p) != id) {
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
}

/**
 * computeCallSiteScore: the net cost of inlining the call at pos of the caller, moved by the adjustments of
 * the call site.
 */
static int heur_score(graph_t *g, caller_state_t *st, int pos, callee_info_t *info, int base, int threshold) {
    closure_t *caller = st->c;
    lir_op_t **ops = st->ops;
    int score = base;
    int mask = 0;
    lir_op_t *call = ops[pos];
    // CallSiteOnPanicPath (Go leaves main.main out, to not annoy its users)
    if (!str_equal(caller->fndef->symbol_name ? caller->fndef->symbol_name : "", "main.main") &&
        heur_straight_to_exit(g, caller, ops, st->nops, pos + 1)) {
        heur_apply(ADJ_PANIC_PATH, threshold, &score, &mask);
    }
    if (st->in_loop) {
        heur_apply(ADJ_IN_LOOP, threshold, &score, &mask);
    }
    slice_t *args = call->second->value;
    if (info->param_flags) {
        for (int i = 0; i < args->count; ++i) {
            int64_t v;
            uint8_t pf = info->param_flags[i];
            if (!pf || !heur_const(st->index, args->take[i], &v)) {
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
        caller_var(st, call->output).defs == 1) {
        uint32_t r = lir_var_id(caller, call->output->value);
        for (int i = pos + 1; i < st->nops; ++i) {
            if (heur_branch_folds(st->index, ops[i], r)) {
                heur_apply(ADJ_RETURN_CONST_TO_IF, threshold, &score, &mask);
                break;
            }
        }
    }
    return score;
}

/**
 * The info c gets of the closure idx, NULL when the turn of that one is not before the turn of c: what c sees does not
 * depend on the threads. The closures start in the order of their turns, so one with an earlier turn is done or some
 * thread works on it, and the first one that is not done waits for no other.
 */
static callee_info_t *node_info(graph_t *g, closure_t *c, int idx) {
    inode_t *node = &g->nodes[idx];
    if (node->turn >= g->nodes[c->id].turn) {
        return NULL;
    }
    if (!atomic_load_explicit(&node->done, memory_order_acquire)) {
        pthread_mutex_lock(&g->lock);
        while (!atomic_load_explicit(&node->done, memory_order_acquire)) {
            pthread_cond_wait(&g->finished, &g->lock);
        }
        pthread_mutex_unlock(&g->lock);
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
// each branch; target gives the index of that label
static bool *reached_ops(lir_op_t **ops, int n, bool *dead, int *target) {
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
            int to = target[i];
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

// the value of an integer or bool operand: an immediate, or a var in consts
static bool fold_value(var_map_t *consts, lir_operand_t *o, int64_t *out) {
    if (!o) {
        return false;
    }
    if (o->assert_type == LIR_OPERAND_IMM) {
        lir_imm_t *imm = o->value;
        if (imm->kind == TYPE_BOOL) {
            *out = imm->bool_value;
            return true;
        }
        return lir_fold_normalize(imm->kind, imm->int_value, out);
    }
    int64_t *value = o->assert_type == LIR_OPERAND_VAR ? var_map_get(consts, o->value) : NULL;
    if (!value) {
        return false;
    }
    *out = *value;
    return true;
}

// the value op makes from constant operands; integer and bool ops that cannot trap only
static bool fold_op(var_map_t *consts, lir_op_t *op, int64_t *out) {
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
            return lir_fold_normalize(kind, a, out);
        }
        case LIR_OPCODE_NOT:
            if (!fold_value(consts, op->first, &a)) {
                return false;
            }
            return lir_fold_normalize(kind, kind == TYPE_BOOL ? !a : ~a, out);
        case LIR_OPCODE_NEG:
            if (kind == TYPE_BOOL || !fold_value(consts, op->first, &a)) {
                return false;
            }
            return lir_fold_normalize(kind, (int64_t) (0 - (uint64_t) a), out);
        default:
            break;
    }
    if (!fold_value(consts, op->first, &a) || !fold_value(consts, op->second, &b)) {
        return false;
    }
    if (lir_fold_compare(op->code, a, b, &cmp)) {
        return kind == TYPE_BOOL && lir_fold_normalize(kind, cmp, out);
    }
    if (kind == TYPE_BOOL) {
        return false;
    }
    uint64_t ua = (uint64_t) a, ub = (uint64_t) b;
    switch (op->code) {
        case LIR_OPCODE_ADD:
            return lir_fold_normalize(kind, (int64_t) (ua + ub), out);
        case LIR_OPCODE_SUB:
            return lir_fold_normalize(kind, (int64_t) (ua - ub), out);
        case LIR_OPCODE_MUL:
            return lir_fold_normalize(kind, (int64_t) (ua * ub), out);
        case LIR_OPCODE_AND:
            return lir_fold_normalize(kind, a & b, out);
        case LIR_OPCODE_OR:
            return lir_fold_normalize(kind, a | b, out);
        case LIR_OPCODE_XOR:
            return lir_fold_normalize(kind, a ^ b, out);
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
    var_counts_t *defs = var_counts_new(c);
    for (int i = 0; i < n; ++i) {
        lir_op_t *op = ops[i];
        if (!reached[i] || dead[i]) {
            continue;
        }
        if (op->code == LIR_OPCODE_FN_BEGIN) {
            slice_t *params = op->output->value;
            for (int k = 0; k < params->count; ++k) {
                var_counts_add(defs, params->take[k], 1);
            }
        } else if (op->output && op->output->assert_type == LIR_OPERAND_VAR) {
            var_counts_add(defs, op->output->value, 1);
        }
    }

    // the vars one reached op makes from constants, and that no address reaches
    var_map_t *consts = var_map_new(c);
    bool grew;
    do {
        grew = false;
        for (int i = 0; i < n; ++i) {
            lir_op_t *op = ops[i];
            if (!reached[i] || dead[i] || !op->output || op->output->assert_type != LIR_OPERAND_VAR) {
                continue;
            }
            lir_var_t *v = op->output->value;
            if (var_map_get(consts, v) || var_counts_get(defs, v) != 1 || table_exist(c->stack_pins, v->old)) {
                continue;
            }
            int64_t value;
            if (!fold_op(consts, op, &value)) {
                continue;
            }
            int64_t *slot = NEW(int64_t);
            *slot = value;
            var_map_set(consts, v, slot);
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
        lir_fold_compare(op->code, a, b, &taken);
        if (taken) {
            ops[i] = lir_op_bal(op->output);
        } else {
            dead[i] = true;
        }
        folded = true;
    }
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
    bool foldable = false; // a compare branch to a label of the inliner
    for (int i = 0; i < n && !foldable; ++i) {
        foldable = lir_op_branch_cmp(ops[i]) && clone_label(op_label(ops[i]));
    }
    if (!foldable) {
        free(ops);
        return;
    }
    bool *dead = calloc(n + 1, sizeof(bool));
    table_t *at = table_new();
    for (int i = 0; i < n; ++i) {
        if (ops[i]->code == LIR_OPCODE_LABEL) {
            table_set(at, op_label(ops[i]), (void *) (intptr_t) (i + 1));
        }
    }
    int *target = calloc(n + 1, sizeof(int)); // the index of the label each branch goes to
    for (int i = 0; i < n; ++i) {
        if (lir_op_branch(ops[i])) {
            target[i] = table_count(at, op_label(ops[i])) - 1;
        }
    }

    bool *before = reached_ops(ops, n, dead, target);
    bool *after = before;
    bool folded = false;
    while (fold_round(c, ops, n, dead, after)) {
        folded = true;
        if (after != before) {
            free(after);
        }
        after = reached_ops(ops, n, dead, target);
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
    free(target);
    free(dead);
    free(ops);
}

// the var holds an aggregate made here, no other reference to it
static void mark_fresh(caller_state_t *st, lir_var_t *var) {
    var_counts_add(st->fresh, var, st->epoch + 1 - (int) var_counts_get(st->fresh, var));
}

static void inline_closure(graph_t *g, inode_t *node) {
    closure_t *caller = node->c;
    if (caller->fndef->is_asm) {
        return; // its calls are machine calls the asm makes itself
    }
    if (node->edges->count == 0) {
        return; // it calls no closure of this build
    }

    caller_state_t st = {0};
    st.c = caller;
    st.ops = lir_op_array(caller->operations, &st.nops);
    st.index = op_index_new(caller);
    op_index_build(st.index, st.ops, NULL, st.nops, true);
    st.fresh = var_counts_new(caller);
    st.site = node->first_site;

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
    slice_t *ends = slice_new(); // the index of the last op of each inlined body
    bool *marks = lir_loop_spans(st.ops, NULL, st.nops);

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
                // a callee that is not recursive has its turn before its callers
                callee_info_t *info = node_info(g, caller, idx);
                if (info->reject) {
                    site_no(caller, callee, op, target, info->reject);
                    break;
                }

                if (callee->fndef->is_asm) {
                    if (callee->fndef->asm_vector_bytes > reg_vector_bytes(caller->fndef)) {
                        site_no(caller, callee, op, target, "its vectors are wider than the registers of the fn");
                    }
                    op->asm_body = callee;
                    break;
                }

                // infer matched the args to the params: an aggregate goes in as a var holding its address
                slice_t *args = op->second->value;
                assert(args->count == info->params->count);

                // a symbol the callee reaches must be reachable from here
                if (g->tasks[idx].module != g->tasks[caller->id].module && info->local_symbol) {
                    site_no(caller, callee, op, target, "module-local symbol");
                    break;
                }

                int credit = call_credit(info, args, callee->fndef->return_type, op->output != NULL);
                int cost = info->cost;
                bool force = callee->fndef->inline_kind == AST_INLINE_ALWAYS;
                // Go's scoring: a callee up to twice the threshold, inlined where the score of the site is within it
                if (!force && (cost - credit > 2 * threshold ||
                               heur_score(g, &st, pos, info, cost - credit, threshold) > threshold)) {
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
                linked_t *body = splice_call(caller, callee_node, op, &st, &fresh);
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
                    mark_fresh(&st, op->output->value);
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
            mark_fresh(&st, op->output->value);
        }
    next:;
    }

    if (inlined > 0) {
        caller->operations = out;
        fold_inlined(caller, ends);
    }
    slice_free(ends);
    free(marks);
}

static void inline_edges(void *ctx, int i) {
    graph_t *g = ctx;
    LINKED_FOR(g->nodes[i].c->operations) {
        lir_op_t *op = LINKED_VALUE();
        if (op->code == LIR_OPCODE_CALL && !op->raw_call && op->first->assert_type == LIR_OPERAND_SYMBOL_LABEL) {
            int idx = graph_find(g, ((lir_symbol_label_t *) op->first->value)->ident);
            if (idx >= 0) {
                slice_push(g->nodes[i].edges, (void *) (intptr_t) idx);
            }
        }
    }
}

static void inline_node(void *ctx, closure_t *c) {
    graph_t *g = ctx;
    if (always_asm(c)) {
        // the blocks inline_asm copies. They are ready before the backend, where the callers compile side by side
        if (c->fndef->rel_path) {
            c->module->rel_path = c->fndef->rel_path;
        }
        cfg(c);
        ssa(c);
        return;
    }
    inline_closure(g, &g->nodes[c->id]);
    // the aggregates the closure keeps are scalars from here on, also in the clones of it
    agg_opt(c);
}

static void inline_turn(void *ctx, int i) {
    graph_t *g = ctx;
    inode_t *node = &g->nodes[g->turns[i]];
    closure_task_run(&g->tasks[g->turns[i]], inline_node, g);

    // it numbers the vars of the closure too, the threads that clone it write nothing of it
    node->info = callee_analyze(node->c);
    if (!node->info->reject && !node->c->fndef->is_asm) {
        heur_callee(g, node->c, node->info);
    }

    pthread_mutex_lock(&g->lock);
    atomic_store_explicit(&node->done, true, memory_order_release);
    pthread_cond_broadcast(&g->finished);
    pthread_mutex_unlock(&g->lock);
}

/**
 * The order in which the threads take the closures: one level of the call graph after the other from the leaves up, so
 * a closure rarely has to wait for a callee. In a level the order is the one of tarjan.
 */
static void graph_turns(graph_t *g) {
    int levels = 0;
    int at = 0; // in g->order
    for (int i = 0; i < g->cycles->count; ++i) {
        int size = (int) (intptr_t) g->cycles->take[i];
        int level = 0;
        for (int k = at; k < at + size; ++k) {
            slice_t *edges = g->nodes[(int) (intptr_t) g->order->take[k]].edges;
            for (int e = 0; e < edges->count; ++e) {
                // the callees outside of the cycle have their level, those in it have 0
                int below = g->nodes[(int) (intptr_t) edges->take[e]].level;
                level = below > level ? below : level;
            }
        }
        for (int k = at; k < at + size; ++k) {
            g->nodes[(int) (intptr_t) g->order->take[k]].level = level + 1;
        }
        levels = level + 1 > levels ? level + 1 : levels;
        at += size;
    }

    int *start = calloc(levels + 2, sizeof(int)); // the first turn of each level
    for (int i = 0; i < g->count; ++i) {
        start[g->nodes[i].level + 1]++;
    }
    for (int i = 1; i <= levels + 1; ++i) {
        start[i] += start[i - 1];
    }
    g->turns = calloc(g->count, sizeof(int));
    for (int i = 0; i < g->count; ++i) {
        int v = (int) (intptr_t) g->order->take[i];
        g->nodes[v].turn = start[g->nodes[v].level]++;
        g->turns[g->nodes[v].turn] = v;
    }
}

void inline_modules(slice_t *modules) {
    graph_t g = {0};
    g.tasks = closure_tasks_new(modules, &g.count);
    if (g.count == 0) {
        return;
    }

    g.nodes = calloc(g.count, sizeof(inode_t));
    g.index = table_new();
    g.stack = slice_new();
    g.order = slice_new();
    g.cycles = slice_new();
    pthread_mutex_init(&g.lock, NULL);
    pthread_cond_init(&g.finished, NULL);

    for (int i = 0; i < g.count; ++i) {
        inode_t *node = &g.nodes[i];
        node->c = g.tasks[i].closure;
        node->edges = slice_new();
        table_set(g.index, node->c->linkident, (void *) (intptr_t) (i + 1));
        char *path = node->c->fndef->rel_path;
        if (path) {
            bool same = i > 0 && node[-1].c->fndef->rel_path == path;
            node->file = same ? node[-1].file : inline_path_index(path);
        }
    }

    parallel_for(g.count, inline_edges, &g);
    int64_t sites = 0;
    for (int i = 0; i < g.count; ++i) {
        g.nodes[i].first_site = sites;
        sites += g.nodes[i].edges->count;
        if (!g.nodes[i].visited) {
            tarjan(&g, i);
        }
    }
    graph_turns(&g);

    parallel_for(g.count, inline_turn, &g);
    for (int i = 0; i < g.count; ++i) {
        closure_task_t *task = &g.tasks[(int) (intptr_t) g.order->take[i]];
        int names = closure_task_finish(task);
        task->module->var_unique_count += names;
    }
    pthread_cond_destroy(&g.finished);
    pthread_mutex_destroy(&g.lock);
}

// ---------------------------------------------------------------------------------------------------------------
// #inline always asm
//
// Its call stays a call as long as the passes that optimize a fn run, they do not look into it, as LLVM's do not look
// into inline asm: no value, load or store goes across. Then the blocks of the asm take the place of the call. The
// passes after this one, which make machine code of both, leave a block that is_asm as it is written.
// ---------------------------------------------------------------------------------------------------------------

// The blocks of the asm take the place of the call at `node` of block and go into blocks. The ops after the call move to
// the last one, the end of the asm, which is returned
static basic_block_t *splice_asm(closure_t *caller, basic_block_t *block, linked_node *node, int site, slice_t *blocks) {
    lir_op_t *call = node->value;
    closure_t *callee = call->asm_body;
    int count = callee->blocks->count;
    callee_info_t info = {.labels = table_new()};
    splice_t sp = {.caller = caller, .callee = callee, .info = &info, .line = call->line, .column = call->column};
    snprintf(sp.var_suffix, sizeof(sp.var_suffix), ".a%d", site);
    sp.vars = mallocz((callee->var_count + 1) * sizeof(clone_var_t));
    sp.labels = mallocz(count * sizeof(char *));
    sp.aggs = mallocz((callee->stack_aggs->count + 1) * sizeof(stack_agg_t *));

    linked_t *rest = linked_new(); // the ops after the call
    while (node->succ != block->operations->rear) {
        linked_push(rest, node->succ->value);
        linked_remove(block->operations, node->succ);
    }
    linked_remove(block->operations, node);

    basic_block_t **clones = mallocz(count * sizeof(basic_block_t *)); // by the id of the callee's block
    basic_block_t *end = NULL; // of the callee
    for (int i = 0; i < count; ++i) {
        basic_block_t *b = callee->blocks->take[i];
        lir_op_t *label = lir_op_local_label(caller);
        clones[i] = lir_new_block(op_label(label), 0);
        push_op(&sp, clones[i]->operations, label);
        slice_push(blocks, clones[i]);
        sp.labels[i] = clones[i]->name;
        table_set(info.labels, b->name, (void *) (intptr_t) (i + 1));
        if (str_equal(b->name, callee->end_label)) {
            end = b;
        }
        clones[i]->is_asm = b != end;
    }
    basic_block_t *post = clones[end->id];

    lir_operand_t **results = mallocz(count * sizeof(lir_operand_t *)); // by the block that ends in the RET
    for (int i = 0; i < count; ++i) {
        basic_block_t *b = callee->blocks->take[i];
        for (int k = 0; k < b->preds->count; ++k) {
            slice_push(clones[i]->preds, clones[((basic_block_t *) b->preds->take[k])->id]);
        }
        for (int k = 0; k < b->succs->count; ++k) {
            slice_push(clones[i]->succs, clones[((basic_block_t *) b->succs->take[k])->id]);
        }

        LINKED_FOR(b->operations) {
            lir_op_t *op = LINKED_VALUE();
            switch (op->code) {
                case LIR_OPCODE_LABEL:
                case LIR_OPCODE_FN_END:
                    break;
                case LIR_OPCODE_FN_BEGIN: {
                    // both fns are in ssa: a var of the caller stands in for the param, else the param is a copy
                    slice_t *params = op->output->value;
                    slice_t *args = call->second->value;
                    for (int k = 0; k < params->count; ++k) {
                        lir_var_t *param = params->take[k];
                        lir_operand_t *arg = args->take[k];
                        if (arg->assert_type == LIR_OPERAND_VAR && scalar_compatible(arg, param)) {
                            sp.vars[lir_var_id(callee, param)].forward = arg;
                        } else {
                            lir_operand_t *dst = clone_operand(&sp, operand_new(LIR_OPERAND_VAR, param));
                            push_op(&sp, block->operations, lir_op_move(dst, arg));
                        }
                    }
                    break;
                }
                case LIR_OPCODE_RETURN:
                    if (op->first && call->output) {
                        results[i] = end->preds->count == 1 ? call->output
                                                            : temp_var_operand(caller->module, lir_operand_type(call->output));
                        push_op(&sp, clones[i]->operations, lir_op_move(results[i], clone_operand(&sp, op->first)));
                    }
                    break;
                case LIR_OPCODE_LEA:
                    if (op->first->assert_type == LIR_OPERAND_STACK) {
                        lir_operand_t *dst = clone_operand(&sp, op->output);
                        push_op(&sp, clones[i]->operations, agg_lea(&sp, ((lir_stack_t *) op->first->value)->agg, dst));
                        break;
                    }
                    push_op(&sp, clones[i]->operations, new_op_like(&sp, op));
                    break;
                default:
                    push_op(&sp, clones[i]->operations, new_op_like(&sp, op));
                    break;
            }
        }
    }

    if (results[((basic_block_t *) end->preds->take[0])->id] && end->preds->count > 1) {
        slice_t *body = slice_new();
        for (int k = 0; k < end->preds->count; ++k) {
            slice_push(body, results[((basic_block_t *) end->preds->take[k])->id]->value);
        }
        push_op(&sp, post->operations,
                lir_op_new(LIR_OPCODE_PHI, operand_new(LIR_OPERAND_PHI_BODY, body), NULL, call->output));
    }
    linked_concat(post->operations, rest);
    push_op(&sp, block->operations, lir_op_bal(lir_label_operand(clones[0]->name, true)));

    post->succs = block->succs;
    for (int i = 0; i < post->succs->count; ++i) {
        slice_t *preds = ((basic_block_t *) post->succs->take[i])->preds;
        for (int k = 0; k < preds->count; ++k) {
            preds->take[k] = preds->take[k] == block ? post : preds->take[k]; // in its place, the phis go by it
        }
    }
    block->succs = slice_new();
    slice_push(block->succs, clones[0]);
    slice_push(clones[0]->preds, block);

    caller->asm_wide_vector |= callee->asm_wide_vector;
    return post;
}

void inline_asm(closure_t *c) {
    int sites = 0;
    slice_t *blocks = slice_new();
    arena_keep_begin(); // the assembler reads the ops of the insts and the names of the labels
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        slice_push(blocks, block);
        for (linked_node *node = block->operations->front; node != block->operations->rear;) {
            if (!((lir_op_t *) node->value)->asm_body) {
                node = node->succ;
                continue;
            }
            block = splice_asm(c, block, node, sites++, blocks);
            node = block->operations->front;
        }
    }
    arena_keep_end();
    if (sites == 0) {
        return;
    }

    c->blocks = blocks;
    for (int i = 0; i < blocks->count; ++i) {
        basic_block_t *block = blocks->take[i];
        block->id = i;
        lir_set_quick_op(block);
    }
    ssa_domers(c);
    recompute_live(c);
}
