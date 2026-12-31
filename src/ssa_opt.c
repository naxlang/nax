#include "ssa_opt.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/build/config.h"
#include "src/lir.h"
#include "src/register/register.h"
#include "src/agg_opt.h"
#include "src/lower/amd64_abi.h"
#include "src/lower/arm64_abi.h"
#include "src/ssa.h"
#include "utils/linked.h"
#include "utils/slice.h"
#include "utils/table.h"

// what the ops of a closure do with one var
typedef struct {
    int ndef; // how many ops define it
    int nuse; // how many operands read it
    lir_op_t *def; // the op that defines it, the last of them
    // the note of one pass, NULL between the passes
    union {
        lir_var_t *alias; // copy_propagate: the var it copies
        struct dead_op *pure; // remove_dead_ops: the pure op that alone makes it
    };
    // a var whose storage a `LEA VAR` takes the address of (`&x` of a scalar): a store through the address changes
    // it, a call that has the address may, with no op here defining it again. Every ident of the var.
    bool addressed;
} var_info_t;

/**
 * One for all the passes of ssa_opt: a pass that changes an op tells it (info_op, info_operand, info_var), one that
 * changes more than that marks it stale, and info_sync gathers it again for the next pass that reads it
 */
typedef struct {
    closure_t *c;
    var_info_t *vars; // by lir_var_id
    uint32_t cap;
    bool stale;
} info_t;

static void info_grow(info_t *info, uint32_t id) {
    uint32_t cap = info->cap * 2 > id ? info->cap * 2 : id + 64;
    info->vars = realloc(info->vars, cap * sizeof(var_info_t));
    memset(info->vars + info->cap, 0, (cap - info->cap) * sizeof(var_info_t));
    info->cap = cap;
}

// a pass may name a temp it made after info_new
static inline var_info_t *info_of(info_t *info, lir_var_t *v) {
    uint32_t id = lir_var_id(info->c, v);
    if (id >= info->cap) {
        info_grow(info, id);
    }
    return &info->vars[id];
}

static bool is_def(lir_var_t *v) {
    return (v->flag & FLAG(LIR_FLAG_DEF)) != 0;
}

// op names v n times more
static inline void info_var(info_t *info, lir_var_t *v, lir_op_t *op, int n) {
    var_info_t *vi = info_of(info, v);
    if (!is_def(v)) {
        vi->nuse += n;
        return;
    }
    vi->ndef += n;
    if (n > 0) {
        vi->def = op;
    } else if (vi->ndef > 0) {
        info->stale = true; // def may be the op that goes
    }
}

// op has the operand o n times more: 1 when it gets it, -1 when it loses it
static void info_operand(info_t *info, lir_operand_t *o, lir_op_t *op, int n) {
    if (!o) {
        return;
    }
    switch (o->assert_type) {
        case LIR_OPERAND_VAR:
            info_var(info, o->value, op, n);
            return;
        case LIR_OPERAND_INDIRECT_ADDR: {
            lir_indirect_addr_t *addr = o->value;
            if (addr->base && addr->base->assert_type == LIR_OPERAND_VAR) {
                info_var(info, addr->base->value, op, n);
            }
            if (addr->index && addr->index->assert_type == LIR_OPERAND_VAR) {
                info_var(info, addr->index->value, op, n);
            }
            return;
        }
        case LIR_OPERAND_ARGS: {
            slice_t *args = o->value;
            for (int i = 0; i < args->count; ++i) {
                info_operand(info, args->take[i], op, n);
            }
            return;
        }
        case LIR_OPERAND_PHI_BODY:
        case LIR_OPERAND_VARS:
        case LIR_OPERAND_PARAMS: {
            slice_t *vars = o->value;
            for (int i = 0; i < vars->count; ++i) {
                info_var(info, vars->take[i], op, n);
            }
            return;
        }
        default:
            return;
    }
}

// the closure has op n times more
static void info_op(info_t *info, lir_op_t *op, int n) {
    info_operand(info, op->output, op, n);
    info_operand(info, op->first, op, n);
    info_operand(info, op->second, op, n);
    info_operand(info, op->addend, op, n);
}

// the vars op names, into out after the ones it holds
static void op_vars_into(lir_op_t *op, slice_t *out) {
    lir_operand_vars(op->output, out);
    lir_operand_vars(op->first, out);
    lir_operand_vars(op->second, out);
    lir_operand_vars(op->addend, out);
}

// the vars named by an ident of one whose address a LEA VAR takes
static void info_mark_addressed(info_t *info) {
    closure_t *c = info->c;
    table_t *addressed = table_new();
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op->code == LIR_OPCODE_LEA && op->first && op->first->assert_type == LIR_OPERAND_VAR) {
                table_set(addressed, ((lir_var_t *) op->first->value)->old, (void *) 1);
            }
        }
    }
    slice_t *vars = slice_new();
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            vars->count = 0;
            op_vars_into(LINKED_VALUE(), vars);
            for (int j = 0; j < vars->count; ++j) {
                lir_var_t *v = vars->take[j];
                if (table_exist(addressed, v->old)) {
                    info_of(info, v)->addressed = true;
                }
            }
        }
    }
    slice_free(vars);
    table_free(addressed);
}

static void info_gather(info_t *info) {
    closure_t *c = info->c;
    bool addressed = false;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            info_op(info, op, 1);
            addressed |= op->code == LIR_OPCODE_LEA && op->first && op->first->assert_type == LIR_OPERAND_VAR;
        }
    }
    if (addressed) {
        info_mark_addressed(info);
    }
    info->stale = false;
}

// the numbers of the vars go up to c->var_count
static void info_clear(info_t *info) {
    uint32_t count = info->c->var_count + 1;
    memset(info->vars, 0, (count < info->cap ? count : info->cap) * sizeof(var_info_t));
}

static info_t *info_new(closure_t *c) {
    info_t *info = NEW(info_t);
    info->c = c;
    info->cap = c->var_count + 64;
    info->vars = calloc(info->cap, sizeof(var_info_t));
    info_gather(info);
    return info;
}

static void info_sync(info_t *info) {
    if (info->stale) {
        info_clear(info);
        info_gather(info);
    }
}

static void info_free(info_t *info) {
    free(info->vars);
    free(info);
}

// the op that makes the var's value, NULL unless it is an ssa_value
static lir_op_t *single_def(info_t *info, lir_var_t *v) {
    var_info_t *vi = info_of(info, v);
    return vi->ndef == 1 && !vi->addressed ? vi->def : NULL;
}

// the var holds the value its one def gives it wherever it is read: one op defines it and its address is not taken
static bool ssa_value(info_t *info, lir_var_t *v) {
    return single_def(info, v) != NULL;
}

// a var the operand names holds the value its def gave it (ssa_value), or the operand names none
static bool operand_ssa_value(info_t *info, lir_operand_t *o) {
    return o->assert_type != LIR_OPERAND_VAR || ssa_value(info, o->value);
}

// k is a map_imm_kind, never TYPE_BOOL: a bool is a u8
static bool reg_kind_ok(type_kind k) {
    return is_number(k) || is_vector(k) || k == TYPE_ANYPTR;
}

// one var can stand in for the other: the same register class, width and extension
static bool same_reg_class(lir_var_t *a, lir_var_t *b) {
    type_kind ka = a->type.map_imm_kind;
    type_kind kb = b->type.map_imm_kind;
    if (!reg_kind_ok(ka) || !reg_kind_ok(kb)) {
        return false;
    }
    if (is_vector(ka) || is_vector(kb)) {
        return ka == kb;
    }
    return type_kind_sizeof(ka) == type_kind_sizeof(kb) && type_kind_trans_alloc(ka) == type_kind_trans_alloc(kb) &&
           lir_same_extension(ka, kb);
}

static bool pinned(info_t *info, lir_var_t *v) {
    return info->c->stack_pins->count > 0 && table_exist(info->c->stack_pins, v->old);
}

static void rename_to(lir_var_t *v, lir_var_t *to) {
    v->ident = to->ident;
    v->old = to->old;
    v->id = to->id;
}

// the var a `MOVE src -> dst` or a `LEA [src + 0] -> dst` copies, NULL for any other op
static lir_var_t *copy_source(lir_op_t *op) {
    if (!op->output || op->output->assert_type != LIR_OPERAND_VAR || !op->first) {
        return NULL;
    }
    if (op->code == LIR_OPCODE_MOVE && op->first->assert_type == LIR_OPERAND_VAR) {
        return op->first->value;
    }
    if (op->code == LIR_OPCODE_LEA && op->first->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
        lir_indirect_addr_t *addr = op->first->value;
        if (addr->offset == 0 && !addr->index && addr->base && addr->base->assert_type == LIR_OPERAND_VAR) {
            return addr->base->value;
        }
    }
    return NULL;
}

static bool copy_propagate(info_t *info) {
    closure_t *c = info->c;
    slice_t *copies = slice_new(); // the vars that got an alias
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            lir_var_t *src = copy_source(op);
            if (!src) {
                continue;
            }
            lir_var_t *dst = op->output->value;
            if (lir_var_id(c, src) == lir_var_id(c, dst) || !ssa_value(info, dst) || !ssa_value(info, src)) {
                continue;
            }
            // a var that holds the address of a pinned aggregate keeps the pin
            if (pinned(info, dst) && !pinned(info, src)) {
                continue;
            }
            if (!same_reg_class(src, dst)) {
                continue;
            }
            info_of(info, dst)->alias = src;
            slice_push(copies, dst);
        }
    }
    if (copies->count == 0) {
        slice_free(copies);
        return false;
    }

    bool changed = false;
    slice_t *vars = slice_new();
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            vars->count = 0;
            op_vars_into(op, vars);
            for (int j = 0; j < vars->count; ++j) {
                lir_var_t *v = vars->take[j];
                if (is_def(v)) {
                    continue;
                }
                lir_var_t *to = info_of(info, v)->alias;
                for (int k = 0; to && k < 64; ++k) {
                    lir_var_t *next = info_of(info, to)->alias;
                    if (!next) {
                        break;
                    }
                    to = next;
                }
                if (to) {
                    info_of(info, v)->nuse--;
                    info_of(info, to)->nuse++;
                    rename_to(v, to);
                    changed = true;
                }
            }
        }
    }
    for (int i = 0; i < copies->count; ++i) {
        info_of(info, copies->take[i])->alias = NULL;
    }
    slice_free(copies);
    slice_free(vars);
    return changed;
}

// the bytes a memory operand reads or writes, 0 when it is not one scalar
static int64_t access_size(lir_indirect_addr_t *addr) {
    type_t t = addr->type;
    if (t.storage_kind != STORAGE_KIND_DIR) {
        return 0;
    }
    type_kind k = t.map_imm_kind;
    if (!(is_number(k) || k == TYPE_ANYPTR)) {
        return 0;
    }
    return type_kind_sizeof(k);
}

// the offset fits the instruction as the immediate, so folding it in costs no instruction
static bool offset_fits(int64_t off, int64_t size, bool lea) {
    if (BUILD_ARCH == ARCH_AMD64) {
        return off >= INT32_MIN && off <= INT32_MAX;
    }
    if (BUILD_ARCH == ARCH_RISCV64) {
        return off >= -2048 && off <= 2047;
    }
    if (lea) {
        return off >= 0 && off <= 4095;
    }
    if (off >= -256 && off <= 255) {
        return true;
    }
    return size > 0 && off >= 0 && off % size == 0 && off / size <= 4095;
}

static bool int_imm(lir_operand_t *o, int64_t *value) {
    if (!o || o->assert_type != LIR_OPERAND_IMM) {
        return false;
    }
    lir_imm_t *imm = o->value;
    if (!is_integer(imm->kind)) {
        return false;
    }
    *value = imm->int_value;
    return true;
}

static bool is_addr_var(lir_var_t *v) {
    type_kind k = v->type.map_imm_kind;
    return reg_kind_ok(k) && !is_float(k) && !is_vector(k) && type_kind_sizeof(k) == POINTER_SIZE;
}

// [t + off] where `t = LEA [b + k]` or `t = ADD b, k` addresses [b + k + off]
static bool fold_addr(info_t *info, lir_indirect_addr_t *addr, bool lea) {
    bool changed = false;
    for (int round = 0; round < 16; ++round) {
        if (!addr->base || addr->base->assert_type != LIR_OPERAND_VAR || addr->index) {
            break;
        }
        lir_var_t *base = addr->base->value;
        lir_op_t *def = single_def(info, base);
        if (!def || !def->first) {
            break;
        }
        lir_var_t *next = NULL;
        int64_t k = 0;
        if (def->code == LIR_OPCODE_LEA && def->first->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
            lir_indirect_addr_t *inner = def->first->value;
            if (inner->index || !inner->base || inner->base->assert_type != LIR_OPERAND_VAR) {
                break;
            }
            next = inner->base->value;
            k = inner->offset;
        } else if ((def->code == LIR_OPCODE_ADD || def->code == LIR_OPCODE_SUB) &&
                   def->first->assert_type == LIR_OPERAND_VAR && int_imm(def->second, &k) &&
                   def->output->assert_type == LIR_OPERAND_VAR) {
            next = def->first->value;
            if (!is_addr_var(next) || !is_addr_var(def->output->value)) {
                break;
            }
            if (def->code == LIR_OPCODE_SUB) {
                k = -k;
            }
        } else {
            break;
        }
        if (!ssa_value(info, next)) {
            break;
        }
        if (k > INT32_MAX || k < INT32_MIN) {
            break;
        }
        int64_t off = addr->offset + k;
        // arm64: an access reaches an offset below 16M with one add of its upper bits (src/native/arm64.c), so the
        // sole use of a def that needs two instructions itself (an offset or immediate beyond 4095) folds it in
        bool upper_add = BUILD_ARCH == ARCH_ARM64 && !lea && (k > 4095 || k < -4095) && off >= 0 && off < (1 << 24) &&
                         info_of(info, base)->nuse == 1;
        if (!upper_add && !offset_fits(off, access_size(addr), lea)) {
            break;
        }
        // the use moves from the def's output to its base
        info_of(info, base)->nuse--;
        info_of(info, next)->nuse++;
        rename_to(base, next);
        addr->offset = off;
        changed = true;
    }
    return changed;
}

static bool fold_operand(info_t *info, lir_operand_t *o, bool lea) {
    if (!o) {
        return false;
    }
    if (o->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
        return fold_addr(info, o->value, lea);
    }
    if (o->assert_type == LIR_OPERAND_ARGS) {
        bool changed = false;
        slice_t *args = o->value;
        for (int i = 0; i < args->count; ++i) {
            changed |= fold_operand(info, args->take[i], false);
        }
        return changed;
    }
    return false;
}

static bool fold_addresses(info_t *info) {
    bool changed = false;
    closure_t *c = info->c;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            bool lea = op->code == LIR_OPCODE_LEA;
            changed |= fold_operand(info, op->output, false);
            changed |= fold_operand(info, op->first, lea);
            changed |= fold_operand(info, op->second, false);
            changed |= fold_operand(info, op->addend, false);
        }
    }
    return changed;
}

// the compare branch that jumps when `a code b` is true (when) or false (!when)
static lir_opcode_t branch_of(lir_opcode_t code, bool when) {
    switch (code) {
        case LIR_OPCODE_SEE: return when ? LIR_OPCODE_BEE : LIR_OPCODE_BNE;
        case LIR_OPCODE_SNE: return when ? LIR_OPCODE_BNE : LIR_OPCODE_BEE;
        case LIR_OPCODE_SLT: return when ? LIR_OPCODE_BLT : LIR_OPCODE_BGE;
        case LIR_OPCODE_SLE: return when ? LIR_OPCODE_BLE : LIR_OPCODE_BGT;
        case LIR_OPCODE_SGT: return when ? LIR_OPCODE_BGT : LIR_OPCODE_BLE;
        case LIR_OPCODE_SGE: return when ? LIR_OPCODE_BGE : LIR_OPCODE_BLT;
        case LIR_OPCODE_USLT: return when ? LIR_OPCODE_BULT : LIR_OPCODE_BUGE;
        case LIR_OPCODE_USLE: return when ? LIR_OPCODE_BULE : LIR_OPCODE_BUGT;
        case LIR_OPCODE_USGT: return when ? LIR_OPCODE_BUGT : LIR_OPCODE_BULE;
        case LIR_OPCODE_USGE: return when ? LIR_OPCODE_BUGE : LIR_OPCODE_BULT;
        default: return 0;
    }
}

static bool bool_imm(lir_operand_t *o, bool *value) {
    if (!o || o->assert_type != LIR_OPERAND_IMM) {
        return false;
    }
    lir_imm_t *imm = o->value;
    if (imm->kind != TYPE_BOOL) {
        return false;
    }
    *value = imm->bool_value;
    return true;
}

static bool reg_or_imm(lir_operand_t *o) {
    return o && (o->assert_type == LIR_OPERAND_VAR || o->assert_type == LIR_OPERAND_IMM);
}

// the var and the bool a `BEE/BNE v, k` (either order) tests, NULL for another op
static lir_var_t *bool_branch_test(lir_op_t *op, bool *k) {
    if (!op || (op->code != LIR_OPCODE_BEE && op->code != LIR_OPCODE_BNE)) {
        return NULL;
    }
    if (bool_imm(op->first, k) && op->second && op->second->assert_type == LIR_OPERAND_VAR) {
        return op->second->value;
    }
    if (bool_imm(op->second, k) && op->first && op->first->assert_type == LIR_OPERAND_VAR) {
        return op->first->value;
    }
    return NULL;
}

static char *branch_label(lir_op_t *op) {
    if (!op || !op->output || op->output->assert_type != LIR_OPERAND_SYMBOL_LABEL) {
        return NULL;
    }
    return ((lir_symbol_label_t *) op->output->value)->ident;
}

// the ops of a block after its label: `n` of them, the first in *ops
static int block_body(basic_block_t *block, lir_op_t **ops, int max) {
    linked_node *node = linked_first(block->operations);
    if (!node || !node->value || OP(node)->code != LIR_OPCODE_LABEL) {
        return -1;
    }
    int n = 0;
    for (node = node->succ; node && node->value; node = node->succ) {
        if (n == max) {
            return -1;
        }
        ops[n++] = OP(node);
    }
    return n;
}

static basic_block_t *succ_named(basic_block_t *block, char *label) {
    for (int i = 0; label && i < block->succs->count; ++i) {
        basic_block_t *s = block->succs->take[i];
        if (str_equal(s->name, label)) {
            return s;
        }
    }
    return NULL;
}

/**
 * The value the bool `v` has whenever `from` goes on to `to`: 1 true, 0 false, -1 not known. `from` tests `v` and
 * branches to `to` on one outcome only, or is an empty `LABEL; BAL to` every one of whose preds knows the same.
 */
static int known_on_edge(lir_var_t *v, basic_block_t *from, basic_block_t *to, int depth) {
    if (depth > 8) {
        return -1;
    }
    lir_op_t *ops[3];
    int n = block_body(from, ops, 3);
    if (n == 1 && ops[0]->code == LIR_OPCODE_BAL) {
        if (from->preds->count == 0) {
            return -1;
        }
        int known = -1;
        for (int i = 0; i < from->preds->count; ++i) {
            int k = known_on_edge(v, from->preds->take[i], from, depth + 1);
            if (k < 0 || (known >= 0 && k != known)) {
                return -1;
            }
            known = k;
        }
        return known;
    }
    // from is a pred: it ends in a BAL, after its branch if it has one
    linked_node *end = linked_last(from->operations);
    lir_op_t *bal = OP(end);
    lir_op_t *test = OP(end->prev);
    bool k;
    lir_var_t *t = bool_branch_test(test, &k);
    if (!t || !str_equal(t->ident, v->ident)) {
        return -1;
    }
    bool taken = str_equal(branch_label(test), to->name);
    bool falls = str_equal(branch_label(bal), to->name);
    if (taken == falls) {
        return -1;
    }
    // BEE v, k is taken when v == k, BNE v, k when v != k
    bool eq = test->code == LIR_OPCODE_BEE;
    return taken == eq ? k : !k;
}

/**
 * A block on the edge from -> to that only jumps on to `to`: the edge was critical, `from` branches two ways and `to`
 * is reached from more than one block. The register allocator puts the moves of an edge in the block at one end of
 * it, so an edge into a block with other preds must leave a block with no other succ: here, the new one.
 */
static void split_edge(closure_t *c, basic_block_t *from, basic_block_t *to) {
    lir_op_t *label_op = lir_op_local_label(c);
    char *ident = ((lir_symbol_label_t *) label_op->output->value)->ident;
    basic_block_t *mid = lir_new_block(ident, c->blocks->count);
    slice_push(c->blocks, mid);
    linked_push(mid->operations, label_op);
    linked_push(mid->operations, lir_op_bal(lir_label_operand(to->name, true)));

    slice_push(mid->preds, from);
    slice_push(mid->succs, to);
    for (int i = 0; i < from->succs->count; ++i) {
        if (from->succs->take[i] == to) {
            from->succs->take[i] = mid;
        }
    }
    for (int i = 0; i < to->preds->count; ++i) {
        if (to->preds->take[i] == from) {
            to->preds->take[i] = mid;
        }
    }

    LINKED_FOR(from->operations) {
        lir_op_t *op = LINKED_VALUE();
        if ((op->code == LIR_OPCODE_BAL || lir_op_branch(op)) && str_equal(branch_label(op), to->name)) {
            lir_operand_t *label = lir_label_operand(mid->name, true);
            label->pos = op->output->pos;
            op->output = label;
        }
    }
}

// `p = PHI(...); a branch; BAL`: a join thread_phi_branches looks at, ops its three ops
static bool phi_join(basic_block_t *block, lir_op_t **ops) {
    return block_body(block, ops, 3) == 3 && ops[0]->code == LIR_OPCODE_PHI && ops[2]->code == LIR_OPCODE_BAL;
}

static bool has_phi_join(closure_t *c) {
    lir_op_t *ops[4];
    for (int i = 0; i < c->blocks->count; ++i) {
        if (phi_join(c->blocks->take[i], ops)) {
            return true;
        }
    }
    return false;
}

/**
 * `a && b` and `a || b` join in a block `p = PHI(...); BEE p, k -> X; BAL Y`. A pred that only gets there when the
 * value it brings is known, the edge a test of that value took, goes straight to X or Y, which the phi's value would
 * have chosen. Then the join keeps the pred whose compare made the value, its phi is that value and the branch tests
 * the compare: `cmp; b.ne` in place of `cmp; cset; cbz`. A target with phis of its own is left, the pred would have to
 * bring them values.
 */
static bool thread_phi_branches(info_t *info) {
    closure_t *c = info->c;
    bool changed = false;
    slice_t *gone = slice_new(); // the vars a phi does not read any more, counted out for the next round
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *join = c->blocks->take[i];
        lir_op_t *ops[4];
        if (!phi_join(join, ops)) {
            continue;
        }
        lir_op_t *phi = ops[0];
        bool k;
        lir_var_t *test = bool_branch_test(ops[1], &k);
        if (!test || !phi->output || phi->output->assert_type != LIR_OPERAND_VAR ||
            !phi->first || phi->first->assert_type != LIR_OPERAND_PHI_BODY) {
            continue;
        }
        lir_var_t *p = phi->output->value;
        if (!str_equal(test->ident, p->ident) || info_of(info, p)->nuse != 1) {
            continue;
        }
        basic_block_t *x = succ_named(join, branch_label(ops[1]));
        basic_block_t *y = succ_named(join, branch_label(ops[2]));
        if (!x || !y || x == y) {
            continue;
        }
        slice_t *body = phi->first->value;
        for (int at = join->preds->count - 1; at >= 0 && join->preds->count > 1; --at) {
            basic_block_t *pred = join->preds->take[at];
            lir_op_t *pops[2];
            if (pred->succs->count != 1 || block_body(pred, pops, 2) < 1) {
                continue;
            }
            lir_op_t *jump = OP(linked_last(pred->operations));
            if (jump->code != LIR_OPCODE_BAL || !str_equal(branch_label(jump), join->name)) {
                continue;
            }
            int known = known_on_edge(body->take[at], pred, join, 0);
            lir_op_t *made = single_def(info, body->take[at]);
            bool constant;
            if (known < 0 && made && made->code == LIR_OPCODE_MOVE && bool_imm(made->first, &constant)) {
                known = constant;
            }
            if (known < 0) {
                continue;
            }
            // BEE p, k goes to x when p == k
            bool to_x = (ops[1]->code == LIR_OPCODE_BEE) == ((bool) known == k);
            basic_block_t *target = to_x ? x : y;
            // the op after the LABEL
            linked_node *second = linked_first(target->operations)->succ;
            if (target == join || (second && second->value && OP(second)->code == LIR_OPCODE_PHI)) {
                continue;
            }
            lir_operand_t *label = lir_label_operand(target->name, true);
            label->pos = jump->output->pos;
            jump->output = label;
            pred->succs->take[0] = target;
            slice_push(target->preds, pred);
            slice_remove(join->preds, at);
            slice_push(gone, slice_remove(body, at));
            // the join still branches to the target, which now has other preds too
            for (int s = 0; s < join->succs->count; ++s) {
                if (join->succs->take[s] == target) {
                    split_edge(c, join, target);
                    break;
                }
            }
            changed = true;
        }
        if (join->preds->count == 1 && body->count == 1) {
            // the one value left: a copy
            phi->code = LIR_OPCODE_MOVE;
            phi->first = lir_reset_operand(operand_new(LIR_OPERAND_VAR, body->take[0]), LIR_FLAG_FIRST);
        }
    }
    for (int i = 0; i < gone->count; ++i) {
        info_var(info, gone->take[i], NULL, -1);
    }
    slice_free(gone);
    return changed;
}

/**
 * The memory a compare reads is loaded where the compare is, into vars, so the compare can be made again elsewhere
 * from them: a store after it cannot change what it saw.
 */
static void load_compared(info_t *info, lir_op_t *def) {
    closure_t *c = info->c;
    if (def->first->assert_type != LIR_OPERAND_INDIRECT_ADDR && def->second->assert_type != LIR_OPERAND_INDIRECT_ADDR) {
        return;
    }
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            if (LINKED_VALUE() != def) {
                continue;
            }
            lir_operand_t **slots[2] = {&def->first, &def->second};
            uint8_t pos[2] = {LIR_FLAG_FIRST, LIR_FLAG_SECOND};
            for (int k = 0; k < 2; ++k) {
                lir_operand_t *o = *slots[k];
                if (o->assert_type != LIR_OPERAND_INDIRECT_ADDR) {
                    continue;
                }
                lir_operand_t *temp = temp_var_operand_with_alloc(c->module, lir_operand_type(o));
                lir_op_t *load = lir_op_move(temp, o);
                linked_insert_before(block->operations, node, load);
                info_op(info, load, 1);
                info_operand(info, o, def, -1);
                *slots[k] = lir_reset_operand(temp, pos[k]);
                info_operand(info, *slots[k], def, 1);
            }
            return;
        }
    }
}

/**
 * `t = a < b; BEE false, t -> L` jumps when a >= b. A compare of registers and immediates is computed again at the
 * branch, ssa vars hold the same value there; what a compare reads from memory is loaded where it is first. Float
 * compares are left: not (a < b) is not a >= b with a NaN.
 */
static bool fuse_branch(info_t *info, lir_op_t *op) {
    if (op->code != LIR_OPCODE_BEE && op->code != LIR_OPCODE_BNE) {
        return false;
    }
    bool k;
    lir_operand_t *test;
    if (bool_imm(op->first, &k) && op->second && op->second->assert_type == LIR_OPERAND_VAR) {
        test = op->second;
    } else if (bool_imm(op->second, &k) && op->first && op->first->assert_type == LIR_OPERAND_VAR) {
        test = op->first;
    } else {
        return false;
    }
    // jump when the var is true
    bool when = (op->code == LIR_OPCODE_BEE) == k;

    lir_var_t *t = test->value;
    for (int round = 0; round < 8; ++round) {
        if (info_of(info, t)->nuse != 1) {
            return false;
        }
        lir_op_t *def = single_def(info, t);
        if (!def) {
            return false;
        }
        bool x;
        // t = NOT v as `XOR v, true`
        if (def->code == LIR_OPCODE_XOR && def->first && def->first->assert_type == LIR_OPERAND_VAR &&
            bool_imm(def->second, &x) && x && ((lir_var_t *) def->first->value)->type.map_imm_kind ==
                                                       ((lir_var_t *) def->output->value)->type.map_imm_kind) {
            t = def->first->value;
            when = !when;
            continue;
        }
        lir_opcode_t code = branch_of(def->code, when);
        if (!code || !(reg_or_imm(def->first) || def->first->assert_type == LIR_OPERAND_INDIRECT_ADDR) ||
            !(reg_or_imm(def->second) || def->second->assert_type == LIR_OPERAND_INDIRECT_ADDR)) {
            return false;
        }
        if (def->first->assert_type == LIR_OPERAND_IMM && def->second->assert_type == LIR_OPERAND_IMM) {
            return false;
        }
        // the compare is made again at the branch: what it reads must be the same there
        if (!operand_ssa_value(info, def->first) || !operand_ssa_value(info, def->second)) {
            return false;
        }
        if (is_float(lir_operand_type(def->first).map_imm_kind) ||
            is_float(lir_operand_type(def->second).map_imm_kind)) {
            return false;
        }
        load_compared(info, def);
        info_op(info, op, -1);
        op->code = code;
        op->first = lir_reset_operand(def->first, LIR_FLAG_FIRST);
        op->second = lir_reset_operand(def->second, LIR_FLAG_SECOND);
        info_op(info, op, 1);
        return true;
    }
    return false;
}

static bool fuse_branches(info_t *info) {
    bool changed = false;
    closure_t *c = info->c;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        // a block ends in a BAL, a conditional branch is the op before it (block->last_op is not set yet)
        linked_node *last = linked_last(block->operations);
        if (last->prev && last->prev->value && fuse_branch(info, OP(last->prev))) {
            changed = true;
        }
    }
    return changed;
}

/**
 * `0.0 as f32`: an FTRUNC of an f64 immediate is the move of the f32 immediate, as an f32 literal is. An integer
 * literal that is cast takes the type it is cast to in infer, so it makes no conversion op.
 */
static bool fold_conversions(closure_t *c) {
    bool changed = false;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op->code != LIR_OPCODE_FTRUNC || op->first->assert_type != LIR_OPERAND_IMM ||
                op->output->assert_type != LIR_OPERAND_VAR) {
                continue;
            }
            lir_imm_t *imm = op->first->value;
            assert(imm->kind == TYPE_FLOAT64 || imm->kind == TYPE_FLOAT);
            op->first = lir_reset_operand(float32_operand((float) imm->f64_value), LIR_FLAG_FIRST);
            op->code = LIR_OPCODE_MOVE;
            changed = true;
        }
    }
    return changed;
}

// an op that takes an integer immediate for its second operand on every arch
static bool takes_imm_second(lir_op_t *op) {
    return lir_op_branch_cmp(op) || op->code == LIR_OPCODE_SEE || op->code == LIR_OPCODE_SNE ||
           op->code == LIR_OPCODE_SLT || op->code == LIR_OPCODE_SLE || op->code == LIR_OPCODE_SGT ||
           op->code == LIR_OPCODE_SGE || op->code == LIR_OPCODE_USLT || op->code == LIR_OPCODE_USLE ||
           op->code == LIR_OPCODE_USGT || op->code == LIR_OPCODE_USGE || op->code == LIR_OPCODE_ADD ||
           op->code == LIR_OPCODE_SUB;
}

// `CLV t; MOVE t -> [mem]`: the store of a zero, which lowering makes one of the zero register (a field of a struct
// literal that the scalar replacement made a var and copies into place)
static bool store_zeros(info_t *info) {
    bool changed = false;
    closure_t *c = info->c;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op->code != LIR_OPCODE_MOVE || !op->first || op->first->assert_type != LIR_OPERAND_VAR ||
                !op->output || op->output->assert_type != LIR_OPERAND_INDIRECT_ADDR) {
                continue;
            }
            lir_var_t *v = op->first->value;
            lir_op_t *def = single_def(info, v);
            if (!def || def->code != LIR_OPCODE_CLV || def->output->assert_type != LIR_OPERAND_VAR) {
                continue;
            }
            type_kind k = v->type.map_imm_kind;
            lir_operand_t *zero = NULL;
            if (k == TYPE_FLOAT32) {
                zero = float32_operand(0.0f);
            } else if (k == TYPE_FLOAT64 || k == TYPE_FLOAT) {
                zero = float_operand(0.0);
                ((lir_imm_t *) zero->value)->kind = k;
            } else if (is_integer(k)) {
                zero = integer_operand(0, k);
            } else {
                continue;
            }
            info_of(info, v)->nuse--;
            op->first = lir_reset_operand(zero, LIR_FLAG_FIRST);
            changed = true;
        }
    }
    return changed;
}

// an integer immediate, or a var made by moving one
static bool known_int(info_t *info, lir_operand_t *o, int64_t *value) {
    if (int_imm(o, value)) {
        return true;
    }
    if (!o || o->assert_type != LIR_OPERAND_VAR) {
        return false;
    }
    lir_op_t *def = single_def(info, o->value);
    return def && def->code == LIR_OPCODE_MOVE && int_imm(def->first, value);
}

static bool word_var(lir_operand_t *o, int size) {
    if (!o || o->assert_type != LIR_OPERAND_VAR) {
        return false;
    }
    type_kind k = ((lir_var_t *) o->value)->type.map_imm_kind;
    return is_integer(k) && type_kind_sizeof(k) == size;
}

/**
 * A multiply of an integer of 4 or 8 bytes by a power of two is a shift left, by one a move, as compilers make it: the
 * `len * @sizeof(T)` of a vec's push and the like would take a register for the constant and the multiplier's three
 * cycles in front of the store.
 */
static bool reduce_muls(info_t *info) {
    bool changed = false;
    closure_t *c = info->c;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            int size = op->code == LIR_OPCODE_MUL && word_var(op->output, 4) ? 4 : 8;
            if (op->code != LIR_OPCODE_MUL || !word_var(op->output, size)) {
                continue;
            }
            lir_operand_t *x = NULL;
            int64_t v = 0;
            if (word_var(op->first, size) && known_int(info, op->second, &v)) {
                x = op->first;
            } else if (word_var(op->second, size) && known_int(info, op->first, &v)) {
                x = op->second;
            } else {
                continue;
            }
            if (v <= 0 || (v & (v - 1)) != 0 || (size == 4 && v > INT32_MAX)) {
                continue;
            }
            int shift = __builtin_ctzll((uint64_t) v);
            info_operand(info, x == op->first ? op->second : op->first, op, -1);
            if (shift == 0) {
                op->code = LIR_OPCODE_MOVE;
                op->first = lir_reset_operand(x, LIR_FLAG_FIRST);
                op->second = NULL;
            } else {
                op->code = LIR_OPCODE_USHL;
                op->first = lir_reset_operand(x, LIR_FLAG_FIRST);
                op->second = lir_reset_operand(int_operand(shift), LIR_FLAG_SECOND);
            }
            changed = true;
        }
    }
    return changed;
}

// `out = code first, second` in front of node, out a new var of first's type
static lir_operand_t *insert_op(info_t *info, basic_block_t *block, linked_node *node, lir_opcode_t code,
                                lir_operand_t *first, lir_operand_t *second) {
    lir_operand_t *out = temp_var_operand_with_alloc(info->c->module, lir_operand_type(first));
    lir_op_t *op = lir_op_new(code, first, second, out);
    linked_insert_before(block->operations, node, op);
    info_op(info, op, 1);
    return lir_reset_operand(out, LIR_FLAG_FIRST);
}

// a 64 bit integer var, or a 32 bit one where the ops of 32 bit vars are 32 bit instructions (riscv64 shifts the
// whole register)
static bool div_var(lir_operand_t *o) {
    if (!o || o->assert_type != LIR_OPERAND_VAR) {
        return false;
    }
    type_kind k = ((lir_var_t *) o->value)->type.map_imm_kind;
    int size = is_integer(k) ? type_kind_sizeof(k) : 0;
    return size == 8 || (size == 4 && BUILD_ARCH != ARCH_RISCV64);
}

static lir_operand_t *insert_as(info_t *info, basic_block_t *block, linked_node *node, lir_opcode_t code,
                                lir_operand_t *first, lir_operand_t *second, type_kind k) {
    lir_operand_t *out = temp_var_operand_with_alloc(info->c->module, type_kind_new(k));
    lir_op_t *op = lir_op_new(code, first, second, out);
    linked_insert_before(block->operations, node, op);
    info_op(info, op, 1);
    return lir_reset_operand(out, LIR_FLAG_FIRST);
}

/**
 * The least m = floor(2^p / d) + 1 of 64 bits with floor(n * m / 2^p) = floor(n / d) for every n of `bits` bits, p from
 * `from` on, 0 when there is none. That holds when m * d is at most 2^(p - bits) over 2^p (Hacker's Delight, 10-9)
 */
static uint64_t div_magic(uint64_t d, int bits, int from, int *p) {
    for (int s = 0; s < 64 && from + s < 128; ++s) {
        unsigned __int128 q = (~(unsigned __int128) 0 >> (128 - (from + s))) / d + 1; // d is no power of two
        if (q >> 64) {
            return 0;
        }
        // m * d - 2^p, in 1..d
        uint64_t over = (uint64_t) (q * d - ((unsigned __int128) 1 << (from + s)));
        int room = from + s - bits;
        if (room >= 64 || (room >= 0 && over <= (uint64_t) 1 << room)) {
            *p = from + s;
            return (uint64_t) q;
        }
    }
    return 0;
}

// n / d in front of node, n a var of 64 bits that holds an integer of `bits` bits
static lir_operand_t *insert_div(info_t *info, basic_block_t *block, linked_node *node, lir_operand_t *n, uint64_t d,
                                 int bits, bool sign) {
#define INSERT(code, a, b) insert_op(info, block, node, code, a, b)
    type_kind k = lir_operand_type(n).map_imm_kind;
    int p = 0;
    if ((d & (d - 1)) == 0) {
        int shift = __builtin_ctzll(d);
        if (sign) {
            // d - 1 when n < 0, else 0: the sign spread over the word, its low bits
            lir_operand_t *bias = INSERT(LIR_OPCODE_USHR, INSERT(LIR_OPCODE_SSHR, n, int_operand(63)), int_operand(64 - shift));
            return INSERT(LIR_OPCODE_SSHR, INSERT(LIR_OPCODE_ADD, n, bias), int_operand(shift));
        }
        return INSERT(LIR_OPCODE_USHR, n, int_operand(shift));
    }
    if (sign) {
        // |n| has a bit less; the quotient of n < 0 is rounded down, one more is the one rounded to zero
        lir_operand_t *q;
        uint64_t m = bits < 64 ? div_magic(d, bits - 1, bits, &p) : 0;
        if (m && !(m >> bits)) {
            q = INSERT(LIR_OPCODE_MUL, n, integer_operand((int64_t) m, k));
            q = INSERT(LIR_OPCODE_SSHR, q, int_operand(p));
        } else {
            m = div_magic(d, bits - 1, 64, &p);
            assert(m);
            q = insert_as(info, block, node, LIR_OPCODE_SMULH, integer_operand((int64_t) m, k), n, k);
            if (m >> 63) {
                q = INSERT(LIR_OPCODE_ADD, q, n); // m was taken as m - 2^64
            }
            if (p > 64) {
                q = INSERT(LIR_OPCODE_SSHR, q, int_operand(p - 64));
            }
        }
        return INSERT(LIR_OPCODE_ADD, q, INSERT(LIR_OPCODE_USHR, n, int_operand(63)));
    }
    if (bits < 64) {
        uint64_t m = div_magic(d, bits, bits, &p);
        if (m && bits + 64 - __builtin_clzll(m) <= 64) {
            return INSERT(LIR_OPCODE_USHR, INSERT(LIR_OPCODE_MUL, n, integer_operand((int64_t) m, k)), int_operand(p));
        }
    }
    uint64_t m = div_magic(d, bits, 64, &p);
    if (!m && (d & 1) == 0) {
        int even = __builtin_ctzll(d);
        n = INSERT(LIR_OPCODE_USHR, n, int_operand(even));
        m = div_magic(d >> even, bits - even, 64, &p);
        assert(m);
    }
    if (m) {
        lir_operand_t *q = insert_as(info, block, node, LIR_OPCODE_UMULH, integer_operand((int64_t) m, k), n, k);
        return p > 64 ? INSERT(LIR_OPCODE_USHR, q, int_operand(p - 64)) : q;
    }
    // m has 65 bits: with q = n * (m - 2^64) / 2^64, n * m / 2^p is (q + n) / 2^(p - 64), a sum of 65 bits
    int s = 64 - __builtin_clzll(d);
    m = (uint64_t) ((((unsigned __int128) 1 << 64) << s) / d) + 1;
    lir_operand_t *q = insert_as(info, block, node, LIR_OPCODE_UMULH, integer_operand((int64_t) m, k), n, k);
    lir_operand_t *half = INSERT(LIR_OPCODE_USHR, INSERT(LIR_OPCODE_SUB, n, q), int_operand(1));
    return INSERT(LIR_OPCODE_USHR, INSERT(LIR_OPCODE_ADD, half, q), int_operand(s - 1));
#undef INSERT
}

/**
 * A divide or a remainder of an integer by a constant, as compilers make it: an x86 idiv takes tens of cycles. By a power
 * of two it is shifts and masks. Unsigned, the quotient is a shift and the remainder the low bits. Signed, the quotient
 * rounds toward zero: x + (k - 1 when x < 0) shifted right; the remainder is x less that sum with its low bits cleared.
 * By another constant it is a multiply by 2^p / d and a shift (Granlund and Montgomery), and the remainder x less the
 * quotient times d; both of one x take one multiply. Integers of less than 64 bits are computed in words.
 */
static bool reduce_divs(info_t *info) {
    bool changed = false;
    closure_t *c = info->c;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op->code != LIR_OPCODE_UDIV && op->code != LIR_OPCODE_UREM && op->code != LIR_OPCODE_SDIV &&
                op->code != LIR_OPCODE_SREM) {
                continue;
            }
            int64_t v = 0;
            type_kind k = op->output ? lir_operand_type(op->output).map_imm_kind : TYPE_UNKNOWN;
            int bits = is_integer(k) ? (int) type_kind_sizeof(k) * 8 : 0;
            if (bits == 0 || !word_var(op->output, bits / 8) || !word_var(op->first, bits / 8) ||
                !known_int(info, op->second, &v) || v < 2) {
                continue;
            }
            bool sign = op->code == LIR_OPCODE_SDIV || op->code == LIR_OPCODE_SREM;
            bool rem = op->code == LIR_OPCODE_UREM || op->code == LIR_OPCODE_SREM;
            if (bits < 64 && v >> (sign ? bits - 1 : bits)) {
                continue;
            }
            lir_operand_t *x = op->first;
            info_op(info, op, -1);
            // the masks are 32 bit immediates
            if ((v & (v - 1)) != 0 || v > ((int64_t) 1 << 31) || !div_var(op->first)) {
                type_kind word = sign ? TYPE_INT64 : TYPE_UINT64;
                if (bits < 64) {
                    x = insert_as(info, block, node, sign ? LIR_OPCODE_SEXT : LIR_OPCODE_UEXT, x, NULL, word);
                }
                lir_operand_t *q = insert_div(info, block, node, x, (uint64_t) v, bits, sign);
                if (rem) {
                    lir_operand_t *whole = insert_op(info, block, node, LIR_OPCODE_MUL, q, integer_operand(v, word));
                    op->code = LIR_OPCODE_SUB;
                    op->first = lir_reset_operand(x, LIR_FLAG_FIRST);
                    op->second = lir_reset_operand(whole, LIR_FLAG_SECOND);
                    if (bits < 64) {
                        q = insert_op(info, block, node, LIR_OPCODE_SUB, op->first, op->second);
                    }
                }
                if (bits < 64 || !rem) {
                    op->code = bits < 64 ? LIR_OPCODE_TRUNC : LIR_OPCODE_MOVE;
                    op->first = lir_reset_operand(q, LIR_FLAG_FIRST);
                    op->second = NULL;
                }
                info_op(info, op, 1);
                changed = true;
                continue;
            }
            int shift = __builtin_ctzll((uint64_t) v);
            if (op->code == LIR_OPCODE_UDIV) {
                op->code = LIR_OPCODE_USHR;
                op->second = lir_reset_operand(int_operand(shift), LIR_FLAG_SECOND);
            } else if (op->code == LIR_OPCODE_UREM) {
                op->code = LIR_OPCODE_AND;
                op->second = lir_reset_operand(integer_operand(v - 1, k), LIR_FLAG_SECOND);
            } else {
                // k - 1 when x < 0, else 0: the sign spread over the word, its low bits
                lir_operand_t *bias =
                        shift == 1 ? x : insert_op(info, block, node, LIR_OPCODE_SSHR, x, int_operand(bits - 1));
                bias = insert_op(info, block, node, LIR_OPCODE_USHR, bias, int_operand(bits - shift));
                lir_operand_t *sum = insert_op(info, block, node, LIR_OPCODE_ADD, x, bias);
                if (op->code == LIR_OPCODE_SDIV) {
                    op->code = LIR_OPCODE_SSHR;
                    op->first = sum;
                    op->second = lir_reset_operand(int_operand(shift), LIR_FLAG_SECOND);
                } else {
                    lir_operand_t *low = insert_op(info, block, node, LIR_OPCODE_AND, sum, integer_operand(-v, k));
                    op->code = LIR_OPCODE_SUB;
                    op->first = lir_reset_operand(x, LIR_FLAG_FIRST);
                    op->second = lir_reset_operand(low, LIR_FLAG_SECOND);
                }
            }
            info_op(info, op, 1);
            changed = true;
        }
    }
    return changed;
}

/**
 * A var made by moving an integer immediate is the immediate where an op takes one for its second operand: a
 * compare, a compare branch, an add or a sub. Lower loads one that does not fit the instruction again, next to it.
 */
static bool propagate_imm(info_t *info) {
    bool changed = false;
    closure_t *c = info->c;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (!takes_imm_second(op) || !op->second || op->second->assert_type != LIR_OPERAND_VAR ||
                !op->first || op->first->assert_type != LIR_OPERAND_VAR) {
                continue;
            }
            lir_var_t *v = op->second->value;
            lir_op_t *def = single_def(info, v);
            if (!def || def->code != LIR_OPCODE_MOVE || def->first->assert_type != LIR_OPERAND_IMM) {
                continue;
            }
            lir_imm_t *imm = def->first->value;
            type_kind k = v->type.map_imm_kind;
            if (!is_integer(imm->kind) || !is_integer(k) || type_kind_sizeof(imm->kind) != type_kind_sizeof(k)) {
                continue;
            }
            info_of(info, v)->nuse--;
            op->second = lir_reset_operand(integer_operand(imm->int_value, k), LIR_FLAG_SECOND);
            changed = true;
        }
    }
    return changed | store_zeros(info);
}

// the var holds an address in the frame: a LEA of a stack slot, or an offset from one
static bool frame_address(info_t *info, lir_var_t *v) {
    for (int round = 0; round < 8; ++round) {
        lir_op_t *def = single_def(info, v);
        if (!def || def->code != LIR_OPCODE_LEA || !def->first) {
            return false;
        }
        if (def->first->assert_type == LIR_OPERAND_STACK) {
            return true;
        }
        if (def->first->assert_type != LIR_OPERAND_INDIRECT_ADDR) {
            return false;
        }
        lir_indirect_addr_t *addr = def->first->value;
        if (addr->index || !addr->base || addr->base->assert_type != LIR_OPERAND_VAR) {
            return false;
        }
        v = addr->base->value;
    }
    return false;
}

// an op that computes its output from its operands alone (MOVE and LEA aside, which pure_op looks at more closely)
static bool computes(lir_opcode_t code) {
    switch (code) {
        case LIR_OPCODE_ADD:
        case LIR_OPCODE_SUB:
        case LIR_OPCODE_MUL:
        case LIR_OPCODE_UMULH:
        case LIR_OPCODE_SMULH:
        case LIR_OPCODE_AND:
        case LIR_OPCODE_OR:
        case LIR_OPCODE_XOR:
        case LIR_OPCODE_USHL:
        case LIR_OPCODE_USHR:
        case LIR_OPCODE_SSHR:
        case LIR_OPCODE_NOT:
        case LIR_OPCODE_NEG:
        case LIR_OPCODE_SLT:
        case LIR_OPCODE_SLE:
        case LIR_OPCODE_SGT:
        case LIR_OPCODE_SGE:
        case LIR_OPCODE_SEE:
        case LIR_OPCODE_SNE:
        case LIR_OPCODE_USLT:
        case LIR_OPCODE_USLE:
        case LIR_OPCODE_USGT:
        case LIR_OPCODE_USGE:
        case LIR_OPCODE_UEXT:
        case LIR_OPCODE_SEXT:
        case LIR_OPCODE_TRUNC:
        case LIR_OPCODE_FTRUNC:
        case LIR_OPCODE_FEXT:
        case LIR_OPCODE_SITOF:
        case LIR_OPCODE_UITOF:
        case LIR_OPCODE_CLV:
        case LIR_OPCODE_SELECT:
        case LIR_OPCODE_FMIN:
        case LIR_OPCODE_FMAX:
            return true;
        default:
            return false;
    }
}

static bool pure_op(info_t *info, lir_op_t *op) {
    if (!op->output || op->output->assert_type != LIR_OPERAND_VAR) {
        return false;
    }
    switch (op->code) {
        case LIR_OPCODE_MOVE:
            // a load from a bad address faults, the program sees that; a load from the frame does not
            if (op->first && op->first->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
                lir_indirect_addr_t *addr = op->first->value;
                return !addr->index && addr->base && addr->base->assert_type == LIR_OPERAND_VAR &&
                       frame_address(info, addr->base->value);
            }
            return op->first && op->first->assert_type != LIR_OPERAND_SYMBOL_VAR &&
                   op->first->assert_type != LIR_OPERAND_SYMBOL_TLS;
        case LIR_OPCODE_LEA:
            return op->first && op->first->assert_type == LIR_OPERAND_INDIRECT_ADDR;
        case LIR_OPCODE_PHI:
            return true;
        default:
            break;
    }
    if (!computes(op->code)) {
        return false;
    }
    // a memory operand is a load
    lir_operand_t *ins[] = {op->first, op->second, op->addend};
    for (int i = 0; i < 3; ++i) {
        lir_operand_t *o = ins[i];
        if (o && (o->assert_type == LIR_OPERAND_INDIRECT_ADDR || o->assert_type == LIR_OPERAND_SYMBOL_VAR ||
                  o->assert_type == LIR_OPERAND_SYMBOL_TLS || o->assert_type == LIR_OPERAND_STACK)) {
            return false;
        }
    }
    return true;
}

// the op reads a stack slot itself, not only through a var
static bool reads_stack(lir_op_t *op) {
    lir_operand_t *ins[] = {op->first, op->second, op->addend};
    for (int i = 0; i < 3; ++i) {
        lir_operand_t *o = ins[i];
        if (!o) {
            continue;
        }
        if (o->assert_type == LIR_OPERAND_STACK) {
            return true;
        }
        if (o->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
            lir_indirect_addr_t *addr = o->value;
            if (addr->base && addr->base->assert_type == LIR_OPERAND_STACK) {
                return true;
            }
        }
    }
    return false;
}

// a pure op that goes once nothing reads the var it makes: where it is
typedef struct dead_op {
    basic_block_t *block;
    linked_node *node;
    lir_var_t *made;
} dead_op_t;

/**
 * Whether op is a load at a var that an op before it in the block got to memory at already, and notes the vars op
 * does so at itself: the address is good then, and nobody sees the load go. The copy of a struct loads every field of
 * it, `var r = v[i]; r.x` wants one
 */
static bool reached_before(info_t *info, lir_op_t *op, int *reached, int block) {
    if (op->code == LIR_OPCODE_LEA || op->code == LIR_OPCODE_PHI) {
        return false;
    }
    bool before = false;
    lir_operand_t *all[] = {op->output, op->first, op->second};
    for (int i = 0; i < 3; ++i) {
        lir_indirect_addr_t *addr = all[i] && all[i]->assert_type == LIR_OPERAND_INDIRECT_ADDR ? all[i]->value : NULL;
        if (!addr || addr->index || !addr->base || addr->base->assert_type != LIR_OPERAND_VAR ||
            !ssa_value(info, addr->base->value) || access_size(addr) <= 0) {
            continue;
        }
        uint32_t base = lir_var_id(info->c, addr->base->value);
        before = reached[base] == block;
        reached[base] = block;
    }
    return before && op->code == LIR_OPCODE_MOVE && op->output->assert_type == LIR_OPERAND_VAR;
}

/**
 * A pure op nothing reads goes, then the ops that only it read, from a worklist. A pinned var keeps its def before
 * lower (the address of a stack aggregate went to code the compiler does not follow); after it only one made
 * straight from a stack slot does, a def nothing reads gives its address to no one
 */
static bool remove_dead_ops(info_t *info, bool after_lower) {
    closure_t *c = info->c;
    int nops = 0;
    for (int i = 0; i < c->blocks->count; ++i) {
        nops += ((basic_block_t *) c->blocks->take[i])->operations->count;
    }
    dead_op_t *ops = calloc(nops + 1, sizeof(dead_op_t));
    int n = 0;
    int *reached = calloc(c->var_count + 1, sizeof(int)); // by lir_var_id: 1 + the last block that got to memory at it
    slice_t *work = slice_new();
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        if (block->is_asm) {
            continue; // every line of an asm stays
        }
        for (linked_node *node = block->operations->front; node != block->operations->rear; node = node->succ) {
            lir_op_t *op = node->value;
            if (!op || (!reached_before(info, op, reached, i + 1) && !pure_op(info, op))) {
                continue;
            }
            lir_var_t *out = op->output->value;
            var_info_t *vi = info_of(info, out);
            if (vi->ndef != 1 || (pinned(info, out) && (!after_lower || reads_stack(op)))) {
                continue;
            }
            dead_op_t *d = &ops[n++];
            *d = (dead_op_t) {.block = block, .node = node, .made = out};
            vi->pure = d;
            if (vi->nuse == 0) {
                slice_push(work, d);
            }
        }
    }

    bool any = work->count > 0;
    slice_t *vars = slice_new();
    while (work->count > 0) {
        dead_op_t *d = work->take[--work->count];
        vars->count = 0;
        op_vars_into(d->node->value, vars);
        linked_remove(d->block->operations, d->node);
        info_var(info, d->made, NULL, -1);
        for (int j = 0; j < vars->count; ++j) {
            lir_var_t *v = vars->take[j];
            if (is_def(v)) {
                continue;
            }
            var_info_t *vi = info_of(info, v);
            if (--vi->nuse == 0 && vi->pure) {
                slice_push(work, vi->pure);
            }
        }
    }
    for (int i = 0; i < n; ++i) {
        info_of(info, ops[i].made)->pure = NULL;
    }
    slice_free(vars);
    slice_free(work);
    free(reached);
    free(ops);
    return any;
}

static lir_var_t *live_var_new(lir_var_t *v) {
    lir_var_t *n = NEW(lir_var_t);
    n->ident = v->ident;
    n->old = v->old;
    n->id = v->id;
    n->type = v->type;
    n->flag = v->flag;
    return n;
}

/**
 * live in and live out of every block over the vars as they are named now: live out is the live in of the
 * successors and the phi body vars they take from the block, live in is what the block reads before it writes it
 * and the live out it does not write. Only a var some block reads before it writes it, or a phi takes, is live
 * between blocks: the sets hold these alone, in the order the ops first name them.
 */
void recompute_live(closure_t *c) {
    int nblocks = c->blocks->count;
    slice_t *vars = slice_new(); // of one op
    slice_t *order = slice_new(); // each var once, as the ops first name them
    for (int b = 0; b < nblocks; ++b) {
        basic_block_t *block = c->blocks->take[b];
        assert(block->id == (uint64_t) b);
        LINKED_FOR(block->operations) {
            vars->count = 0;
            op_vars_into(LINKED_VALUE(), vars);
            for (int j = 0; j < vars->count; ++j) {
                lir_var_id(c, vars->take[j]);
            }
        }
    }
    size_t nvars = c->var_count + 1;
    int *written = calloc(nvars, sizeof(int)); // by lir_var_id: the block that wrote the var last, 1 based
    int *at = calloc(nvars, sizeof(int)); // by lir_var_id: 1 named, 2 live between blocks, then the index in the sets + 1
    for (int b = 0; b < nblocks; ++b) {
        basic_block_t *block = c->blocks->take[b];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            vars->count = 0;
            op_vars_into(op, vars);
            for (int j = 0; j < vars->count; ++j) {
                lir_var_t *v = vars->take[j];
                if (!at[v->id]) {
                    at[v->id] = 1;
                    slice_push(order, v);
                }
                if (!is_def(v) && (op->code == LIR_OPCODE_PHI || written[v->id] != b + 1)) {
                    at[v->id] = 2;
                }
            }
            for (int j = 0; j < vars->count; ++j) {
                lir_var_t *v = vars->take[j];
                if (is_def(v)) {
                    written[v->id] = b + 1;
                }
            }
        }
    }
    int count = 0;
    for (int i = 0; i < order->count; ++i) {
        lir_var_t *v = order->take[i];
        if (at[v->id] == 2) {
            order->take[count++] = v;
            at[v->id] = count;
        } else {
            at[v->id] = 0;
        }
    }
    order->count = count;

    size_t words = (count + 63) / 64;
    uint64_t *bits = calloc((size_t) nblocks * words * 4 + 1, sizeof(uint64_t));
    // the rows of block b: what it reads before it writes it, what it writes, its live in and its live out, which
    // starts as what the phis of its succs take from it
#define LIVE_ROW(b, k) (bits + ((size_t) (b) * 4 + (k)) * words)
#define BIT_SET(row, n) ((row)[(n) / 64] |= (1ULL << ((n) % 64)))
#define BIT_HAS(row, n) (((row)[(n) / 64] >> ((n) % 64)) & 1ULL)
    for (int b = 0; b < nblocks; ++b) {
        basic_block_t *block = c->blocks->take[b];
        uint64_t *use = LIVE_ROW(b, 0);
        uint64_t *def = LIVE_ROW(b, 1);
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            vars->count = 0;
            op_vars_into(op, vars);
            for (int j = 0; op->code != LIR_OPCODE_PHI && j < vars->count; ++j) {
                lir_var_t *v = vars->take[j];
                int n = at[v->id] - 1;
                if (n >= 0 && !is_def(v) && !BIT_HAS(def, n)) {
                    BIT_SET(use, n);
                }
            }
            for (int j = 0; j < vars->count; ++j) {
                lir_var_t *v = vars->take[j];
                int n = at[v->id] - 1;
                if (n >= 0 && is_def(v)) {
                    BIT_SET(def, n);
                }
            }
        }
        for (int s = 0; s < block->succs->count; ++s) {
            basic_block_t *succ = block->succs->take[s];
            for (linked_node *node = linked_first(succ->operations)->succ;
                 node->value != NULL && OP(node)->code == LIR_OPCODE_PHI; node = node->succ) {
                lir_var_t *v = ssa_phi_body_of(OP(node)->first->value, succ->preds, block);
                assert(at[v->id] > 0);
                BIT_SET(LIVE_ROW(b, 3), at[v->id] - 1);
            }
        }
    }

    for (bool changed = true; changed;) {
        changed = false;
        for (int b = nblocks - 1; b >= 0; --b) {
            basic_block_t *block = c->blocks->take[b];
            uint64_t *use = LIVE_ROW(b, 0);
            uint64_t *def = LIVE_ROW(b, 1);
            uint64_t *in = LIVE_ROW(b, 2);
            uint64_t *out = LIVE_ROW(b, 3);
            for (int s = 0; s < block->succs->count; ++s) {
                uint64_t *succ_in = LIVE_ROW(((basic_block_t *) block->succs->take[s])->id, 2);
                for (size_t w = 0; w < words; ++w) {
                    out[w] |= succ_in[w];
                }
            }
            for (size_t w = 0; w < words; ++w) {
                uint64_t live = use[w] | (out[w] & ~def[w]);
                if (in[w] != live) {
                    in[w] = live;
                    changed = true;
                }
            }
        }
    }

    for (int b = 0; b < nblocks; ++b) {
        basic_block_t *block = c->blocks->take[b];
        slice_t *lives[2] = {slice_new(), slice_new()};
        for (int k = 0; k < 2; ++k) {
            uint64_t *row = LIVE_ROW(b, 2 + k);
            for (size_t w = 0; w < words; ++w) {
                for (uint64_t left = row[w]; left; left &= left - 1) {
                    slice_push(lives[k], live_var_new(order->take[w * 64 + __builtin_ctzll(left)]));
                }
            }
        }
        block->ssa_live_in = lives[0];
        block->live_out = lives[1];
    }
#undef LIVE_ROW
#undef BIT_SET
#undef BIT_HAS
    free(bits);
    free(written);
    free(at);
    slice_free(order);
    slice_free(vars);
}

// a store of a zero to [base + offset] (no index) of 1, 2, 4 or 8 bytes: its base and size, else NULL
static lir_indirect_addr_t *zero_store(lir_op_t *op, int64_t *size) {
    if (!op->output || op->output->assert_type != LIR_OPERAND_INDIRECT_ADDR) {
        return NULL;
    }
    if (op->code == LIR_OPCODE_MOVE) {
        if (!op->first || op->first->assert_type != LIR_OPERAND_IMM) {
            return NULL;
        }
        lir_imm_t *imm = op->first->value;
        bool zero = (is_integer(imm->kind) && imm->int_value == 0) || (imm->kind == TYPE_BOOL && !imm->bool_value) ||
                    (imm->kind == TYPE_FLOAT32 && imm->f32_value == 0.0f && !signbit(imm->f32_value)) ||
                    ((imm->kind == TYPE_FLOAT64 || imm->kind == TYPE_FLOAT) && imm->f64_value == 0.0 &&
                     !signbit(imm->f64_value));
        if (!zero) {
            return NULL;
        }
    } else if (op->code != LIR_OPCODE_CLV) {
        return NULL;
    }
    lir_indirect_addr_t *addr = op->output->value;
    if (addr->index || !addr->base || addr->base->assert_type != LIR_OPERAND_VAR || addr->offset < 0) {
        return NULL;
    }
    int64_t n = access_size(addr);
    if (n != 1 && n != 2 && n != 4 && n != 8) {
        return NULL;
    }
    *size = n;
    return addr;
}

#define ZERO_RUN_SPAN 512
// the highest offset of an arm64 stp of two words
#define ZERO_PAIR_REACH 504

/**
 * A run of zero stores to one base, as the defaults of a struct literal are written field by field, becomes stores
 * of words: `CLV [b+0]:u64; CLV [b+8]:u32; CLV [b+12]:u32` is `CLV [b+0]:u64; CLV [b+8]:u64`. Only the bytes the run
 * writes are written. Not on riscv64, where a word store must be aligned to it and the base may not be.
 */
static bool merge_zero_stores(closure_t *c) {
    if (BUILD_ARCH == ARCH_RISCV64) {
        return false;
    }
    bool changed = false;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        linked_node *node = block->operations->front;
        while (node != block->operations->rear) {
            int64_t size = 0;
            lir_indirect_addr_t *addr = node->value ? zero_store(node->value, &size) : NULL;
            if (!addr) {
                node = node->succ;
                continue;
            }
            char *base = ((lir_var_t *) addr->base->value)->ident;
            int64_t lo = addr->offset;
            bool covered[ZERO_RUN_SPAN] = {0};
            int count = 0;
            linked_node *end = node;
            while (end != block->operations->rear && end->value) {
                int64_t n = 0;
                lir_indirect_addr_t *a = zero_store(end->value, &n);
                if (!a || !str_equal(((lir_var_t *) a->base->value)->ident, base) || a->offset < lo ||
                    a->offset + n > lo + ZERO_RUN_SPAN) {
                    break;
                }
                for (int64_t k = 0; k < n; ++k) {
                    covered[a->offset - lo + k] = true;
                }
                count++;
                end = end->succ;
            }
            // the stores of words the bytes take
            int words = 0;
            int64_t at[ZERO_RUN_SPAN];
            int64_t width_of[ZERO_RUN_SPAN];
            for (int64_t k = 0; k < ZERO_RUN_SPAN;) {
                if (!covered[k]) {
                    k++;
                    continue;
                }
                int64_t w = 8;
                while (w > 1) {
                    bool all = (lo + k) % w == 0 && k + w <= ZERO_RUN_SPAN;
                    for (int64_t j = 0; all && j < w; ++j) {
                        all = covered[k + j];
                    }
                    if (all) {
                        break;
                    }
                    w /= 2;
                }
                at[words] = lo + k;
                width_of[words] = w;
                words++;
                k += w;
            }
            if (words >= count) {
                node = end;
                continue;
            }
            lir_op_t *like = node->value;
            for (int k = 0; k < words; ++k) {
                lir_operand_t *o = lir_operand_copy(like->output);
                lir_indirect_addr_t *na = o->value;
                na->offset = at[k];
                na->type = type_kind_new(uint_kind_of(width_of[k]));
                lir_op_t *clv = lir_op_new(LIR_OPCODE_CLV, NULL, NULL, o);
                clv->line = like->line;
                clv->column = like->column;
                linked_insert_before(block->operations, node, clv);
            }
            while (node != end) {
                linked_node *next = node->succ;
                linked_remove(block->operations, node);
                node = next;
            }
            changed = true;
        }
    }
    return changed;
}

/**
 * arm64 pairs two word stores into one stp only at offsets up to 504 from their base. A run of zero stores with 4 or
 * more words past that (the defaults of a struct over 512 bytes) goes from a base of its own, `t = b + r`, one add
 * for every two stores it pairs. After call_args_by_ref and call_result_in_place: what t takes from b is an address
 * those passes would see escape.
 */
static bool rebase_far_zero_stores(closure_t *c) {
    if (BUILD_ARCH != ARCH_ARM64) {
        return false;
    }
    bool changed = false;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        linked_node *node = block->operations->front;
        while (node != block->operations->rear) {
            int64_t size = 0;
            lir_indirect_addr_t *addr = node->value ? zero_store(node->value, &size) : NULL;
            if (!addr) {
                node = node->succ;
                continue;
            }
            char *base = ((lir_var_t *) addr->base->value)->ident;
            // the run of zero stores to the base, and the lowest offset of a word in it past the reach of stp
            linked_node *end = node;
            int past_reach = 0;
            int64_t from = INT64_MAX;
            while (end != block->operations->rear && end->value) {
                int64_t n = 0;
                lir_indirect_addr_t *a = zero_store(end->value, &n);
                if (!a || !str_equal(((lir_var_t *) a->base->value)->ident, base)) {
                    break;
                }
                if (n == 8 && a->offset > ZERO_PAIR_REACH) {
                    past_reach++;
                    from = a->offset < from ? a->offset : from;
                }
                end = end->succ;
            }
            if (past_reach < 4) {
                node = end;
                continue;
            }
            int64_t r = from & ~(int64_t) 7;
            lir_op_t *first = node->value;
            lir_operand_t *t = temp_var_operand_with_alloc(c->module, type_kind_new(TYPE_ANYPTR));
            lir_op_t *add = lir_op_new(LIR_OPCODE_ADD, addr->base, int_operand(r), t);
            add->line = first->line;
            add->column = first->column;
            linked_insert_before(block->operations, node, add);
            for (linked_node *at = node; at != end; at = at->succ) {
                lir_op_t *op = at->value;
                int64_t n = 0;
                lir_indirect_addr_t *a = zero_store(op, &n);
                if (a->offset < r || a->offset + n > r + ZERO_RUN_SPAN) {
                    continue;
                }
                lir_operand_t *o = lir_operand_copy(op->output);
                lir_indirect_addr_t *na = o->value;
                na->base = lir_operand_copy(t);
                na->offset = a->offset - r;
                op->output = lir_reset_operand(o, LIR_FLAG_OUTPUT);
            }
            changed = true;
            node = end;
        }
    }
    return changed;
}

// the index of b in c->blocks: its id (cfg numbers the blocks in order, split_edge appends)
static int block_index(closure_t *c, basic_block_t *b) {
    assert(b->id < (uint64_t) c->blocks->count && c->blocks->take[b->id] == b);
    return (int) b->id;
}

// the blocks reached from the succs of b, b too when a loop takes it back to itself: reach[i] for c->blocks->take[i]
static bool *reach_from(closure_t *c, basic_block_t *b) {
    bool *reach = calloc(c->blocks->count + 1, sizeof(bool));
    slice_t *work = slice_new();
    for (int i = 0; i < b->succs->count; ++i) {
        slice_push(work, b->succs->take[i]);
    }
    while (work->count > 0) {
        basic_block_t *next = work->take[--work->count];
        int idx = block_index(c, next);
        if (reach[idx]) {
            continue;
        }
        reach[idx] = true;
        for (int i = 0; i < next->succs->count; ++i) {
            slice_push(work, next->succs->take[i]);
        }
    }
    slice_free(work);
    return reach;
}

// the callee writes a result of type rt where a pointer the caller passes points: x8 on arm64, the first argument
// register on amd64
static bool result_by_ref(type_t rt) {
    if (rt.kind != TYPE_STRUCT && rt.kind != TYPE_ARR) {
        return false;
    }
    if (BUILD_ARCH == ARCH_ARM64) {
        return arm64_result_by_ref(rt);
    }
    return BUILD_ARCH == ARCH_AMD64 && amd64_result_by_ref(rt);
}

static void count_stack_slots(lir_operand_t *o, struct sc_map_64 *slot_refs) {
    if (!o) {
        return;
    }
    if (o->assert_type == LIR_OPERAND_STACK) {
        uint64_t slot = (uint64_t) ((lir_stack_t *) o->value)->slot;
        sc_map_put_64(slot_refs, slot, sc_map_get_64(slot_refs, slot) + 1);
        return;
    }
    if (o->assert_type == LIR_OPERAND_ARGS) {
        slice_t *args = o->value;
        for (int i = 0; i < args->count; ++i) {
            count_stack_slots(args->take[i], slot_refs);
        }
    }
}

/**
 * What nrvo_mark, call_args_by_ref and call_result_in_place ask about the ops, gathered in one pass at the first
 * question: only the last of them changes the ops, and it says so in gone.
 */
typedef struct {
    closure_t *c;
    int n; // -1 until it is built
    lir_op_t **ops; // those of the blocks, one block after another
    linked_node **nodes;
    int *block; // the index of the block each is in
    bool *gone; // taken out since
    op_index_t *vars;
    struct sc_map_64 slot_refs; // stack slot -> how many operands name it
    derived_t *derived;
} ref_index_t;

static void ref_index_need(ref_index_t *x) {
    if (x->n >= 0) {
        return;
    }
    closure_t *c = x->c;
    int n = 0;
    for (int i = 0; i < c->blocks->count; ++i) {
        n += ((basic_block_t *) c->blocks->take[i])->operations->count;
    }
    x->ops = calloc(n + 1, sizeof(lir_op_t *));
    x->nodes = calloc(n + 1, sizeof(linked_node *));
    x->block = calloc(n + 1, sizeof(int));
    x->gone = calloc(n + 1, sizeof(bool));
    sc_map_init_64(&x->slot_refs, 0, 0);
    n = 0;
    for (int i = 0; i < c->blocks->count; ++i) {
        LINKED_FOR(((basic_block_t *) c->blocks->take[i])->operations) {
            lir_op_t *op = LINKED_VALUE();
            x->ops[n] = op;
            x->nodes[n] = LINKED_NODE();
            x->block[n++] = i;
            count_stack_slots(op->output, &x->slot_refs);
            count_stack_slots(op->first, &x->slot_refs);
            count_stack_slots(op->second, &x->slot_refs);
            count_stack_slots(op->addend, &x->slot_refs);
        }
    }
    x->n = n;
    x->vars = op_index_new(c);
    op_index_build(x->vars, x->ops, NULL, n, true);
    x->derived = derived_new(c);
}

static void ref_index_free(ref_index_t *x) {
    if (x->n >= 0) {
        sc_map_term_64(&x->slot_refs);
    }
}

static var_ops_t ref_var_ops(ref_index_t *x, lir_var_t *var) {
    return op_index_get(x->vars, lir_var_id(x->c, var));
}

static bool same_var(closure_t *c, lir_operand_t *o, lir_var_t *var) {
    return o && o->assert_type == LIR_OPERAND_VAR && lir_var_id(c, o->value) == lir_var_id(c, var);
}

// whether r is made once, by `LEA STACK` of an aggregate slot nothing else names (the slot is r's alone)
static bool nrvo_candidate(ref_index_t *x, lir_var_t *r) {
    closure_t *c = x->c;
    var_ops_t ops = ref_var_ops(x, r);
    if (ops.defs != 1) {
        return false;
    }
    lir_op_t *def = x->ops[ops.def - 1];
    // `return s.first`, the first field of a larger s: r is the address of all of s, which the buffer has no room for
    int64_t room = c->fndef->return_type.storage_size;
    // `return f()`: the result f writes where the caller's pointer points goes to the caller's buffer at once. Only
    // .x: in .n the collector may read the buffer while f runs, before f has written it (as for call_result_in_place)
    if (def->code == LIR_OPCODE_CALL) {
        type_t rt = lir_operand_type(def->output);
        return c->fndef->is_x && !def->raw_call && !def->result_ref && result_by_ref(rt) && rt.storage_size <= room;
    }
    if (def->code != LIR_OPCODE_LEA || def->first->assert_type != LIR_OPERAND_STACK) {
        return false;
    }
    lir_stack_t *stack = def->first->value;
    if (!stack->agg || stack->agg->type.storage_size > room ||
        (c->errable_storage && c->errable_storage->assert_type == LIR_OPERAND_STACK &&
         ((lir_stack_t *) c->errable_storage->value)->slot == stack->slot)) {
        return false;
    }
    return sc_map_get_64(&x->slot_refs, (uint64_t) stack->slot) == 1;
}

/**
 * A var a RETURN returns, when one `LEA STACK -> r` of a slot nothing else names makes it, or one call whose result
 * goes where the caller's pointer points (result_by_ref): lowering may make r the caller's return buffer instead of
 * the slot (c->nrvo_ident), as the buffer is a slot of the caller's own that nothing here can reach otherwise. Of
 * several such vars, the one most RETURNs return (the last on a tie). Each other one made and returned in one block
 * that the block making r does not reach has the buffer too (c->nrvo_more): where it is made, r is not and never was.
 * A RETURN of anything else still copies its value to the buffer: it ends the function, so r is not read after the
 * copy, and a value of the return type overlaps r all or not at all. Only a mark: the LIR does not change.
 */
static void nrvo_mark(ref_index_t *x) {
    closure_t *c = x->c;
    c->nrvo_ident = NULL;
    c->nrvo_more = NULL;
    slice_t *vars = slice_new(); // lir_var_t*, in the order of their first RETURN
    var_counts_t *counts = NULL;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op->code != LIR_OPCODE_RETURN || !op->first || op->first->assert_type != LIR_OPERAND_VAR) {
                continue;
            }
            if (!counts) {
                counts = var_counts_new(c);
            }
            if (var_counts_get(counts, op->first->value) == 0) {
                slice_push(vars, op->first->value);
            }
            var_counts_add(counts, op->first->value, 1);
        }
    }
    if (vars->count == 0) {
        return;
    }
    ref_index_need(x);
    lir_var_t *best = NULL;
    uint32_t best_count = 0;
    for (int k = 0; k < vars->count; ++k) {
        uint32_t n = var_counts_get(counts, vars->take[k]);
        if (n >= best_count && nrvo_candidate(x, vars->take[k])) {
            best = vars->take[k];
            best_count = n;
        }
    }
    if (!best) {
        return;
    }
    c->nrvo_ident = best->ident;

    // the blocks the primary's block reaches, itself included
    int best_block = x->block[ref_var_ops(x, best).def - 1];
    bool *reach = NULL;
    for (int k = 0; k < vars->count; ++k) {
        lir_var_t *var = vars->take[k];
        if (var == best || !nrvo_candidate(x, var)) {
            continue;
        }
        // made in a block and returned further down the same one
        var_ops_t ops = ref_var_ops(x, var);
        int made = (int) ops.def - 1;
        bool returned = false;
        for (uint32_t u = ops.uses; u < ops.uses_end && !returned; ++u) {
            int at = (int) x->vars->places[u];
            returned = at > made && x->block[at] == x->block[made] && x->ops[at]->code == LIR_OPCODE_RETURN &&
                       same_var(c, x->ops[at]->first, var);
        }
        if (!returned) {
            continue;
        }
        if (!reach) {
            reach = reach_from(c, c->blocks->take[best_block]);
            reach[best_block] = true;
        }
        if (reach[x->block[made]]) {
            continue;
        }
        if (!c->nrvo_more) {
            c->nrvo_more = table_new();
        }
        table_set(c->nrvo_more, var->ident, var->ident);
    }
}

// the vars that hold an address into what root points to, into x->derived: root, and each MOVE d or LEA [d + k] of one
static derived_t *ref_derived(ref_index_t *x, lir_var_t *root) {
    derived_t *derived = x->derived;
    derived_start(derived, root);
    for (int i = 0; i < derived->count; ++i) {
        var_ops_t v = op_index_get(x->vars, derived->ids[i]);
        for (uint32_t u = v.uses; u < v.uses_end; ++u) {
            int at = (int) x->vars->places[u];
            lir_op_t *op = x->ops[at];
            if (x->gone[at] || (op->code != LIR_OPCODE_MOVE && op->code != LIR_OPCODE_LEA) || !op->output ||
                op->output->assert_type != LIR_OPERAND_VAR || !op->first) {
                continue;
            }
            lir_operand_t *from = op->first;
            int64_t k = 0;
            if (op->code == LIR_OPCODE_LEA) {
                if (from->assert_type != LIR_OPERAND_INDIRECT_ADDR) {
                    continue;
                }
                lir_indirect_addr_t *addr = from->value;
                if (addr->index) {
                    continue;
                }
                from = addr->base;
                k = addr->offset;
            }
            int64_t base;
            if (derived_offset(derived, from, &base) && !derived_has(derived, op->output->value)) {
                derived_add(derived, op->output->value, base + k);
            }
        }
    }
    return derived;
}

/**
 * A call in a loop gets the slot itself only if each round writes all of it before reading it, in the call's block,
 * and nothing else of the loop touches it: then what the callee wrote in a former round is never seen.
 */
static bool ref_rewritten(closure_t *c, basic_block_t *block, lir_op_t *call, derived_t *derived, stack_agg_t *agg) {
    int64_t size = agg->type.storage_size;
    if (size <= 0 || size > 1 << 16) {
        return false;
    }
    bool *bytes = calloc(size, sizeof(bool));
    agg_mark_padding(agg->type, bytes, size);
    bool whole = false;
    bool ok = true;
    LINKED_FOR(block->operations) {
        lir_op_t *op = LINKED_VALUE();
        if (op == call) {
            break;
        }
        int64_t off;
        // reads first: an op that reads and writes reads the old bytes
        bool reads = false;
        if (op->code == LIR_OPCODE_MEMCPY) {
            slice_t *args = op->first->value;
            reads = derived_offset(derived, args->take[1], &off);
        } else {
            lir_operand_t *ins[] = {op->first, op->second, op->addend};
            for (int k = 0; k < 3; ++k) {
                if (ins[k] && ins[k]->assert_type == LIR_OPERAND_INDIRECT_ADDR &&
                    derived_offset(derived, ((lir_indirect_addr_t *) ins[k]->value)->base, &off)) {
                    reads = true;
                }
            }
        }
        if (reads && !whole) {
            ok = false;
            break;
        }
        int64_t from = -1;
        int64_t n = 0;
        if (op->code == LIR_OPCODE_MEMCPY) {
            slice_t *args = op->first->value;
            if (derived_offset(derived, args->take[0], &off) && op->addend &&
                op->addend->assert_type == LIR_OPERAND_IMM) {
                from = off;
                n = ((lir_imm_t *) op->addend->value)->int_value;
            }
        } else if (op->output && op->output->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
            lir_indirect_addr_t *addr = op->output->value;
            if (!addr->index && derived_offset(derived, addr->base, &off)) {
                from = off + addr->offset;
                n = addr->type.storage_size;
            }
        }
        if (from >= 0 && from + n <= size) {
            for (int64_t i = 0; i < n; ++i) {
                bytes[from + i] = true;
            }
            whole = true;
            for (int64_t i = 0; i < size && whole; ++i) {
                whole = bytes[i];
            }
        }
    }
    free(bytes);
    if (!ok || !whole) {
        return false;
    }
    // no access to it anywhere but in this block before the call
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *b = c->blocks->take[i];
        bool before = b == block;
        LINKED_FOR(b->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op == call) {
                before = false;
                continue;
            }
            if (before) {
                continue;
            }
            int64_t off;
            if (op->code == LIR_OPCODE_MEMCPY) {
                slice_t *args = op->first->value;
                if (derived_offset(derived, args->take[0], &off) ||
                    derived_offset(derived, args->take[1], &off)) {
                    return false;
                }
                continue;
            }
            lir_operand_t *all[] = {op->first, op->second, op->addend, op->output};
            for (int k = 0; k < 4; ++k) {
                if (all[k] && all[k]->assert_type == LIR_OPERAND_INDIRECT_ADDR &&
                    derived_offset(derived, ((lir_indirect_addr_t *) all[k]->value)->base, &off)) {
                    return false;
                }
            }
        }
    }
    return true;
}

static bool ref_var(lir_operand_t *o, derived_t *derived) {
    return o && o->assert_type == LIR_OPERAND_VAR && derived_has(derived, o->value);
}

/**
 * How `o` of `op` uses the vars of derived: *uses when it names one. False when one is used other than as the
 * address of memory, the source of another of them, an address MEMCPY takes, or `arg` itself.
 */
static bool ref_operand_ok(lir_op_t *op, lir_operand_t *o, derived_t *derived, lir_operand_t *arg, bool *uses) {
    if (!o) {
        return true;
    }
    switch (o->assert_type) {
        case LIR_OPERAND_VAR:
            if (!ref_var(o, derived)) {
                return true;
            }
            *uses = true;
            if (o == arg || op->code == LIR_OPCODE_MEMCPY) {
                return true;
            }
            if ((op->code == LIR_OPCODE_MOVE || op->code == LIR_OPCODE_LEA) && o == op->output) {
                return true;
            }
            return op->code == LIR_OPCODE_MOVE && o == op->first && ref_var(op->output, derived);
        case LIR_OPERAND_INDIRECT_ADDR: {
            lir_indirect_addr_t *addr = o->value;
            if (ref_var(addr->index, derived)) {
                return false;
            }
            if (ref_var(addr->base, derived)) {
                *uses = true;
                // LEA [d + i * s] -> x: ref_derived does not follow x
                return !(op->code == LIR_OPCODE_LEA && o == op->first && addr->index);
            }
            return true;
        }
        case LIR_OPERAND_ARGS: {
            slice_t *args = o->value;
            for (int i = 0; i < args->count; ++i) {
                if (!ref_operand_ok(op, args->take[i], derived, arg, uses)) {
                    return false;
                }
            }
            return true;
        }
        case LIR_OPERAND_VARS:
        case LIR_OPERAND_PHI_BODY: { // nor the output of a phi
            slice_t *vars = o->value;
            for (int i = 0; i < vars->count; ++i) {
                if (derived_has(derived, vars->take[i])) {
                    return false;
                }
            }
            return true;
        }
        default:
            return true;
    }
}

static bool ref_op_ok(lir_op_t *op, derived_t *derived, lir_operand_t *arg, bool *uses) {
    return ref_operand_ok(op, op->first, derived, arg, uses) && ref_operand_ok(op, op->second, derived, arg, uses) &&
           ref_operand_ok(op, op->addend, derived, arg, uses) && ref_operand_ok(op, op->output, derived, arg, uses);
}

/**
 * An aggregate arg the callee gets by reference (larger than 16 bytes on arm64) is copied for the call, so that what
 * the callee writes stays its own. When the aggregate is a slot only one `LEA STACK -> a` names, whose address goes
 * nowhere but into memory accesses, and nothing uses it once the call is made (not in a loop, nothing after it), the
 * callee may have the slot itself: a->by_ref, read by lowering.
 */
static void call_args_by_ref(ref_index_t *x) {
    if (BUILD_ARCH != ARCH_ARM64) {
        return;
    }
    closure_t *c = x->c;
    for (int bi = 0; bi < c->blocks->count; ++bi) {
        basic_block_t *block = c->blocks->take[bi];
        LINKED_FOR(block->operations) {
            lir_op_t *call = LINKED_VALUE();
            if (call->code != LIR_OPCODE_CALL || call->raw_call || !call->second ||
                call->second->assert_type != LIR_OPERAND_ARGS) {
                continue;
            }
            slice_t *args = call->second->value;
            for (int ai = 0; ai < args->count; ++ai) {
                lir_operand_t *arg = args->take[ai];
                if (arg->assert_type != LIR_OPERAND_VAR) {
                    continue;
                }
                lir_var_t *var = arg->value;
                type_t t = lir_operand_type(arg);
                if ((t.kind != TYPE_STRUCT && t.kind != TYPE_ARR) || t.storage_size <= 16 ||
                    table_exist(c->stack_pins, var->old)) {
                    continue;
                }
                // the one def: LEA of a slot nothing else names
                ref_index_need(x);
                var_ops_t ops = ref_var_ops(x, var);
                if (ops.defs != 1) {
                    continue;
                }
                lir_op_t *lea = x->ops[ops.def - 1];
                if (lea->code != LIR_OPCODE_LEA || lea->first->assert_type != LIR_OPERAND_STACK) {
                    continue;
                }
                lir_stack_t *stack = lea->first->value;
                if (!stack->agg || (c->errable_storage && c->errable_storage->assert_type == LIR_OPERAND_STACK &&
                                    ((lir_stack_t *) c->errable_storage->value)->slot == stack->slot)) {
                    continue;
                }
                if (sc_map_get_64(&x->slot_refs, (uint64_t) stack->slot) != 1) {
                    continue;
                }

                // blocks reached from the call's block; it must not reach itself (a loop)
                bool *reach = reach_from(c, block);
                derived_t *derived = ref_derived(x, var);
                bool looped = reach[bi];
                bool ok = !looped || ref_rewritten(c, block, call, derived, stack->agg);
                if (looped) {
                    memset(reach, 0, (c->blocks->count + 1) * sizeof(bool)); // what follows is checked above
                }
                int call_at = 0; // the call names var
                for (uint32_t u = ops.uses; u < ops.uses_end; ++u) {
                    if (x->ops[x->vars->places[u]] == call) {
                        call_at = (int) x->vars->places[u];
                    }
                }
                // only an op that names a var of derived can fail: the others are ok and use none of them
                for (int d = 0; ok && d < derived->count; ++d) {
                    var_ops_t named = op_index_get(x->vars, derived->ids[d]);
                    for (uint32_t u = named.uses; ok && u < named.uses_end; ++u) {
                        int at = (int) x->vars->places[u];
                        lir_op_t *op = x->ops[at];
                        bool uses = false;
                        if (!ref_op_ok(op, derived, op == call ? arg : NULL, &uses)) {
                            ok = false;
                            break;
                        }
                        if (op == call) {
                            // the arg once, nothing else of it in the call
                            int seen = 0;
                            for (int a = 0; a < args->count; ++a) {
                                bool u_arg = false;
                                ref_operand_ok(op, args->take[a], derived, NULL, &u_arg);
                                seen += u_arg ? 1 : 0;
                            }
                            bool other = false;
                            ref_operand_ok(op, op->first, derived, NULL, &other);
                            ref_operand_ok(op, op->output, derived, NULL, &other);
                            if (seen != 1 || other) {
                                ok = false;
                            }
                            continue;
                        }
                        // after the call: in a block it reaches, or later in its own block
                        bool after = reach[x->block[at]] || (x->block[at] == bi && at > call_at);
                        if (uses && after) {
                            ok = false;
                        }
                    }
                }
                if (ok) {
                    var->by_ref = true;
                }
            }
        }
    }
}

// how many operands of the ops name var, those in a list or an address included
static int ref_names(ref_index_t *x, lir_var_t *var) {
    var_ops_t ops = ref_var_ops(x, var);
    uint32_t id = lir_var_id(x->c, var);
    slice_t *vars = slice_new();
    int names = 0;
    for (uint32_t u = ops.uses; u < ops.uses_end; ++u) {
        int at = (int) x->vars->places[u];
        if (x->gone[at]) {
            continue;
        }
        lir_op_vars(x->ops[at], LIR_VAR_ANY, vars);
        for (int i = 0; i < vars->count; ++i) {
            names += lir_var_id(x->c, vars->take[i]) == id;
        }
    }
    slice_free(vars);
    return names;
}

// the place of the op after the one at `at` in its block, -1 when that is the last
static int ref_next(ref_index_t *x, int at) {
    for (int i = at + 1; i < x->n && x->block[i] == x->block[at]; ++i) {
        if (!x->gone[i]) {
            return i;
        }
    }
    return -1;
}

// a call whose result the callee writes where a pointer of the caller points
static bool in_place_call(lir_op_t *call) {
    return call->code == LIR_OPCODE_CALL && !call->raw_call && !call->result_ref && call->output &&
           call->output->assert_type == LIR_OPERAND_VAR && result_by_ref(lir_operand_type(call->output));
}

/**
 * `CALL f -> T; MEMCPY D <- T`: a result the callee writes where the caller's pointer points (result_by_ref), copied
 * at once into an aggregate slot of its type that nothing names before the copy, D its only LEA, and T read by the
 * copy alone. The callee may write D's slot itself: call->result_ref = D, read by lowering, and the copy goes. Not in
 * a loop: the callee could otherwise read, through an address D gave away on an earlier pass, what it is writing.
 */
static bool call_result_in_place(ref_index_t *x) {
    closure_t *c = x->c;
    // .x only: in .n the collector may read D's slot while the callee runs, before the callee has written it
    if (!c->fndef->is_x) {
        return false;
    }
    bool wanted = false;
    for (int bi = 0; bi < c->blocks->count && !wanted; ++bi) {
        LINKED_FOR(((basic_block_t *) c->blocks->take[bi])->operations) {
            wanted = wanted || in_place_call(LINKED_VALUE());
        }
    }
    if (!wanted) {
        return false;
    }
    ref_index_need(x);
    bool changed = false;
    for (int at = 0; at < x->n; ++at) {
        lir_op_t *call = x->ops[at];
        if (x->gone[at] || !in_place_call(call)) {
            continue;
        }
        type_t rt = lir_operand_type(call->output);
        int cp_at = ref_next(x, at);
        lir_op_t *cp = cp_at < 0 ? NULL : x->ops[cp_at];
        // `x := f()` may name x's slot between the two: `CALL f -> T; LEA STACK -> D; MEMCPY D <- T`
        int lea_at = -1;
        if (cp && cp->code == LIR_OPCODE_LEA && cp->first && cp->first->assert_type == LIR_OPERAND_STACK) {
            lea_at = cp_at;
            cp_at = ref_next(x, cp_at);
            cp = cp_at < 0 ? NULL : x->ops[cp_at];
        }
        // a copy larger than LIR_MEMCPY_UNROLL_MAX is a loop: `MOVE IMM -> n; MEMCPY (D, T, n)`
        int count_at = -1;
        if (cp && cp->code == LIR_OPCODE_MOVE && cp->first && cp->first->assert_type == LIR_OPERAND_IMM &&
            cp->output && cp->output->assert_type == LIR_OPERAND_VAR) {
            count_at = cp_at;
            cp_at = ref_next(x, cp_at);
            cp = cp_at < 0 ? NULL : x->ops[cp_at];
        }
        if (!cp || cp->code != LIR_OPCODE_MEMCPY || !cp->first || cp->first->assert_type != LIR_OPERAND_ARGS ||
            !cp->addend || cp->addend->assert_type != LIR_OPERAND_IMM) {
            continue;
        }
        slice_t *pair = cp->first->value;
        if (pair->count != (count_at >= 0 ? 3 : 2)) {
            continue;
        }
        if (count_at >= 0) {
            // n: the MOVE defines it, the copy reads it, nothing else names it
            lir_var_t *n = x->ops[count_at]->output->value;
            if (!same_var(c, pair->take[2], n) || ref_names(x, n) != 2) {
                continue;
            }
        }
        lir_operand_t *dst = pair->take[0];
        lir_operand_t *src = pair->take[1];
        lir_var_t *t = call->output->value;
        // a pin keeps D's slot for the whole function: the callee writing it changes nothing of that, and no address
        // of D exists before the copy (checked below)
        if (dst->assert_type != LIR_OPERAND_VAR || !same_var(c, src, t) || same_var(c, dst, t) ||
            ((lir_imm_t *) cp->addend->value)->int_value != (int64_t) rt.storage_size) {
            continue;
        }

        // T: the call writes it, the copy reads it, nothing else names it
        lir_var_t *d = dst->value;
        var_ops_t d_ops = ref_var_ops(x, d);
        if (ref_names(x, t) != 2 || d_ops.defs != 1) {
            continue;
        }
        lir_op_t *lea = x->ops[d_ops.def - 1];
        if (lea->code != LIR_OPCODE_LEA || lea->first->assert_type != LIR_OPERAND_STACK) {
            continue;
        }
        lir_stack_t *stack = lea->first->value;
        if (!stack->agg || stack->agg->type.storage_size != rt.storage_size ||
            type_hash(stack->agg->type) != type_hash(rt) ||
            (c->errable_storage && c->errable_storage->assert_type == LIR_OPERAND_STACK &&
             ((lir_stack_t *) c->errable_storage->value)->slot == stack->slot)) {
            continue;
        }
        if (sc_map_get_64(&x->slot_refs, (uint64_t) stack->slot) != 1) {
            continue;
        }
        // the LEA before the call in its block, so that lowering finds D defined, or right after it
        int bi = x->block[at];
        int d_at = (int) d_ops.def - 1;
        if (lea_at >= 0 ? lea_at != d_at : x->block[d_at] != bi || d_at > at) {
            continue;
        }

        // the blocks after the call's block; it must not be one of them
        bool *reach = reach_from(c, c->blocks->take[bi]);
        if (reach[bi]) {
            continue;
        }
        // D and what points into it: named only after the copy (its LEA aside)
        derived_t *derived = ref_derived(x, d);
        bool ok = true;
        for (int k = 0; ok && k < derived->count; ++k) {
            var_ops_t named = op_index_get(x->vars, derived->ids[k]);
            for (uint32_t u = named.uses; ok && u < named.uses_end; ++u) {
                int p = (int) x->vars->places[u];
                bool after = x->block[p] == bi ? p >= cp_at : reach[x->block[p]];
                ok = x->gone[p] || p == d_at || after;
            }
        }
        if (!ok) {
            continue;
        }

        call->result_ref = lir_operand_copy(dst);
        linked_t *operations = ((basic_block_t *) c->blocks->take[bi])->operations;
        if (lea_at >= 0) {
            // the LEA reads nothing: it may define D before the call
            linked_remove(operations, x->nodes[lea_at]);
            linked_insert_before(operations, x->nodes[at], lea);
        }
        linked_remove(operations, x->nodes[cp_at]);
        x->gone[cp_at] = true;
        if (count_at >= 0) {
            linked_remove(operations, x->nodes[count_at]);
            x->gone[count_at] = true;
        }
        changed = true;
    }
    return changed;
}

/**
 * The aggregate slots whose address never leaves the vars their LEA defines, each used only as the base of a scalar
 * load or store: no other pointer reaches them, so a store through another base, or a call, cannot write them, and a
 * store through them writes nothing else. An aggregate param is one: the var is the address of memory the callee owns.
 */
typedef struct {
    closure_t *c;
    int *slot_of; // lir_var_id of a LEA var or param -> its slot, 0 for another var
    uint32_t vars; // how many vars slot_of has, one made after it is no LEA var
    // by slot. The aggregate a slot was made for names it, stack_agg_t.id + 1: another stack operand into the same
    // aggregate is the same slot. Those of the params come after the ones of the aggregates
    bool *escaped;
} slots_t;

static int slot_of_agg(slots_t *s, stack_agg_t *agg) {
    assert(agg->id < s->c->stack_aggs->count);
    return agg->id + 1;
}

// the slot the var is the LEA of
static int slots_find(slots_t *s, uint32_t id) {
    return id < s->vars ? s->slot_of[id] : 0;
}

static void slots_escape(slots_t *s, lir_var_t *v) {
    int slot = slots_find(s, lir_var_id(s->c, v));
    if (slot) {
        s->escaped[slot] = true;
    }
}

static void slots_note(slots_t *s, lir_operand_t *o, bool address) {
    if (!o) {
        return;
    }
    switch (o->assert_type) {
        case LIR_OPERAND_VAR:
            slots_escape(s, o->value);
            break;
        case LIR_OPERAND_STACK: {
            lir_stack_t *stack = o->value;
            if (stack->agg) {
                s->escaped[slot_of_agg(s, stack->agg)] = true;
            }
            break;
        }
        case LIR_OPERAND_INDIRECT_ADDR: {
            lir_indirect_addr_t *addr = o->value;
            if (addr->base && addr->base->assert_type == LIR_OPERAND_VAR &&
                (address || addr->type.storage_kind != STORAGE_KIND_DIR)) {
                slots_escape(s, addr->base->value);
            } else if (addr->base && addr->base->assert_type != LIR_OPERAND_VAR) {
                slots_note(s, addr->base, true);
            }
            slots_note(s, addr->index, true);
            break;
        }
        case LIR_OPERAND_ARGS: {
            slice_t *args = o->value;
            for (int i = 0; i < args->count; ++i) {
                slots_note(s, args->take[i], address);
            }
            break;
        }
        case LIR_OPERAND_PHI_BODY:
        case LIR_OPERAND_VARS: {
            slice_t *vars = o->value;
            for (int i = 0; i < vars->count; ++i) {
                slots_escape(s, vars->take[i]);
            }
            break;
        }
        default:
            break;
    }
}

static slots_t slots_build(closure_t *c) {
    slots_t s = {.c = c, .vars = c->var_count + 1};
    s.slot_of = calloc(s.vars, sizeof(int));
    int nslots = c->stack_aggs->count + 1;
    int64_t errable = INT64_MIN;
    if (c->errable_storage && c->errable_storage->assert_type == LIR_OPERAND_STACK) {
        errable = ((lir_stack_t *) c->errable_storage->value)->slot;
    }
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op->code == LIR_OPCODE_LEA && op->first && op->first->assert_type == LIR_OPERAND_STACK && op->output &&
                op->output->assert_type == LIR_OPERAND_VAR) {
                lir_stack_t *stack = op->first->value;
                if (stack->agg && stack->slot != errable) {
                    s.slot_of[lir_var_id(c, op->output->value)] = slot_of_agg(&s, stack->agg);
                }
            }
            slice_t *params = op->code == LIR_OPCODE_FN_BEGIN && op->output &&
                                      op->output->assert_type == LIR_OPERAND_PARAMS
                                      ? op->output->value
                                      : NULL;
            for (int k = 0; params && k < params->count; ++k) {
                lir_var_t *param = params->take[k];
                if (param->type.storage_kind == STORAGE_KIND_IND) {
                    s.slot_of[lir_var_id(c, param)] = nslots++;
                }
            }
        }
    }
    s.escaped = calloc(nslots, sizeof(bool));
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op->code == LIR_OPCODE_LEA && op->first && op->first->assert_type == LIR_OPERAND_STACK) {
                lir_stack_t *stack = op->first->value;
                if (!stack->agg || stack->slot == errable) {
                    slots_note(&s, op->first, true);
                }
                continue; // the LEA that defines a slot var
            }
            bool address = op->code == LIR_OPCODE_LEA;
            slots_note(&s, op->first, address);
            slots_note(&s, op->second, address);
            slots_note(&s, op->addend, address);
            slots_note(&s, op->output, address);
        }
    }
    return s;
}

// an op that reads its first and second as values and writes its output as one (or jumps)
static bool op_of_values(lir_op_t *op) {
    return lir_op_ternary(op) || op->code == LIR_OPCODE_NOT || op->code == LIR_OPCODE_NEG || lir_op_scc(op) ||
           lir_op_convert(op) || lir_op_branch_cmp(op);
}

// the ops the arms of a select may run before the branch would have chosen one, LLVM's
// two-entry-phi-node-folding-threshold
#define SELECT_SPECULATE 4

// the immediate a single MOVE put in v, NULL for another def
static lir_imm_t *imm_def(info_t *info, lir_var_t *v) {
    lir_op_t *def = single_def(info, v);
    if (!def || def->code != LIR_OPCODE_MOVE || def->first->assert_type != LIR_OPERAND_IMM) {
        return NULL;
    }
    return def->first->value;
}

// v holds what the operand o is: o names v, or o is the immediate a MOVE put in v
static bool value_is(info_t *info, lir_var_t *v, lir_operand_t *o) {
    if (o->assert_type == LIR_OPERAND_VAR) {
        return str_equal(((lir_var_t *) o->value)->ident, v->ident);
    }
    lir_imm_t *imm = imm_def(info, v);
    if (o->assert_type != LIR_OPERAND_IMM || !imm || imm->kind != ((lir_imm_t *) o->value)->kind) {
        return false;
    }
    lir_imm_t *k = o->value;
    if (k->kind == TYPE_FLOAT32) {
        return memcmp(&k->f32_value, &imm->f32_value, sizeof(float)) == 0;
    }
    return is_float(k->kind) && k->uint_value == imm->uint_value;
}

// the bool constant in v: 1 true, 0 false, -1 not one
static int bool_const(info_t *info, lir_var_t *v) {
    lir_imm_t *imm = imm_def(info, v);
    return imm && imm->kind == TYPE_BOOL ? imm->bool_value : -1;
}

/**
 * The op that makes out what a phi takes from the arms of br: vt where it jumps, vf where it falls through, NULL when
 * that needs the branch. A float is the min or the max of the compared values when it takes one of them and br is
 * BGT or BLE, whose compare is p > q: out = p > q ? p : q is maxss p, q and out = p > q ? q : p is minss q, p, the
 * same on a NaN and on +0 and -0. Bools of constants are the compare, `a && w` and `a || w` an and or an or of a and
 * w. Anything else of an integer register is a SELECT, the cmov of the jump's flags
 */
static lir_op_t *select_phi(info_t *info, lir_op_t *br, lir_operand_t *out, lir_var_t *vt, lir_var_t *vf) {
    if (str_equal(vt->ident, vf->ident)) {
        return lir_op_move(out, operand_new(LIR_OPERAND_VAR, vt));
    }
    lir_operand_t *p = br->first;
    lir_operand_t *q = br->second;
    type_kind kind = ((lir_var_t *) out->value)->type.map_imm_kind;
    bool float_cmp = is_float(lir_operand_type(p).map_imm_kind);
    if (is_float(kind)) {
        lir_var_t *hi = br->code == LIR_OPCODE_BGT ? vt : (br->code == LIR_OPCODE_BLE ? vf : NULL);
        lir_var_t *lo = hi == vt ? vf : vt;
        if (!hi || !float_cmp) {
            return NULL;
        }
        if (value_is(info, hi, p) && value_is(info, lo, q)) {
            return lir_op_new(LIR_OPCODE_FMAX, p, q, out);
        }
        if (value_is(info, hi, q) && value_is(info, lo, p)) {
            return lir_op_new(LIR_OPCODE_FMIN, q, p, out);
        }
        return NULL;
    }
    if (!is_integer_or_anyptr(kind)) {
        return NULL;
    }

    int bt = bool_const(info, vt);
    int bf = bool_const(info, vf);
    if (bt >= 0 && bf >= 0) {
        if (bt == bf) {
            return lir_op_move(out, bool_operand(bt));
        }
        return lir_op_new(lir_branch_scc(bt ? br->code : lir_branch_inverse(br->code)), p, q, out);
    }

    // br tests the bool a: the arm whose edge knows a brings a, out is a when a is that value, the other's w when not
    bool k;
    lir_var_t *a = bool_branch_test(br, &k);
    if (a && ((lir_var_t *) out->value)->type.kind == TYPE_BOOL) {
        bool jumps = br->code == LIR_OPCODE_BEE ? k : !k; // a where br jumps
        lir_var_t *w = NULL;
        bool known = jumps;
        if (str_equal(vt->ident, a->ident) || bt == jumps) {
            w = vf;
        } else if (str_equal(vf->ident, a->ident) || bf == !jumps) {
            w = vt;
            known = !jumps;
        }
        if (w) {
            return lir_op_new(known ? LIR_OPCODE_OR : LIR_OPCODE_AND, operand_new(LIR_OPERAND_VAR, a),
                              operand_new(LIR_OPERAND_VAR, w), out);
        }
    }

    // a float == or != is no single flag (amd64_lower_float_eq)
    if (!reg_or_imm(p) || !reg_or_imm(q) || (p->assert_type == LIR_OPERAND_IMM && q->assert_type == LIR_OPERAND_IMM) ||
        (float_cmp && (br->code == LIR_OPCODE_BEE || br->code == LIR_OPCODE_BNE))) {
        return NULL;
    }
    slice_t *args = slice_new();
    slice_push(args, p);
    slice_push(args, q);
    slice_push(args, operand_new(LIR_OPERAND_VAR, vt));
    slice_push(args, operand_new(LIR_OPERAND_VAR, vf));
    lir_op_t *sel = lir_op_new(LIR_OPCODE_SELECT, operand_new(LIR_OPERAND_ARGS, args), NULL, out);
    sel->cond = br->code;
    return sel;
}

// the join of an arm of a two way branch in from: the arm's only pred is from, it ends in a BAL to its only succ
static basic_block_t *arm_join(basic_block_t *arm, basic_block_t *from) {
    if (arm->preds->count != 1 || arm->preds->take[0] != from || arm->succs->count != 1) {
        return NULL;
    }
    linked_node *first = linked_first(arm->operations);
    linked_node *last = linked_last(arm->operations);
    basic_block_t *join = arm->succs->take[0];
    if (!first->value || OP(first)->code != LIR_OPCODE_LABEL || first == last || OP(last)->code != LIR_OPCODE_BAL ||
        !str_equal(branch_label(OP(last)), join->name)) {
        return NULL;
    }
    return join;
}

// where b is in c->blocks, whose ids the passes that move blocks only renumber at the end
static int block_at(closure_t *c, basic_block_t *b) {
    for (int i = 0; i < c->blocks->count; ++i) {
        if (c->blocks->take[i] == b) {
            return i;
        }
    }
    return -1;
}

static void remove_block(closure_t *c, basic_block_t *b) {
    slice_remove(c->blocks, block_at(c, b));
}

/**
 * `Bcc p, q -> X; BAL Y` where X and Y only compute values, pure ops that cannot fault and SELECT_SPECULATE of them at
 * most, and join in J, which takes one of each phi's values from each: the arms run before the compare, the phis
 * become the ops select_phi makes of their two values, and the branch goes, the jump to one arm or over the other
 * that a well predicted if still pays. J then continues the block, an if around this one sees an arm of values
 */
static bool select_branch(info_t *info, basic_block_t *a) {
    closure_t *c = info->c;
    linked_node *bal_node = linked_last(a->operations);
    if (!bal_node->value || !bal_node->prev || !bal_node->prev->value) {
        return false;
    }
    lir_op_t *bal = OP(bal_node);
    lir_op_t *br = OP(bal_node->prev);
    if (bal->code != LIR_OPCODE_BAL || !lir_op_branch_cmp(br)) {
        return false;
    }
    basic_block_t *x = succ_named(a, branch_label(br));
    basic_block_t *y = succ_named(a, branch_label(bal));
    if (!x || !y || x == y || a->succs->count != 2) {
        return false;
    }
    basic_block_t *join = arm_join(x, a);
    if (!join || join != arm_join(y, a) || join == a || join->preds->count != 2) {
        return false;
    }

    slice_t *moved = slice_new();
    basic_block_t *arms[2] = {x, y};
    for (int i = 0; i < 2; ++i) {
        linked_node *end = linked_last(arms[i]->operations);
        for (linked_node *node = linked_first(arms[i]->operations)->succ; node != end; node = node->succ) {
            lir_op_t *op = OP(node);
            // an arm has one pred, no phi
            if (!pure_op(info, op) || moved->count == SELECT_SPECULATE) {
                slice_free(moved);
                return false;
            }
            slice_push(moved, op);
        }
    }

    int ix = join->preds->take[0] == x ? 0 : 1;
    slice_t *phis = slice_new();
    slice_t *selects = slice_new();
    for (linked_node *node = linked_first(join->operations)->succ; node->value && OP(node)->code == LIR_OPCODE_PHI;
         node = node->succ) {
        lir_op_t *phi = OP(node);
        slice_t *body = phi->first->value;
        lir_op_t *sel = select_phi(info, br, phi->output, body->take[ix], body->take[1 - ix]);
        if (!sel) {
            phis->count = 0;
            break;
        }
        slice_push(phis, node);
        slice_push(selects, sel);
    }
    if (phis->count == 0) {
        slice_free(moved);
        slice_free(phis);
        slice_free(selects);
        return false;
    }

    linked_node *br_node = bal_node->prev;
    for (int i = 0; i < moved->count; ++i) {
        linked_insert_before(a->operations, br_node, moved->take[i]);
    }
    for (int i = 0; i < phis->count; ++i) {
        linked_node *phi = phis->take[i];
        info_op(info, OP(phi), -1);
        linked_remove(join->operations, phi);
    }
    for (int i = 0; i < selects->count; ++i) {
        lir_op_t *sel = selects->take[i];
        linked_insert_before(a->operations, br_node, sel);
        info_op(info, sel, 1);
    }
    info_op(info, br, -1);
    linked_remove(a->operations, br_node);
    lir_operand_t *label = lir_label_operand(join->name, true);
    label->pos = bal->output->pos;
    bal->output = label;
    a->succs->count = 0;
    slice_push(a->succs, join);
    join->preds->count = 0;
    slice_push(join->preds, a);
    remove_block(c, x);
    remove_block(c, y);
    slice_free(moved);
    slice_free(phis);
    slice_free(selects);

    // the join is the rest of the block now (cfg_merge_blocks keeps the end and a match block)
    if (str_equal(join->name, c->end_label) || strstr(join->name, MATCH_IDENT)) {
        return true;
    }
    linked_remove(a->operations, linked_last(a->operations));
    for (linked_node *node = linked_first(join->operations)->succ; node != join->operations->rear; node = node->succ) {
        linked_push(a->operations, node->value);
    }
    a->succs = join->succs;
    for (int i = 0; i < join->succs->count; ++i) {
        basic_block_t *s = join->succs->take[i];
        for (int j = 0; j < s->preds->count; ++j) {
            if (s->preds->take[j] == join) {
                s->preds->take[j] = a;
            }
        }
    }
    remove_block(c, join);
    return true;
}

static bool select_branches(info_t *info) {
    closure_t *c = info->c;
    bool changed = false;
    bool more = true;
    while (more) {
        more = false;
        for (int i = 0; i < c->blocks->count; ++i) {
            more |= select_branch(info, c->blocks->take[i]);
        }
        changed |= more;
    }
    if (changed) {
        for (int i = 0; i < c->blocks->count; ++i) {
            ((basic_block_t *) c->blocks->take[i])->id = i;
        }
    }
    return changed;
}

// the var and the bits of the int or bool immediate a `BEE/BNE v, k` (either order) tests, NULL for another op
static lir_var_t *eq_branch_test(lir_op_t *op, uint64_t *k) {
    if (!op || (op->code != LIR_OPCODE_BEE && op->code != LIR_OPCODE_BNE) || !op->first || !op->second) {
        return NULL;
    }
    lir_operand_t *var = op->first->assert_type == LIR_OPERAND_VAR ? op->first : op->second;
    lir_operand_t *imm = var == op->first ? op->second : op->first;
    if (var->assert_type != LIR_OPERAND_VAR) {
        return NULL;
    }
    // a bool is a u8 var
    lir_var_t *v = var->value;
    type_kind kind = v->type.map_imm_kind;
    int64_t value;
    bool b;
    if (!is_integer(kind)) {
        return NULL;
    }
    if (bool_imm(imm, &b)) {
        *k = b;
    } else if (int_imm(imm, &value)) {
        int bits = type_kind_sizeof(kind) * 8;
        *k = bits >= 64 ? (uint64_t) value : (uint64_t) value & ((1ULL << bits) - 1);
    } else {
        return NULL;
    }
    return v;
}

static bool block_has(basic_block_t *block, lir_op_t *op) {
    LINKED_FOR(block->operations) {
        if (LINKED_VALUE() == op) {
            return true;
        }
    }
    return false;
}

static int pred_index(basic_block_t *block, basic_block_t *pred) {
    for (int i = 0; i < block->preds->count; ++i) {
        if (block->preds->take[i] == pred) {
            return i;
        }
    }
    return -1;
}

// the value bodies of the phis of block, one value a pred
static slice_t *phi_bodies(basic_block_t *block) {
    slice_t *bodies = slice_new();
    for (linked_node *node = linked_first(block->operations)->succ; node->value && OP(node)->code == LIR_OPCODE_PHI;
         node = node->succ) {
        slice_push(bodies, OP(node)->first->value);
    }
    return bodies;
}

static bool phis_match(basic_block_t *block) {
    slice_t *bodies = phi_bodies(block);
    bool match = true;
    for (int i = 0; i < bodies->count; ++i) {
        match &= ((slice_t *) bodies->take[i])->count == block->preds->count;
    }
    slice_free(bodies);
    return match;
}

// a new pred of block brings each phi what the pred at index does (push the pred after)
static void phis_dup(basic_block_t *block, int index) {
    slice_t *bodies = phi_bodies(block);
    for (int i = 0; i < bodies->count; ++i) {
        slice_t *body = bodies->take[i];
        lir_var_t *v = NEW(lir_var_t);
        *v = *(lir_var_t *) body->take[index];
        slice_push(body, v);
    }
    slice_free(bodies);
}

// the pred at index goes, with what it brings each phi
static void pred_drop(basic_block_t *block, int index) {
    slice_t *bodies = phi_bodies(block);
    for (int i = 0; i < bodies->count; ++i) {
        slice_remove(bodies->take[i], index);
    }
    slice_free(bodies);
    slice_remove(block->preds, index);
}

// what thread_known_branch asks of v == k, with what it found out per block
typedef struct {
    lir_var_t *v;
    lir_op_t *def; // the op that makes v
    uint64_t k;
    table_t *known; // block name -> 2 + what block_known found, 1 while it is being found
} known_query_t;

static int block_known(known_query_t *q, basic_block_t *b);

/**
 * Whether v == k whenever from goes on to to: 1 it is, 0 it is not, -1 not known. A `BEE/BNE v, c` that ends from and
 * goes to `to` on one outcome only says v == c or v != c; otherwise from knows what all its preds know
 */
static int edge_known(known_query_t *q, basic_block_t *from, basic_block_t *to) {
    linked_node *end = linked_last(from->operations);
    lir_op_t *test = end && end->value ? OP(end) : NULL;
    lir_op_t *bal = NULL;
    if (test && test->code == LIR_OPCODE_BAL) {
        bal = test;
        test = end->prev && end->prev->value ? OP(end->prev) : NULL;
    }
    uint64_t c;
    lir_var_t *t = eq_branch_test(test, &c);
    if (t && str_equal(t->ident, q->v->ident)) {
        bool taken = str_equal(branch_label(test), to->name);
        bool falls = bal && str_equal(branch_label(bal), to->name);
        // BEE v, c is taken when v == c, BNE v, c when v != c
        bool eq = taken == (test->code == LIR_OPCODE_BEE);
        if (taken != falls && (eq || c == q->k)) {
            return eq && c == q->k;
        }
    }
    return block_known(q, from);
}

/**
 * Whether v == k when b runs: what all the preds of b know of it, each found once a query, as LazyValueInfo of LLVM
 * finds the value of a block: a block still being found, a loop back to it, knows nothing, and so does the block of
 * def, which knows nothing of the v it makes
 */
static int block_known(known_query_t *q, basic_block_t *b) {
    intptr_t found = (intptr_t) table_get(q->known, b->name);
    if (found) {
        return found == 1 ? -1 : (int) found - 2;
    }
    if (block_has(b, q->def) || b->preds->count == 0) {
        return -1;
    }
    table_set(q->known, b->name, (void *) 1);
    int known = -1;
    for (int i = 0; i < b->preds->count; ++i) {
        int r = edge_known(q, b->preds->take[i], b);
        if (r < 0 || (i > 0 && r != known)) {
            known = -1;
            break;
        }
        known = r;
    }
    table_set(q->known, b->name, (void *) (intptr_t) (known + 2));
    return known;
}

/**
 * A block that only branches on `v == k`, which a test before it decided already for a pred: the pred goes straight
 * to the succ the branch takes, and brings the phis there what the block did, values made before the block. `if is_x
 * {..} else {..}; if is_x {..}` tests is_x once, the row of `if dir == ROW && has_x {..} else if dir == COLUMN {..}`
 * skips the second test. The last pred stays when no other would reach the other target, and the edges of the block
 * to a target with other preds now are split: the register allocator puts the moves of an edge in the block at one
 * end. A block that goes nowhere then is dropped, and a pred that goes to the block after it takes its place, where
 * that edge falls through as the block's did
 */
static bool thread_known_branch(info_t *info, basic_block_t *e) {
    closure_t *c = info->c;
    lir_op_t *ops[2];
    if (e == c->entry || e->back_edge_to || block_body(e, ops, 2) != 2 ||
        ops[1]->code != LIR_OPCODE_BAL || strstr(e->name, MATCH_IDENT)) {
        return false;
    }
    uint64_t k;
    lir_var_t *v = eq_branch_test(ops[0], &k);
    lir_op_t *def = v && !pinned(info, v) ? single_def(info, v) : NULL;
    basic_block_t *x = succ_named(e, branch_label(ops[0]));
    basic_block_t *y = succ_named(e, branch_label(ops[1]));
    if (!def || !x || !y || x == y || x == e || y == e || !phis_match(x) || !phis_match(y)) {
        return false;
    }

    slice_t *preds = slice_new();
    slice_t *targets = slice_new();
    bool to_x = false;
    bool to_y = false;
    known_query_t q = {.v = v, .def = def, .k = k, .known = table_new()};
    for (int i = 0; i < e->preds->count; ++i) {
        basic_block_t *pred = e->preds->take[i];
        linked_node *end = linked_last(pred->operations);
        if (pred == e || pred->succs->count != 1 || !end->value || OP(end)->code != LIR_OPCODE_BAL) {
            continue;
        }
        int known = edge_known(&q, pred, e);
        // BEE v, k goes to x when v == k
        basic_block_t *target = (known == 1) == (ops[0]->code == LIR_OPCODE_BEE) ? x : y;
        if (known < 0 || target == pred || target->back_edge_to) {
            continue;
        }
        to_x |= target == x;
        to_y |= target == y;
        slice_push(preds, pred);
        slice_push(targets, target);
    }
    table_free(q.known);
    if (preds->count == e->preds->count && !(to_x && to_y)) {
        preds->count--;
    }
    int at = block_at(c, e);
    basic_block_t *next = at + 1 < c->blocks->count ? c->blocks->take[at + 1] : NULL;
    basic_block_t *mover = NULL;
    for (int i = 0; i < preds->count; ++i) {
        basic_block_t *pred = preds->take[i];
        basic_block_t *target = targets->take[i];
        lir_op_t *jump = OP(linked_last(pred->operations));
        lir_operand_t *label = lir_label_operand(target->name, true);
        label->pos = jump->output->pos;
        jump->output = label;
        pred->succs->take[0] = target;
        phis_dup(target, pred_index(target, e));
        slice_push(target->preds, pred);
        slice_remove(e->preds, pred_index(e, pred));
        if (target == next && pred != c->entry) {
            mover = pred;
        }
    }
    bool changed = preds->count > 0;
    slice_free(preds);
    slice_free(targets);
    if (!changed) {
        return false;
    }
    basic_block_t *succs[2] = {x, y};
    for (int i = 0; i < 2; ++i) {
        if (e->preds->count == 0) {
            pred_drop(succs[i], pred_index(succs[i], e));
        } else if (succs[i]->preds->count > 1) {
            split_edge(c, e, succs[i]);
        }
    }
    if (e->preds->count == 0) {
        remove_block(c, e);
        if (mover) {
            remove_block(c, mover);
            slice_insert(c->blocks, block_at(c, next), mover);
        }
    }
    return true;
}

// marks the blocks a back edge of a depth first walk from the entry goes to, the headers of the loops
static void mark_loop_headers(closure_t *c) {
    uint32_t on_path = lir_walk_new(c);
    uint32_t left = lir_walk_new(c); // the walk came to the block and left it
    slice_t *path = slice_new(); // the blocks of the walk, each with the index of its next succ
    slice_t *next = slice_new();
    c->entry->walk = on_path;
    slice_push(path, c->entry);
    slice_push(next, 0);
    while (path->count > 0) {
        basic_block_t *b = path->take[path->count - 1];
        intptr_t i = (intptr_t) next->take[next->count - 1];
        if (i == b->succs->count) {
            b->walk = left;
            path->count--;
            next->count--;
            continue;
        }
        next->take[next->count - 1] = (void *) (i + 1);
        basic_block_t *s = b->succs->take[i];
        if (s->walk == on_path) {
            s->back_edge_to = true;
        } else if (s->walk != left) {
            s->walk = on_path;
            slice_push(path, s);
            slice_push(next, 0);
        }
    }
    slice_free(path);
    slice_free(next);
}

/**
 * Up to a fixpoint, as LLVM's JumpThreading, which keeps the loop headers out for the same reason: a branch threaded
 * into or over a header makes a loop of two entries, and with the headers out each thread takes an edge further
 * along a path without a cycle, so the rounds end
 */
static bool thread_known_branches(info_t *info) {
    closure_t *c = info->c;
    mark_loop_headers(c);
    bool changed = false;
    for (bool more = true; more;) {
        more = false;
        for (int i = 0; i < c->blocks->count; ++i) {
            more |= thread_known_branch(info, c->blocks->take[i]);
        }
        changed |= more;
    }
    if (changed) {
        info->stale = true;
        for (int i = 0; i < c->blocks->count; ++i) {
            ((basic_block_t *) c->blocks->take[i])->id = i;
        }
    }
    return changed;
}

// the integer or bool constant o is
static bool imm_int(lir_operand_t *o, int64_t *out) {
    if (!o || o->assert_type != LIR_OPERAND_IMM) {
        return false;
    }
    lir_imm_t *imm = o->value;
    return lir_fold_normalize(imm->kind, imm->kind == TYPE_BOOL ? imm->bool_value : imm->int_value, out);
}

// the walk to the blocks a path from the entry reaches, the edge of each block to its cut, by block_index, left out
static uint32_t reached_blocks(closure_t *c, basic_block_t **cut) {
    uint32_t walk = lir_walk_new(c);
    slice_t *todo = slice_new();
    lir_walk_enter(c->entry, walk);
    slice_push(todo, c->entry);
    while (todo->count > 0) {
        basic_block_t *b = todo->take[--todo->count];
        for (int i = 0; i < b->succs->count; ++i) {
            basic_block_t *s = b->succs->take[i];
            if (s != cut[block_index(c, b)] && lir_walk_enter(s, walk)) {
                slice_push(todo, s);
            }
        }
    }
    slice_free(todo);
    return walk;
}

// the block that the branch of two constants ending b never goes to, NULL when b ends otherwise
static basic_block_t *constant_branch_gone(basic_block_t *b, bool *taken) {
    linked_node *bal_node = linked_last(b->operations);
    if (!bal_node->value || OP(bal_node)->code != LIR_OPCODE_BAL || !bal_node->prev || !bal_node->prev->value) {
        return NULL;
    }
    lir_op_t *br = OP(bal_node->prev);
    int64_t x, y;
    if (!lir_op_branch_cmp(br) || !imm_int(br->first, &x) || !imm_int(br->second, &y) ||
        !lir_fold_compare(br->code, x, y, taken)) {
        return NULL;
    }
    basic_block_t *gone = succ_named(b, branch_label(*taken ? OP(bal_node) : br));
    assert(gone);
    return gone;
}

/**
 * A branch of two constants, the test of a `for true` that a break leaves, goes the same way each time: it is a jump
 * or nothing, as LLVM's ConstantFoldTerminator makes it, and the blocks no path reaches any more go with what they
 * bring the phis of the blocks they went to (removeUnreachableBlocks). A function whose end no path would reach, a
 * `for true` with no break or return, keeps its branches: the epilogue and the stubs of the safepoints are made in the
 * end block
 */
static bool fold_constant_branches(info_t *info) {
    closure_t *c = info->c;
    basic_block_t **cut = NULL;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *b = c->blocks->take[i];
        bool taken;
        basic_block_t *gone = constant_branch_gone(b, &taken);
        if (gone) {
            if (!cut) {
                cut = calloc(c->blocks->count, sizeof(basic_block_t *));
            }
            cut[i] = gone;
        }
    }
    if (!cut) {
        return false;
    }
    uint32_t walk = reached_blocks(c, cut);
    bool reaches_end = false;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *b = c->blocks->take[i];
        reaches_end |= b->walk == walk && str_equal(b->name, c->end_label);
    }
    if (!reaches_end) {
        free(cut);
        return false;
    }
    info->stale = true;

    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *b = c->blocks->take[i];
        bool taken;
        basic_block_t *gone = cut[i] ? constant_branch_gone(b, &taken) : NULL;
        if (!gone) {
            continue;
        }
        linked_node *bal_node = linked_last(b->operations);
        lir_op_t *bal = OP(bal_node);
        if (taken) {
            lir_operand_t *label = lir_label_operand(branch_label(OP(bal_node->prev)), true);
            label->pos = bal->output->pos;
            bal->output = label;
        }
        linked_remove(b->operations, bal_node->prev);
        for (int k = 0; k < b->succs->count; ++k) {
            if (b->succs->take[k] == gone) {
                slice_remove(b->succs, k);
                break;
            }
        }
        pred_drop(gone, pred_index(gone, b));
    }
    free(cut);

    slice_t *kept = slice_new();
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *b = c->blocks->take[i];
        if (b->walk == walk) {
            slice_push(kept, b);
            continue;
        }
        for (int k = 0; k < b->succs->count; ++k) {
            basic_block_t *s = b->succs->take[k];
            pred_drop(s, pred_index(s, b));
        }
    }
    c->blocks = kept;
    for (int i = 0; i < c->blocks->count; ++i) {
        ((basic_block_t *) c->blocks->take[i])->id = i;
    }
    return true;
}

// ---------------------------------------------------------------------------------------------------------------------
// values computed or loaded before, compares a branch before them decided, and what a loop computes the same each round

static basic_block_t *block_of(closure_t *c, int i) {
    return c->blocks->take[i];
}

/**
 * A scalar in memory, [base + index * scale + offset], base and index by the values they hold
 */
typedef struct {
    int base;
    int index; // -1 for none
    int scale;
    int64_t offset;
    int64_t size;
    int cls; // reg_cls of its kind
    int slot; // the frame slot base is the address of, 0 for another base
    bool private; // that slot is only reached through its address vars (slots_t)
    bool header; // a field of a vec header
    bool apart; // an access that cannot be to a field of a vec header
} place_t;

// a memory operand of an op of values, which stays one unless the value is wanted again
typedef struct {
    linked_t *ops;
    linked_node *node;
    lir_operand_t **operand;
    lir_flag_t pos;
    int block;
    lir_operand_t *value; // the var a load of its own put it in, NULL before
} read_t;

// a place whose value a var or an immediate holds
typedef struct {
    place_t at;
    lir_operand_t *value; // NULL for what read holds
    read_t *read;
} loaded_t;

typedef struct {
    int count;
    int cap;
    void *items;
} vec_t;

static void *vec_add(vec_t *v, size_t size) {
    if (v->count == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 8;
        v->items = realloc(v->items, v->cap * size);
    }
    return (char *) v->items + size * v->count++;
}

// the memory a block writes: the scalars it stores, or anything
typedef struct {
    vec_t stores; // place_t
    bool any;
} writes_t;

#define EXPR_WORDS 16

// an op by what it computes: the opcode, the class of the output, the operands
typedef struct {
    int n;
    int64_t words[EXPR_WORDS];
    uint64_t hash;
    int value; // the var that holds it
    int block; // where that is made
    int next;
} expr_t;

typedef struct {
    info_t *info;
    closure_t *c;
    int nblocks;
    int nrpo; // the blocks a path from the entry reaches
    int *rpo; // these in reverse postorder: a block after the blocks that dominate it
    struct var_note *vars; // by lir_var_id
    uint32_t vars_cap;
    writes_t *writes; // by block
    int budget; // the blocks loads_enter may still look at
    // expressions by hash
    int nbuckets;
    int *buckets;
    vec_t exprs;
} values_t;

typedef struct var_note {
    lir_var_t *var; // an occurrence
    lir_op_t *def; // the op that makes its value, NULL when it is no ssa_value
    int block; // where that is
    int same; // the id of the var that holds the same value and was made before, its own id for the first
    int slot; // slots_t
    bool private;
} var_note_t;

static bool reached(values_t *v, int block) {
    return block_of(v->c, block)->rpo > 0;
}

// a block dominates itself, one no path reaches dominates none and none dominates it
static bool dominates(values_t *v, int a, int b) {
    return reached(v, a) && reached(v, b) && lir_block_dominates(block_of(v->c, a), block_of(v->c, b));
}

// the block that dominates block at once, -1 for the entry and for a block no path reaches
static int idom_of(values_t *v, int block) {
    basic_block_t *domer = block_of(v->c, block)->imm_domer;
    return domer ? (int) domer->id : -1;
}

static var_note_t *note_of(values_t *v, int id) {
    return &v->vars[id];
}

static int var_id(values_t *v, lir_var_t *var) {
    uint32_t id = lir_var_id(v->c, var);
    if (id >= v->vars_cap) {
        uint32_t cap = id + id / 2;
        v->vars = realloc(v->vars, cap * sizeof(var_note_t));
        memset(v->vars + v->vars_cap, 0, (cap - v->vars_cap) * sizeof(var_note_t));
        v->vars_cap = cap;
    }
    var_note_t *note = &v->vars[id];
    if (!note->var) {
        *note = (var_note_t) {.var = var, .block = -1, .same = (int) id};
    }
    return (int) id;
}

// the var that holds what var does, -1 when var is no ssa_value
static int value_id(values_t *v, lir_var_t *var) {
    int id = var_id(v, var);
    return note_of(v, id)->def ? note_of(v, id)->same : -1;
}

// the width, register file and extension of a kind, 0 for one no register holds
static int reg_cls(type_kind k) {
    if (!reg_kind_ok(k)) {
        return 0;
    }
    bool sign = !lir_same_extension(k, TYPE_UINT64);
    return (int) type_kind_sizeof(k) * 4 + (is_vector(k) ? 2 : is_float(k) ? 1 : sign ? 3 : 0);
}

static bool header_part(lir_indirect_addr_t *addr) {
    return addr->vec_part == LIR_VEC_DATA || addr->vec_part == LIR_VEC_LENGTH;
}

/**
 * The place a memory operand names, false for one that is no scalar at a var and a constant or scaled index. By the C
 * rule of effective types, a float or an integer of 2 or 4 bytes is never a field of a vec header, which are words; a
 * byte is one only in a copy of raw memory, never as the element of a vec (LIR_VEC_ELEMENT)
 */
static bool place_of(values_t *v, lir_operand_t *o, place_t *p) {
    if (!o || o->assert_type != LIR_OPERAND_INDIRECT_ADDR) {
        return false;
    }
    lir_indirect_addr_t *addr = o->value;
    int64_t size = access_size(addr);
    if (size <= 0 || !addr->base || addr->base->assert_type != LIR_OPERAND_VAR ||
        (addr->index && addr->index->assert_type != LIR_OPERAND_VAR)) {
        return false;
    }
    int base = value_id(v, addr->base->value);
    int index = addr->index ? value_id(v, addr->index->value) : -1;
    if (base < 0 || (addr->index && index < 0)) {
        return false;
    }
    type_kind k = addr->type.map_imm_kind;
    *p = (place_t) {
            .base = base,
            .index = index,
            .scale = addr->index ? addr->scale : 0,
            .offset = addr->offset,
            .size = size,
            .cls = reg_cls(k),
            .slot = note_of(v, base)->slot,
            .private = note_of(v, base)->private,
    };
    p->header = header_part(addr);
    p->apart = !p->header && (addr->vec_part == LIR_VEC_ELEMENT || is_float(k) || size == 2 || size == 4);
    return true;
}

static bool same_place(place_t *a, place_t *b) {
    return a->base == b->base && a->index == b->index && a->scale == b->scale && a->offset == b->offset &&
           a->size == b->size && a->cls == b->cls;
}

// a store to one never changes the other
static bool places_apart(place_t *a, place_t *b) {
    bool disjoint = a->offset + a->size <= b->offset || b->offset + b->size <= a->offset;
    if (a->base == b->base && a->index == b->index && a->scale == b->scale) {
        return disjoint;
    }
    if (a->slot && b->slot) {
        return a->slot != b->slot || (a->index < 0 && b->index < 0 && disjoint);
    }
    if ((a->slot && a->private) || (b->slot && b->private)) {
        return true;
    }
    return (a->header && b->apart) || (b->header && a->apart);
}

typedef enum {
    WRITES_NOTHING,
    WRITES_PLACE,
    WRITES_ANYTHING,
} writes_kind;

static writes_kind op_writes(values_t *v, lir_op_t *op, place_t *p) {
    switch (op->code) {
        case LIR_OPCODE_UDIV:
        case LIR_OPCODE_SDIV:
        case LIR_OPCODE_UREM:
        case LIR_OPCODE_SREM:
        case LIR_OPCODE_FTOSI:
        case LIR_OPCODE_FTOUI:
        case LIR_OPCODE_BITCAST:
        case LIR_OPCODE_VLOAD:
        case LIR_OPCODE_VADD:
        case LIR_OPCODE_VSUB:
        case LIR_OPCODE_VMUL:
        case LIR_OPCODE_VDIV:
        case LIR_OPCODE_VAND:
        case LIR_OPCODE_VOR:
        case LIR_OPCODE_VXOR:
        case LIR_OPCODE_LEA:
        case LIR_OPCODE_PHI:
        case LIR_OPCODE_MOVE:
        case LIR_OPCODE_BAL:
        case LIR_OPCODE_LABEL:
        case LIR_OPCODE_NOP:
        case LIR_OPCODE_FN_BEGIN:
        case LIR_OPCODE_FN_END:
        case LIR_OPCODE_RETURN:
        case LIR_OPCODE_FSQRT:
            break;
        default:
            if (!computes(op->code) && !lir_op_branch_cmp(op)) {
                return WRITES_ANYTHING;
            }
    }
    lir_operand_t *out = op->output;
    if (out && out->assert_type == LIR_OPERAND_VAR) {
        return info_of(v->info, out->value)->addressed ? WRITES_ANYTHING : WRITES_NOTHING;
    }
    if (!out || out->assert_type == LIR_OPERAND_PARAMS || out->assert_type == LIR_OPERAND_SYMBOL_LABEL) {
        return WRITES_NOTHING;
    }
    return place_of(v, out, p) ? WRITES_PLACE : WRITES_ANYTHING;
}

static values_t values_build(info_t *info) {
    closure_t *c = info->c;
    ssa_domers(c);
    values_t v = {.info = info, .c = c, .nblocks = c->blocks->count, .vars_cap = c->var_count + c->var_count / 4 + 16};
    v.budget = 64 * v.nblocks + 4096;
    v.rpo = calloc(v.nblocks + 1, sizeof(int));
    for (int i = 0; i < v.nblocks; ++i) {
        assert(block_of(c, i)->id == (uint64_t) i);
        if (reached(&v, i)) {
            v.rpo[block_of(c, i)->rpo - 1] = i;
            v.nrpo++;
        }
    }
    v.vars = calloc(v.vars_cap, sizeof(var_note_t));
    slice_t *vars = slice_new();
    for (int i = 0; i < c->blocks->count; ++i) {
        LINKED_FOR(block_of(c, i)->operations) {
            lir_op_t *op = LINKED_VALUE();
            vars->count = 0;
            op_vars_into(op, vars);
            for (int k = 0; k < vars->count; ++k) {
                lir_var_t *var = vars->take[k];
                int id = var_id(&v, var);
                if (is_def(var) && ssa_value(info, var)) {
                    var_note_t *note = note_of(&v, id);
                    note->var = var;
                    note->def = op;
                    note->block = i;
                }
            }
        }
    }
    slice_free(vars);
    slots_t slots = slots_build(c);
    for (uint32_t i = 0; i < slots.vars; ++i) {
        note_of(&v, (int) i)->slot = slots.slot_of[i];
        note_of(&v, (int) i)->private = slots.slot_of[i] && !slots.escaped[slots.slot_of[i]];
    }
    free(slots.slot_of);
    free(slots.escaped);
    return v;
}

// what each block writes, by the values known now
static void values_writes(values_t *v) {
    v->writes = calloc(v->nblocks + 1, sizeof(writes_t));
    for (int i = 0; i < v->nblocks; ++i) {
        writes_t *w = &v->writes[i];
        LINKED_FOR(block_of(v->c, i)->operations) {
            place_t p;
            writes_kind kind = op_writes(v, LINKED_VALUE(), &p);
            if (kind == WRITES_ANYTHING) {
                w->any = true;
                break;
            }
            if (kind == WRITES_PLACE) {
                *(place_t *) vec_add(&w->stores, sizeof(place_t)) = p;
            }
        }
    }
}

static void values_free(values_t *v) {
    for (int i = 0; v->writes && i < v->nblocks; ++i) {
        free(v->writes[i].stores.items);
    }
    free(v->writes);
    free(v->rpo);
    free(v->vars);
    free(v->exprs.items);
    free(v->buckets);
}

// an operand by its value, two words into w: false for one that is no var with a value and no immediate
static bool operand_words(values_t *v, lir_operand_t *o, int64_t *w) {
    if (o->assert_type == LIR_OPERAND_VAR) {
        int id = value_id(v, o->value);
        int cls = reg_cls(((lir_var_t *) o->value)->type.map_imm_kind);
        w[0] = 1 | cls << 8;
        w[1] = id;
        return id >= 0 && cls;
    }
    if (o->assert_type == LIR_OPERAND_IMM) {
        lir_imm_t *imm = o->value;
        if (!is_number(imm->kind) && imm->kind != TYPE_BOOL && imm->kind != TYPE_ANYPTR) {
            return false;
        }
        int64_t value = (int64_t) imm->uint_value;
        if (imm->kind == TYPE_BOOL || is_integer(imm->kind)) {
            lir_fold_normalize(imm->kind, imm->kind == TYPE_BOOL ? imm->bool_value : imm->int_value, &value);
        } else if (imm->kind == TYPE_FLOAT32) {
            uint32_t bits;
            memcpy(&bits, &imm->f32_value, sizeof(bits));
            value = bits;
        }
        w[0] = 2 | imm->kind << 8;
        w[1] = value;
        return true;
    }
    return false;
}

static bool commutes(lir_opcode_t code) {
    return code == LIR_OPCODE_ADD || code == LIR_OPCODE_MUL || code == LIR_OPCODE_AND || code == LIR_OPCODE_OR ||
           code == LIR_OPCODE_XOR || code == LIR_OPCODE_SEE || code == LIR_OPCODE_SNE;
}

// op as an expression, false for one that is not made of its operands' values alone
static bool expr_of(values_t *v, lir_op_t *op, expr_t *e) {
    if (!op->output || op->output->assert_type != LIR_OPERAND_VAR || !op->first) {
        return false;
    }
    int cls = reg_cls(((lir_var_t *) op->output->value)->type.map_imm_kind);
    if (!cls) {
        return false;
    }
    e->words[0] = op->code | (int64_t) cls << 16 | (int64_t) (op->code == LIR_OPCODE_SELECT ? op->cond : 0) << 32;
    e->n = 1;
    if (op->code == LIR_OPCODE_LEA) {
        if (op->first->assert_type == LIR_OPERAND_STACK) {
            lir_stack_t *stack = op->first->value;
            e->words[e->n++] = stack->slot;
            e->words[e->n++] = (int64_t) (intptr_t) stack->agg;
        } else if (op->first->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
            lir_indirect_addr_t *addr = op->first->value;
            if (!addr->base || addr->base->assert_type != LIR_OPERAND_VAR ||
                (addr->index && addr->index->assert_type != LIR_OPERAND_VAR)) {
                return false;
            }
            e->words[1] = value_id(v, addr->base->value);
            e->words[2] = addr->index ? value_id(v, addr->index->value) : 0;
            e->words[3] = addr->index ? addr->scale : 0;
            e->words[4] = addr->offset;
            e->n = 5;
            if (e->words[1] < 0 || e->words[2] < 0) {
                return false;
            }
        } else {
            return false;
        }
    } else if (op->code == LIR_OPCODE_MOVE) {
        if (op->first->assert_type != LIR_OPERAND_IMM || !operand_words(v, op->first, e->words + 1)) {
            return false;
        }
        e->n = 3;
    } else if (op->code == LIR_OPCODE_SELECT) {
        slice_t *args = op->first->value;
        for (int i = 0; i < args->count; ++i) {
            if (e->n + 2 > EXPR_WORDS || !operand_words(v, args->take[i], e->words + e->n)) {
                return false;
            }
            e->n += 2;
        }
    } else if (computes(op->code) || op->code == LIR_OPCODE_SDIV || op->code == LIR_OPCODE_UDIV ||
               op->code == LIR_OPCODE_SREM || op->code == LIR_OPCODE_UREM || op->code == LIR_OPCODE_FTOSI ||
               op->code == LIR_OPCODE_FTOUI || op->code == LIR_OPCODE_BITCAST || op->code == LIR_OPCODE_FSQRT) {
        lir_operand_t *ins[] = {op->first, op->second, op->addend};
        for (int i = 0; i < 3; ++i) {
            if (!ins[i]) {
                continue;
            }
            if (!operand_words(v, ins[i], e->words + e->n)) {
                return false;
            }
            e->n += 2;
        }
        if (commutes(op->code) && e->n == 5 &&
            (e->words[1] > e->words[3] || (e->words[1] == e->words[3] && e->words[2] > e->words[4]))) {
            int64_t a = e->words[1], b = e->words[2];
            e->words[1] = e->words[3];
            e->words[2] = e->words[4];
            e->words[3] = a;
            e->words[4] = b;
        }
    } else {
        return false;
    }
    uint64_t h = 14695981039346656037ULL;
    for (int i = 0; i < e->n; ++i) {
        h = (h ^ (uint64_t) e->words[i]) * 1099511628211ULL;
        h ^= h >> 29;
    }
    e->hash = h;
    return true;
}

// the var that holds e in a block that dominates block, -1 for none
static int expr_find(values_t *v, expr_t *e, int block) {
    expr_t *exprs = v->exprs.items;
    for (int i = v->buckets[e->hash & (v->nbuckets - 1)]; i >= 0; i = exprs[i].next) {
        if (exprs[i].hash == e->hash && exprs[i].n == e->n &&
            memcmp(exprs[i].words, e->words, e->n * sizeof(int64_t)) == 0 && dominates(v, exprs[i].block, block)) {
            return exprs[i].value;
        }
    }
    return -1;
}

static void expr_add(values_t *v, expr_t *e, int value, int block) {
    int at = v->exprs.count;
    expr_t *slot = vec_add(&v->exprs, sizeof(expr_t));
    *slot = *e;
    slot->value = value;
    slot->block = block;
    slot->next = v->buckets[e->hash & (v->nbuckets - 1)];
    v->buckets[e->hash & (v->nbuckets - 1)] = at;
}

// how a compares to b, as sets of these, signed and unsigned
#define REL_LT 1
#define REL_EQ 2
#define REL_GT 4
#define REL_ALL 7

typedef struct {
    int s; // signed
    int u; // unsigned
} rel_t;

static int rel_swap(int r) {
    return (r & REL_EQ) | (r & REL_LT ? REL_GT : 0) | (r & REL_GT ? REL_LT : 0);
}

// what holds when the compare branch is taken
static bool rel_of(lir_opcode_t code, rel_t *r) {
    *r = (rel_t) {REL_ALL, REL_ALL};
    switch (code) {
        case LIR_OPCODE_BEE:
            *r = (rel_t) {REL_EQ, REL_EQ};
            return true;
        case LIR_OPCODE_BNE:
            *r = (rel_t) {REL_LT | REL_GT, REL_LT | REL_GT};
            return true;
        case LIR_OPCODE_BLT:
            r->s = REL_LT;
            break;
        case LIR_OPCODE_BLE:
            r->s = REL_LT | REL_EQ;
            break;
        case LIR_OPCODE_BGT:
            r->s = REL_GT;
            break;
        case LIR_OPCODE_BGE:
            r->s = REL_GT | REL_EQ;
            break;
        case LIR_OPCODE_BULT:
            r->u = REL_LT;
            break;
        case LIR_OPCODE_BULE:
            r->u = REL_LT | REL_EQ;
            break;
        case LIR_OPCODE_BUGT:
            r->u = REL_GT;
            break;
        case LIR_OPCODE_BUGE:
            r->u = REL_GT | REL_EQ;
            break;
        default:
            return false;
    }
    return true;
}

// what of it holds when the branch is not taken
static rel_t rel_not(rel_t r) {
    return (rel_t) {r.s == REL_ALL ? REL_ALL : REL_ALL & ~r.s, r.u == REL_ALL ? REL_ALL : REL_ALL & ~r.u};
}

// equal or not is the same signed and unsigned
static void rel_and(rel_t *r, rel_t more) {
    r->s &= more.s;
    r->u &= more.u;
    if (!(r->s & REL_EQ) || !(r->u & REL_EQ)) {
        r->s &= ~REL_EQ;
        r->u &= ~REL_EQ;
    } else if (r->s == REL_EQ || r->u == REL_EQ) {
        r->s = r->u = REL_EQ;
    }
}

// an integer a compare looks at: a var by its value, or a constant
typedef struct {
    int value; // -1 for a constant
    int64_t k;
    int size;
} term_t;

static bool term_of(values_t *v, lir_operand_t *o, term_t *t) {
    if (!o) {
        return false;
    }
    if (imm_int(o, &t->k)) {
        // the signed value of its bits, as the vars are taken
        int bits = type_kind_sizeof(((lir_imm_t *) o->value)->kind) * 8;
        if (bits < 64) {
            t->k = (int64_t) ((uint64_t) t->k << (64 - bits)) >> (64 - bits);
        }
        t->value = -1;
        t->size = 0;
        return true;
    }
    if (o->assert_type != LIR_OPERAND_VAR) {
        return false;
    }
    type_kind k = ((lir_var_t *) o->value)->type.map_imm_kind;
    t->value = value_id(v, o->value);
    t->size = type_kind_sizeof(k);
    t->k = 0;
    return t->value >= 0 && (is_integer(k) || k == TYPE_ANYPTR);
}

static bool same_term(term_t *a, term_t *b) {
    return a->value == b->value && (a->value < 0 ? a->k == b->k : a->size == b->size);
}

#define FACT_STEPS 64

/**
 * The compare branch that a path to block takes last, block having one pred: what it says of its operands on the edge.
 */
static bool edge_fact(values_t *v, int block, term_t *a, term_t *b, rel_t *r) {
    basic_block_t *to = block_of(v->c, block);
    if (to->preds->count != 1) {
        return false;
    }
    basic_block_t *from = to->preds->take[0];
    linked_node *end = linked_last(from->operations);
    if (from == to || !end || !end->value || OP(end)->code != LIR_OPCODE_BAL || !end->prev || !end->prev->value) {
        return false;
    }
    lir_op_t *br = OP(end->prev);
    if (!lir_op_branch_cmp(br) || !rel_of(br->code, r) || !term_of(v, br->first, a) || !term_of(v, br->second, b)) {
        return false;
    }
    bool taken = str_equal(branch_label(br), to->name);
    bool falls = str_equal(branch_label(OP(end)), to->name);
    if (taken == falls) {
        return false;
    }
    if (falls) {
        *r = rel_not(*r);
    }
    return true;
}

#define NONNEG_DEPTH 6
#define NONNEG_BUDGET 256

typedef struct {
    int phis[NONNEG_DEPTH * 2]; // the phis being asked about: true for them unless another value of theirs is not
    int n;
    int budget; // the steps left
} asked_t;

static bool nonneg(values_t *v, term_t *t, int block, int depth, asked_t *asked);

// a branch before block says that t is less than another integer (at most: no overflow of t + 1), or at least one
// that is not negative
static bool bounded_above(values_t *v, term_t *t, int block) {
    for (int step = 0; step < FACT_STEPS && block >= 0; ++step, block = idom_of(v, block)) {
        term_t a, b;
        rel_t r;
        if (edge_fact(v, block, &a, &b, &r) &&
            ((same_term(&a, t) && r.s == REL_LT) || (same_term(&b, t) && r.s == REL_GT))) {
            return true;
        }
    }
    return false;
}

static bool known_nonneg(values_t *v, term_t *t, int block, int depth, asked_t *asked) {
    for (; asked->budget > 0 && block >= 0; block = idom_of(v, block)) {
        term_t a, b;
        rel_t r;
        asked->budget--;
        if (!edge_fact(v, block, &a, &b, &r)) {
            continue;
        }
        bool least = same_term(&a, t);
        if (!least && !same_term(&b, t)) {
            continue;
        }
        int s = least ? r.s : rel_swap(r.s);
        term_t *other = least ? &b : &a;
        if (s & REL_LT) {
            continue;
        }
        if (other->value < 0 ? other->k >= (s == REL_GT ? -1 : 0) : nonneg(v, other, block, depth + 1, asked)) {
            return true;
        }
    }
    return false;
}

/**
 * Whether t, signed, is not negative in block: a constant, a widened unsigned, what a mask or a shift of zeros in
 * leaves, a var that starts so and only goes up by one below a bound, or what a branch before says
 */
static bool nonneg(values_t *v, term_t *t, int block, int depth, asked_t *asked) {
    if (t->value < 0) {
        return t->k >= 0;
    }
    if (depth > NONNEG_DEPTH || asked->budget-- <= 0) {
        return false;
    }
    var_note_t *note = note_of(v, t->value);
    lir_op_t *def = note->def;
    term_t a, b;
    switch (def->code) {
        case LIR_OPCODE_MOVE:
            if (term_of(v, def->first, &a) && (a.value < 0 || a.size == t->size) &&
                nonneg(v, &a, note->block, depth + 1, asked)) {
                return true;
            }
            if (def->first->assert_type == LIR_OPERAND_INDIRECT_ADDR &&
                ((lir_indirect_addr_t *) def->first->value)->vec_part == LIR_VEC_LENGTH) {
                return true;
            }
            break;
        case LIR_OPCODE_UEXT:
            if (def->first->assert_type == LIR_OPERAND_VAR &&
                type_kind_sizeof(((lir_var_t *) def->first->value)->type.map_imm_kind) < t->size) {
                return true;
            }
            break;
        case LIR_OPCODE_USHR: // a count of the width or more shifts by less, as the machine does it
            if (term_of(v, def->second, &b) && b.value < 0 && b.k > 0 && b.k < t->size * 8) {
                return true;
            }
            break;
        case LIR_OPCODE_AND:
            if ((term_of(v, def->second, &b) && nonneg(v, &b, note->block, depth + 1, asked)) ||
                (term_of(v, def->first, &a) && nonneg(v, &a, note->block, depth + 1, asked))) {
                return true;
            }
            break;
        case LIR_OPCODE_SSHR:
        case LIR_OPCODE_SDIV:
            if (term_of(v, def->first, &a) && term_of(v, def->second, &b) && b.value < 0 && b.k > 0 &&
                nonneg(v, &a, note->block, depth + 1, asked)) {
                return true;
            }
            break;
        case LIR_OPCODE_ADD:
            if (term_of(v, def->first, &a) && term_of(v, def->second, &b) && b.value < 0 && b.k == 1 && a.value >= 0 &&
                a.size == t->size && bounded_above(v, &a, note->block) &&
                nonneg(v, &a, note->block, depth + 1, asked)) {
                return true;
            }
            break;
        case LIR_OPCODE_PHI: {
            for (int i = 0; i < asked->n; ++i) {
                if (asked->phis[i] == t->value) {
                    return true;
                }
            }
            if (asked->n == NONNEG_DEPTH * 2) {
                return false;
            }
            int before = asked->n;
            asked->phis[asked->n++] = t->value;
            slice_t *body = def->first->value;
            slice_t *preds = block_of(v->c, note->block)->preds;
            bool all = body->count == preds->count;
            for (int i = 0; i < body->count && all; ++i) {
                lir_var_t *in = body->take[i];
                a = (term_t) {.value = value_id(v, in), .size = type_kind_sizeof(in->type.map_imm_kind)};
                all = a.value >= 0 && a.size == t->size &&
                      nonneg(v, &a, (int) ((basic_block_t *) preds->take[i])->id, depth + 1, asked);
            }
            if (all) {
                return true;
            }
            asked->n = before; // what was found with it taken for true does not hold
            break;
        }
        default:
            break;
    }
    return known_nonneg(v, t, block, depth, asked);
}

// what the branches before block, and the values themselves, say of a compared to b
static rel_t rel_known(values_t *v, term_t *a, term_t *b, int block) {
    rel_t known = {REL_ALL, REL_ALL};
    if (same_term(a, b)) {
        return (rel_t) {REL_EQ, REL_EQ};
    }
    int at = block;
    for (int step = 0; step < FACT_STEPS && at >= 0; ++step, at = idom_of(v, at)) {
        term_t x, y;
        rel_t r;
        if (!edge_fact(v, at, &x, &y, &r)) {
            continue;
        }
        if (same_term(&x, a) && same_term(&y, b)) {
            rel_and(&known, r);
        } else if (same_term(&x, b) && same_term(&y, a)) {
            rel_and(&known, (rel_t) {rel_swap(r.s), rel_swap(r.u)});
        }
    }
    return known;
}

// whether the compare branch code of a and b is taken in block: 1 it is, 0 it is not, -1 not known
static int compare_known(values_t *v, lir_opcode_t code, term_t *a, term_t *b, int block) {
    rel_t want;
    if (!rel_of(code, &want) || (a->value < 0 && b->value < 0)) {
        return -1;
    }
    rel_t known = rel_known(v, a, b, block);
    for (int round = 0; round < 2; ++round) {
        if (!(known.s & ~want.s) && !(known.u & ~want.u)) {
            return 1;
        }
        if (!(known.s & want.s) || !(known.u & want.u)) {
            return 0;
        }
        // below a bound and not negative is below it unsigned too
        if (round == 0 && want.u != REL_ALL && want.s == REL_ALL && known.s != REL_ALL) {
            asked_t asked = {.budget = NONNEG_BUDGET};
            bool above = !(known.s & REL_LT);
            term_t *low = above ? b : a;
            if ((known.s & REL_LT && known.s & REL_GT) || !nonneg(v, low, block, 0, &asked)) {
                return -1;
            }
            known.u &= known.s;
        } else {
            break;
        }
    }
    return -1;
}

#define LOADED_MAX 64

typedef struct {
    int n;
    loaded_t *items;
} loads_t;

static void loads_kill(loads_t *l, place_t *store) {
    int kept = 0;
    for (int i = 0; i < l->n; ++i) {
        if (places_apart(&l->items[i].at, store)) {
            l->items[kept++] = l->items[i];
        }
    }
    l->n = kept;
}

static void loads_add(loads_t *l, place_t *at, lir_operand_t *value, read_t *read) {
    if (l->n == LOADED_MAX) {
        memmove(l->items, l->items + 1, (LOADED_MAX - 1) * sizeof(loaded_t));
        l->n--;
    }
    l->items[l->n++] = (loaded_t) {.at = *at, .value = value, .read = read};
}

// a var for what an op before node (or node) of block has, made by the op def
static lir_operand_t *new_value(values_t *v, type_t type, int block, lir_op_t *def) {
    lir_operand_t *temp = temp_var_operand_with_alloc(v->c->module, type);
    var_note_t *note = note_of(v, var_id(v, temp->value));
    note->def = def;
    note->block = block;
    return temp;
}

// the memory operand read becomes a load in front of its op
static lir_operand_t *read_split(values_t *v, read_t *read) {
    if (!read->value) {
        lir_operand_t *from = *read->operand;
        lir_op_t *load = lir_op_new(LIR_OPCODE_MOVE, NULL, NULL, NULL);
        read->value = new_value(v, ((lir_indirect_addr_t *) from->value)->type, read->block, load);
        load->first = lir_reset_operand(from, LIR_FLAG_FIRST);
        load->output = lir_reset_operand(read->value, LIR_FLAG_OUTPUT);
        load->line = OP(read->node)->line;
        load->column = OP(read->node)->column;
        linked_insert_before(read->ops, read->node, load);
        *read->operand = lir_reset_operand(read->value, read->pos);
    }
    return read->value;
}

static lir_operand_t *loads_find(values_t *v, loads_t *l, place_t *at) {
    for (int i = l->n - 1; i >= 0; --i) {
        if (same_place(&l->items[i].at, at)) {
            return l->items[i].value ? l->items[i].value : read_split(v, l->items[i].read);
        }
    }
    return NULL;
}

// a value a later op may take instead of memory of kind: a var with one value that is not pinned, or an immediate
static bool loadable(values_t *v, lir_operand_t *o, type_kind kind) {
    if (o->assert_type == LIR_OPERAND_VAR) {
        lir_var_t *var = o->value;
        return reg_cls(var->type.map_imm_kind) == reg_cls(kind) && value_id(v, var) >= 0 && !pinned(v->info, var);
    }
    if (o->assert_type == LIR_OPERAND_IMM) {
        lir_imm_t *imm = o->value;
        return is_integer(kind) ? (is_integer(imm->kind) || imm->kind == TYPE_BOOL) &&
                                          type_kind_sizeof(imm->kind) == type_kind_sizeof(kind)
                                : imm->kind == kind;
    }
    return false;
}

/**
 * What the loads l, known at the end of the block that dominates block at once, still hold where block starts: the
 * blocks of the paths from there to block, a loop back to it included, write some of them
 */
static void loads_enter(values_t *v, loads_t *l, int block, bool *seen, int *todo) {
    int dom = idom_of(v, block);
    slice_t *preds = block_of(v->c, block)->preds;
    if (l->n == 0 || (preds->count == 1 && (int) ((basic_block_t *) preds->take[0])->id == dom)) {
        return;
    }
    int n = 0;
    int visited = 0;
    seen[dom] = true;
    todo[n++] = block;
    int first = 0;
    // todo holds every block of the paths, those from first on not looked at
    for (; first < n && l->n > 0; ++first) {
        int b = todo[first];
        if (b != block || visited > 0) {
            writes_t *w = &v->writes[b];
            if (w->any || --v->budget < 0) {
                l->n = 0;
                break;
            }
            for (int i = 0; i < w->stores.count && l->n > 0; ++i) {
                loads_kill(l, (place_t *) w->stores.items + i);
            }
        }
        visited++;
        slice_t *from = block_of(v->c, b)->preds;
        for (int i = 0; i < from->count; ++i) {
            int p = (int) ((basic_block_t *) from->take[i])->id;
            if (!seen[p] && reached(v, p)) {
                seen[p] = true;
                todo[n++] = p;
            }
        }
    }
    seen[dom] = false;
    for (int i = 0; i < n; ++i) {
        seen[todo[i]] = false;
    }
}

// op moves the value of var id now
static void op_takes(values_t *v, lir_op_t *op, int id) {
    lir_operand_t *from = operand_new(LIR_OPERAND_VAR, note_of(v, id)->var);
    op->code = LIR_OPCODE_MOVE;
    op->first = lir_reset_operand(from, LIR_FLAG_FIRST);
    op->second = NULL;
    op->addend = NULL;
}

// an op as cheap as a move: its value is known, but made again
static bool made_again(lir_op_t *op) {
    return (op->code == LIR_OPCODE_MOVE && op->first->assert_type == LIR_OPERAND_IMM) ||
           (op->code == LIR_OPCODE_LEA && op->first->assert_type == LIR_OPERAND_STACK);
}

/**
 * Down the dominator tree, as LLVM's EarlyCSE: an op that computes what one before it did takes that value, a load
 * what the memory is known to hold, and a compare branch that the branches before it decide gets two constants that
 * decide it (fold_constant_branches). `v[i].x += a; v[i].y += b` finds the element once and checks i once,
 * `for i < v.len() { s += v[i] }` checks it in the condition of the loop alone.
 *
 * The bounds check of a vec element is a branch like any other, and its length and its data are loads: only a call or
 * a store that may be to the header of the vec makes the next access read them again. The store of an element is none
 * (LIR_VEC_ELEMENT).
 */
static bool reuse_values(info_t *info) {
    closure_t *c = info->c;
    values_t v = values_build(info);
    values_writes(&v);
    int nops = 0;
    for (int i = 0; i < v.nblocks; ++i) {
        nops += (int) block_of(c, i)->operations->count;
    }
    v.nbuckets = 64;
    while (v.nbuckets < nops) {
        v.nbuckets *= 2;
    }
    v.buckets = malloc(v.nbuckets * sizeof(int));
    memset(v.buckets, 0xff, v.nbuckets * sizeof(int));

    bool changed = false;
    loads_t *known = calloc(v.nblocks + 1, sizeof(loads_t)); // at the end of each block
    bool *seen = calloc(v.nblocks + 1, sizeof(bool));
    int *todo = calloc(v.nblocks + 1, sizeof(int));
    loaded_t items[LOADED_MAX];
    for (int at = 0; at < v.nrpo; ++at) {
        int b = v.rpo[at];
        basic_block_t *block = block_of(c, b);
        loads_t loads = {.n = 0, .items = items};
        if (idom_of(&v, b) >= 0) {
            loads_t *from = &known[idom_of(&v, b)];
            loads.n = from->n;
            memcpy(items, from->items, from->n * sizeof(loaded_t));
            loads_enter(&v, &loads, b, seen, todo);
        }
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            place_t p;

            // the memory an op of values reads: known, or a load of its own, which amd64 does with the op as long as
            // it is the only one
            if (op_of_values(op)) {
                lir_operand_t **reads[2] = {&op->first, &op->second};
                for (int k = 0; k < 2; ++k) {
                    if (!place_of(&v, *reads[k], &p) || !p.cls) {
                        continue;
                    }
                    lir_flag_t pos = k == 0 ? LIR_FLAG_FIRST : LIR_FLAG_SECOND;
                    lir_operand_t *value = loads_find(&v, &loads, &p);
                    if (value && value->assert_type == LIR_OPERAND_IMM) {
                        lir_op_t *move = lir_op_new(LIR_OPCODE_MOVE, value, NULL, NULL);
                        value = new_value(&v, ((lir_indirect_addr_t *) (*reads[k])->value)->type, b, move);
                        move->output = lir_reset_operand(value, LIR_FLAG_OUTPUT);
                        linked_insert_before(block->operations, LINKED_NODE(), move);
                    }
                    if (value) {
                        *reads[k] = lir_reset_operand(value, pos);
                        changed = true;
                        continue;
                    }
                    read_t *read = NEW(read_t);
                    *read = (read_t) {.ops = block->operations, .node = LINKED_NODE(), .operand = reads[k], .pos = pos,
                                      .block = b};
                    if (BUILD_ARCH != ARCH_AMD64) {
                        read_split(&v, read);
                        changed = true;
                    }
                    loads_add(&loads, &p, read->value, read);
                }
                // `op -> [b + k]` is `op -> t; MOVE t -> [b + k]`, as lower makes it, and t what [b + k] holds
                if (place_of(&v, op->output, &p) && p.cls) {
                    lir_operand_t *to = op->output;
                    lir_operand_t *temp = new_value(&v, ((lir_indirect_addr_t *) to->value)->type, b, op);
                    op->output = lir_reset_operand(temp, LIR_FLAG_OUTPUT);
                    lir_op_t *store = lir_op_move(to, temp);
                    store->line = op->line;
                    store->column = op->column;
                    linked_insert_after(block->operations, LINKED_NODE(), store);
                    changed = true;
                }
            }

            // what a call takes, read before it runs
            if (lir_op_call(op) && op->second && op->second->assert_type == LIR_OPERAND_ARGS) {
                slice_t *args = op->second->value;
                for (int k = 0; k < args->count; ++k) {
                    lir_operand_t *arg = args->take[k];
                    lir_operand_t *value = place_of(&v, arg, &p) && p.cls ? loads_find(&v, &loads, &p) : NULL;
                    if (value && value->assert_type == LIR_OPERAND_VAR) {
                        args->take[k] = lir_reset_operand(value, arg->pos);
                        changed = true;
                    }
                }
            }

            lir_var_t *out = op->output && op->output->assert_type == LIR_OPERAND_VAR ? op->output->value : NULL;
            int id = out ? value_id(&v, out) : -1;
            bool kept = out && pinned(info, out);

            if (op->code == LIR_OPCODE_MOVE && op->first && id >= 0) {
                if (op->first->assert_type == LIR_OPERAND_VAR) {
                    int src = value_id(&v, op->first->value);
                    if (src >= 0 && same_reg_class(note_of(&v, src)->var, out)) {
                        note_of(&v, id)->same = src;
                    }
                    continue;
                }
                if (place_of(&v, op->first, &p) && reg_cls(out->type.map_imm_kind) == p.cls) {
                    lir_operand_t *value = loads_find(&v, &loads, &p);
                    if (!value) {
                        if (!kept) {
                            loads_add(&loads, &p, op->output, NULL);
                        }
                        continue;
                    }
                    if (kept) {
                        continue;
                    }
                    op->first = lir_reset_operand(value, LIR_FLAG_FIRST);
                    changed = true;
                    if (value->assert_type == LIR_OPERAND_VAR) {
                        note_of(&v, id)->same = value_id(&v, value->value);
                        continue;
                    }
                    // an immediate is an expression, below
                }
            }

            expr_t e;
            if (id >= 0 && expr_of(&v, op, &e)) {
                int same = expr_find(&v, &e, b);
                if (same < 0) {
                    expr_add(&v, &e, id, b);
                } else if (same_reg_class(note_of(&v, same)->var, out)) {
                    note_of(&v, id)->same = same;
                    if (!kept && !made_again(op)) {
                        op_takes(&v, op, same);
                        changed = true;
                    }
                }
                continue;
            }

            if (lir_op_branch_cmp(op)) {
                term_t x, y;
                if (term_of(&v, op->first, &x) && term_of(&v, op->second, &y) && (x.value >= 0 || y.value >= 0)) {
                    int taken = compare_known(&v, op->code, &x, &y, b);
                    if (taken >= 0) {
                        op->code = LIR_OPCODE_BEE;
                        op->first = lir_reset_operand(bool_operand(taken), LIR_FLAG_FIRST);
                        op->second = lir_reset_operand(bool_operand(true), LIR_FLAG_SECOND);
                        changed = true;
                    }
                }
                continue;
            }

            writes_kind kind = op_writes(&v, op, &p);
            if (kind == WRITES_ANYTHING) {
                // a value kept past a call costs a callee-saved register, or a slot to read again
                loads.n = 0;
            } else if (kind == WRITES_PLACE) {
                loads_kill(&loads, &p);
                if (op->code == LIR_OPCODE_MOVE && op->first && p.cls &&
                    loadable(&v, op->first, ((lir_indirect_addr_t *) op->output->value)->type.map_imm_kind)) {
                    loads_add(&loads, &p, op->first, NULL);
                }
            }
        }
        known[b].n = loads.n;
        known[b].items = malloc(loads.n * sizeof(loaded_t) + 1);
        memcpy(known[b].items, items, loads.n * sizeof(loaded_t));
    }
    for (int i = 0; i < v.nblocks; ++i) {
        free(known[i].items);
    }
    free(known);
    free(seen);
    free(todo);
    values_free(&v);
    info->stale |= changed;
    return changed;
}

// a loop: the blocks a path from its header back to it goes through
typedef struct {
    int header;
    int before; // the block that goes to the header alone, -1 when there is none
    int nblocks;
    bool *has; // by block
    int *blocks; // in reverse postorder
    writes_t writes;
    bool *always; // by block: runs in every round of the loop that is started, NULL before loop_rounds
    vec_t reads; // place_t: what these blocks load, without an index
} loop_info_t;

static int loop_smaller(const void *a, const void *b) {
    const loop_info_t *x = a;
    const loop_info_t *y = b;
    return x->nblocks != y->nblocks ? x->nblocks - y->nblocks : x->header - y->header;
}

// the loops of the closure, those inside another before it
static vec_t loops_find(values_t *v) {
    vec_t loops = {0};
    int *todo = calloc(v->nblocks + 1, sizeof(int));
    for (int at = 0; at < v->nrpo; ++at) {
        int h = v->rpo[at];
        slice_t *preds = block_of(v->c, h)->preds;
        bool *has = NULL;
        int n = 0;
        int before = -1;
        int outside = 0;
        for (int i = 0; i < preds->count; ++i) {
            int p = (int) ((basic_block_t *) preds->take[i])->id;
            if (!reached(v, p)) {
                continue;
            }
            if (!dominates(v, h, p)) {
                before = p;
                outside++;
                continue;
            }
            if (!has) {
                has = calloc(v->nblocks + 1, sizeof(bool));
                has[h] = true;
            }
            if (!has[p]) {
                has[p] = true;
                todo[n++] = p;
            }
        }
        if (!has) {
            continue;
        }
        for (int i = 0; i < n; ++i) {
            slice_t *from = block_of(v->c, todo[i])->preds;
            for (int k = 0; k < from->count; ++k) {
                int p = (int) ((basic_block_t *) from->take[k])->id;
                if (reached(v, p) && !has[p]) {
                    has[p] = true;
                    todo[n++] = p;
                }
            }
        }
        if (outside != 1 || block_of(v->c, before)->succs->count != 1) {
            before = -1;
        }
        loop_info_t *loop = vec_add(&loops, sizeof(loop_info_t));
        *loop = (loop_info_t) {.header = h, .before = before, .has = has};
        loop->blocks = calloc(n + 2, sizeof(int));
        for (int i = at; i < v->nrpo; ++i) {
            int b = v->rpo[i];
            if (!has[b]) {
                continue;
            }
            loop->blocks[loop->nblocks++] = b;
            writes_t *w = &v->writes[b];
            loop->writes.any |= w->any;
            for (int k = 0; k < w->stores.count && !loop->writes.any; ++k) {
                *(place_t *) vec_add(&loop->writes.stores, sizeof(place_t)) = ((place_t *) w->stores.items)[k];
            }
        }
    }
    free(todo);
    if (loops.count > 1) {
        qsort(loops.items, loops.count, sizeof(loop_info_t), loop_smaller);
    }
    return loops;
}

// what runs in every round of a loop: the blocks that dominate all it is left or repeated from, which are their nearest common
// dominator and those above it
static void loop_rounds(values_t *v, loop_info_t *loop) {
    if (loop->always) {
        return;
    }
    int common = -1;
    for (int i = 0; i < loop->nblocks; ++i) {
        int b = loop->blocks[i];
        slice_t *succs = block_of(v->c, b)->succs;
        for (int k = 0; k < succs->count; ++k) {
            int s = (int) ((basic_block_t *) succs->take[k])->id;
            if (loop->has[s] && s != loop->header) {
                continue;
            }
            common = common < 0 ? b : common;
            while (!dominates(v, common, b)) {
                common = idom_of(v, common);
            }
        }
    }
    loop->always = calloc(v->nblocks + 1, sizeof(bool));
    for (int b = common; b >= 0 && loop->has[b]; b = idom_of(v, b)) {
        loop->always[b] = true;
        LINKED_FOR(block_of(v->c, b)->operations) {
            lir_op_t *op = LINKED_VALUE();
            place_t p;
            if (op->code == LIR_OPCODE_MOVE && place_of(v, op->first, &p) && p.index < 0) {
                *(place_t *) vec_add(&loop->reads, sizeof(place_t)) = p;
            }
        }
    }
}

static bool stays(values_t *v, loop_info_t *loop, lir_operand_t *o) {
    if (!o) {
        return true;
    }
    switch (o->assert_type) {
        case LIR_OPERAND_IMM:
            return true;
        case LIR_OPERAND_VAR: {
            int id = var_id(v, o->value);
            return note_of(v, id)->def && !loop->has[note_of(v, id)->block];
        }
        case LIR_OPERAND_INDIRECT_ADDR: {
            lir_indirect_addr_t *addr = o->value;
            return addr->base && stays(v, loop, addr->base) && stays(v, loop, addr->index);
        }
        case LIR_OPERAND_ARGS: {
            slice_t *args = o->value;
            for (int i = 0; i < args->count; ++i) {
                if (!stays(v, loop, args->take[i])) {
                    return false;
                }
            }
            return true;
        }
        default:
            return false;
    }
}

// the first byte of the vec header p is a field of
static int64_t header_start(place_t *p, lir_indirect_addr_t *addr) {
    return p->offset - (addr->vec_part == LIR_VEC_LENGTH ? (int64_t) offsetof(n_vec_t, length) : 0);
}

/**
 * Whether the load of p in block may run before the loop: nothing in the loop writes there, and the address is good
 * even if the loop never gets to block: it does in every round, the address is of the frame, or the field of a vec
 * header another field of which every round reads
 */
static bool loads_before(values_t *v, loop_info_t *loop, lir_operand_t *o, place_t *p, int block) {
    if (loop->writes.any) {
        return false;
    }
    for (int i = 0; i < loop->writes.stores.count; ++i) {
        if (!places_apart(p, (place_t *) loop->writes.stores.items + i)) {
            return false;
        }
    }
    loop_rounds(v, loop);
    if ((p->slot && p->index < 0) || loop->always[block]) {
        return true;
    }
    lir_indirect_addr_t *addr = o->value;
    if (!header_part(addr)) {
        return false;
    }
    int64_t start = header_start(p, addr);
    for (int i = 0; i < loop->reads.count; ++i) {
        place_t *q = (place_t *) loop->reads.items + i;
        if (q->base == p->base && q->offset >= start && q->offset < start + (int64_t) sizeof(n_vec_t)) {
            return true;
        }
    }
    return false;
}

/**
 * What a loop computes or loads the same each round goes before it, once: the length and the data of the vecs it
 * reads, `y * width` of the row. Inner loops first, what leaves one may leave the loop around it too.
 */
static bool hoist_values(info_t *info, bool *loads) {
    closure_t *c = info->c;
    values_t v = values_build(info);
    values_writes(&v);
    vec_t loops = loops_find(&v);
    bool changed = false;
    for (int l = 0; l < loops.count; ++l) {
        loop_info_t *loop = (loop_info_t *) loops.items + l;
        if (loop->before < 0) {
            continue;
        }
        basic_block_t *before = block_of(c, loop->before);
        for (int i = 0; i < loop->nblocks; ++i) {
            int b = loop->blocks[i];
            basic_block_t *block = block_of(c, b);
            linked_node *next;
            for (linked_node *node = block->operations->front; node != block->operations->rear; node = next) {
                next = node->succ;
                lir_op_t *op = OP(node);
                if (!op->output || op->output->assert_type != LIR_OPERAND_VAR) {
                    continue;
                }
                lir_var_t *out = op->output->value;
                int id = var_id(&v, out);
                if (!note_of(&v, id)->def || pinned(info, out) || !stays(&v, loop, op->first) ||
                    !stays(&v, loop, op->second) || !stays(&v, loop, op->addend)) {
                    continue;
                }
                place_t p;
                bool load = op->code == LIR_OPCODE_MOVE && place_of(&v, op->first, &p);
                if (load) {
                    if (!loads_before(&v, loop, op->first, &p, b)) {
                        continue;
                    }
                } else if (op->code == LIR_OPCODE_MOVE || op->code == LIR_OPCODE_PHI || !pure_op(info, op)) {
                    continue;
                }
                linked_remove(block->operations, node);
                linked_insert_before(before->operations, linked_last(before->operations), op);
                note_of(&v, id)->block = loop->before;
                *loads |= load;
                changed = true;
            }
        }
    }
    for (int l = 0; l < loops.count; ++l) {
        loop_info_t *loop = (loop_info_t *) loops.items + l;
        free(loop->has);
        free(loop->always);
        free(loop->blocks);
        free(loop->writes.stores.items);
        free(loop->reads.items);
    }
    free(loops.items);
    values_free(&v);
    info->stale |= changed;
    return changed;
}

/**
 * A block and the only one before it, which goes nowhere else and stands in front of it, are one block
 * (cfg_merge_blocks, which ran before the checks between them went)
 */
static bool join_blocks(info_t *info) {
    closure_t *c = info->c;
    slice_t *kept = slice_new();
    bool changed = false;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *next = block_of(c, i);
        basic_block_t *b = kept->count > 0 ? kept->take[kept->count - 1] : NULL;
        if (!b || b->succs->count != 1 || b->succs->take[0] != next || next->preds->count != 1 || next == c->entry ||
            str_equal(next->name, c->end_label) || strstr(next->name, MATCH_IDENT) ||
            OP(linked_last(b->operations))->code != LIR_OPCODE_BAL) {
            slice_push(kept, next);
            continue;
        }
        linked_remove(b->operations, linked_last(b->operations));
        LINKED_FOR(next->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op->code == LIR_OPCODE_LABEL) {
                continue;
            }
            if (op->code == LIR_OPCODE_PHI) {
                // of the one value the block before brings
                lir_var_t *v = ((slice_t *) op->first->value)->take[0];
                op->code = LIR_OPCODE_MOVE;
                op->first = lir_reset_operand(operand_new(LIR_OPERAND_VAR, v), LIR_FLAG_FIRST);
            }
            linked_push(b->operations, op);
        }
        b->succs = next->succs;
        for (int k = 0; k < next->succs->count; ++k) {
            basic_block_t *s = next->succs->take[k];
            int at = pred_index(s, next);
            if (at >= 0) {
                s->preds->take[at] = b;
            }
        }
        changed = true;
    }
    if (changed) {
        info->stale = true;
        c->blocks = kept;
        for (int i = 0; i < c->blocks->count; ++i) {
            block_of(c, i)->id = i;
        }
    } else {
        slice_free(kept);
    }
    return changed;
}

// reuse_values, and what follows from it: whether it changed anything, moved is set when it changed the blocks
static bool reuse_values_and_fold(info_t *info, bool *moved) {
    info_sync(info);
    if (!reuse_values(info)) {
        return false;
    }
    *moved |= fold_constant_branches(info);
    *moved |= join_blocks(info);
    info_sync(info);
    copy_propagate(info);
    remove_dead_ops(info, false);
    return true;
}

void ssa_opt(closure_t *c) {
    if (c->fndef->is_asm || c->fndef->is_naked) {
        return;
    }

    bool changed = fold_conversions(c);
    info_t *info = info_new(c);
    changed |= copy_propagate(info);

    changed |= propagate_imm(info);
    changed |= reduce_muls(info);
    changed |= reduce_divs(info);
    bool moved = fold_constant_branches(info);

    info_sync(info);
    changed |= fold_addresses(info);

    // the copies copy_propagate left without a reader would stand between a join's phi and its branch
    changed |= remove_dead_ops(info, false);

    changed |= reuse_values_and_fold(info, &moved);
    info_sync(info);
    bool loads = false;
    if (hoist_values(info, &loads)) {
        changed = true;
        // two loads of one place in two arms of the loop both went before it
        if (loads) {
            reuse_values_and_fold(info, &moved);
        }
    }

    // a join's value goes into the next join's phi of a chain `a && b && c`: one join a round, from the last
    bool threaded = false;
    for (int round = 0; round < 16 && has_phi_join(c); ++round) {
        info_sync(info);
        if (!thread_phi_branches(info)) {
            break;
        }
        threaded = true;
    }
    if (threaded) {
        changed = true;
        // a target reached around a join is no longer dominated by it
        ssa_domers(c);
        info_sync(info);
        copy_propagate(info);
        remove_dead_ops(info, false);
    }

    info_sync(info);
    changed |= fuse_branches(info);

    // the ifs that pick a value become the conditional selects of amd64 and arm64 (riscv64 has none), then the
    // branches a test before them decided go; the blocks these and the folds moved have other domers
    if (BUILD_ARCH == ARCH_AMD64 || BUILD_ARCH == ARCH_ARM64) {
        info_sync(info);
        moved |= select_branches(info);
    }
    info_sync(info);
    moved |= thread_known_branches(info);
    if (moved) {
        changed = true;
        ssa_domers(c);
    }

    info_sync(info);
    changed |= remove_dead_ops(info, false);
    info_free(info);
    changed |= merge_zero_stores(c);
    ref_index_t refs = {.c = c, .n = -1};
    nrvo_mark(&refs);
    call_args_by_ref(&refs);
    changed |= call_result_in_place(&refs);
    ref_index_free(&refs);
    changed |= rebase_far_zero_stores(c);

    if (!changed) {
        return;
    }
    for (int i = 0; i < c->blocks->count; ++i) {
        lir_set_quick_op(c->blocks->take[i]);
    }
    recompute_live(c);
}

/**
 * The ops lower and the peephole leave without a reader go: the lea of an address the peephole folded into the
 * loads and stores that used it, a param nothing reads
 */
void lir_dce(closure_t *c) {
    info_t *info = info_new(c);
    bool changed = remove_dead_ops(info, true);
    info_free(info);
    if (!changed) {
        return;
    }
    for (int i = 0; i < c->blocks->count; ++i) {
        lir_set_quick_op(c->blocks->take[i]);
    }
}
