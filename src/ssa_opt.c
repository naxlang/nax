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

typedef struct {
    closure_t *c;
    table_t *ndef; // var ident -> how many ops define it
    table_t *def; // var ident -> the op that defines it
    table_t *nuse; // var ident -> how many operands read it
    // var ident -> 1, a var whose storage a `LEA VAR` takes the address of (`&x` of a scalar): a store through the
    // address changes it, a call that has the address may, with no op here defining it again. Every ident of the var.
    table_t *addressed;
} info_t;

// the vars op names, into out after the ones it holds
static void op_vars_into(lir_op_t *op, slice_t *out) {
    lir_operand_vars(op->output, out);
    lir_operand_vars(op->first, out);
    lir_operand_vars(op->second, out);
    lir_operand_vars(op->addend, out);
}

static slice_t *op_vars(lir_op_t *op) {
    slice_t *out = slice_new();
    op_vars_into(op, out);
    return out;
}

static bool is_def(lir_var_t *v) {
    return (v->flag & FLAG(LIR_FLAG_DEF)) != 0;
}

static info_t *info_build(closure_t *c) {
    info_t *info = NEW(info_t);
    info->c = c;
    info->ndef = table_new();
    info->def = table_new();
    info->nuse = table_new();
    info->addressed = table_new();
    table_t *addressed_old = table_new();
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op->code == LIR_OPCODE_LEA && op->first && op->first->assert_type == LIR_OPERAND_VAR) {
                table_set(addressed_old, ((lir_var_t *) op->first->value)->old, (void *) 1);
            }
        }
    }
    slice_t *vars = slice_new();
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            vars->count = 0;
            op_vars_into(op, vars);
            for (int j = 0; j < vars->count; ++j) {
                lir_var_t *v = vars->take[j];
                if (addressed_old->count > 0 && table_exist(addressed_old, v->old)) {
                    table_set(info->addressed, v->ident, (void *) 1);
                }
                if (is_def(v)) {
                    table_incr(info->ndef, v->ident);
                    table_set(info->def, v->ident, op);
                } else {
                    table_incr(info->nuse, v->ident);
                }
            }
        }
    }
    slice_free(vars);
    table_free(addressed_old);
    return info;
}

static void info_free(info_t *info) {
    table_free(info->ndef);
    table_free(info->def);
    table_free(info->nuse);
    table_free(info->addressed);
    free(info);
}

// the var holds the value its one def gives it wherever it is read: one op defines it and its address is not taken
static bool ssa_value(info_t *info, lir_var_t *v) {
    return table_count(info->ndef, v->ident) == 1 && !table_exist(info->addressed, v->ident);
}

// a var the operand names holds the value its def gave it (ssa_value), or the operand names none
static bool operand_ssa_value(info_t *info, lir_operand_t *o) {
    return o->assert_type != LIR_OPERAND_VAR || ssa_value(info, o->value);
}

// the op that makes the var's value, NULL unless it is an ssa_value
static lir_op_t *single_def(info_t *info, char *ident) {
    if (table_count(info->ndef, ident) != 1 || table_exist(info->addressed, ident)) {
        return NULL;
    }
    return table_get(info->def, ident);
}

// k is a map_imm_kind, never TYPE_BOOL: a bool is a u8
static bool reg_kind_ok(type_kind k) {
    return is_number(k) || is_vector(k) || k == TYPE_ANYPTR;
}

// one var can stand in for the other: the same register class and width
static bool same_reg_class(lir_var_t *a, lir_var_t *b) {
    type_kind ka = a->type.map_imm_kind;
    type_kind kb = b->type.map_imm_kind;
    if (!reg_kind_ok(ka) || !reg_kind_ok(kb)) {
        return false;
    }
    if (is_vector(ka) || is_vector(kb)) {
        return ka == kb;
    }
    return type_kind_sizeof(ka) == type_kind_sizeof(kb) && type_kind_trans_alloc(ka) == type_kind_trans_alloc(kb);
}

static bool pinned(closure_t *c, lir_var_t *v) {
    return table_exist(c->stack_pins, v->old);
}

static void rename_to(lir_var_t *v, lir_var_t *to) {
    v->ident = to->ident;
    v->old = to->old;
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
    table_t *alias = table_new(); // var ident -> the var it copies
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            lir_var_t *src = copy_source(op);
            if (!src) {
                continue;
            }
            lir_var_t *dst = op->output->value;
            if (str_equal(src->ident, dst->ident) || !ssa_value(info, dst) || !ssa_value(info, src)) {
                continue;
            }
            // a var that holds the address of a pinned aggregate keeps the pin
            if (pinned(c, dst) && !pinned(c, src)) {
                continue;
            }
            if (!same_reg_class(src, dst)) {
                continue;
            }
            table_set(alias, dst->ident, src);
        }
    }
    if (alias->count == 0) {
        table_free(alias);
        return false;
    }

    bool changed = false;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            slice_t *vars = op_vars(op);
            for (int j = 0; j < vars->count; ++j) {
                lir_var_t *v = vars->take[j];
                if (is_def(v)) {
                    continue;
                }
                lir_var_t *to = table_get(alias, v->ident);
                for (int k = 0; to && k < 64; ++k) {
                    lir_var_t *next = table_get(alias, to->ident);
                    if (!next) {
                        break;
                    }
                    to = next;
                }
                if (to) {
                    rename_to(v, to);
                    changed = true;
                }
            }
            slice_free(vars);
        }
    }
    table_free(alias);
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
        lir_op_t *def = single_def(info, base->ident);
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
                         table_count(info->nuse, base->ident) == 1;
        if (!upper_add && !offset_fits(off, access_size(addr), lea)) {
            break;
        }
        // the use moves from the def's output to its base
        table_set(info->nuse, base->ident, (void *) (intptr_t) (table_count(info->nuse, base->ident) - 1));
        table_incr(info->nuse, next->ident);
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
    lir_op_t *label_op = lir_op_local_label(c->module, TEMP_LABEL);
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
        if (!str_equal(test->ident, p->ident) || table_count(info->nuse, p->ident) != 1) {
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
            lir_op_t *made = single_def(info, ((lir_var_t *) body->take[at])->ident);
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
            slice_remove(body, at);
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
    return changed;
}

/**
 * The memory a compare reads is loaded where the compare is, into vars, so the compare can be made again elsewhere
 * from them: a store after it cannot change what it saw.
 */
static void load_compared(closure_t *c, lir_op_t *def) {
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
                linked_insert_before(block->operations, node, lir_op_move(temp, o));
                *slots[k] = lir_reset_operand(temp, pos[k]);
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
        if (table_count(info->nuse, t->ident) != 1) {
            return false;
        }
        lir_op_t *def = single_def(info, t->ident);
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
        load_compared(info->c, def);
        op->code = code;
        op->first = lir_reset_operand(def->first, LIR_FLAG_FIRST);
        op->second = lir_reset_operand(def->second, LIR_FLAG_SECOND);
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
            lir_op_t *def = single_def(info, v->ident);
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
    lir_op_t *def = single_def(info, ((lir_var_t *) o->value)->ident);
    return def && def->code == LIR_OPCODE_MOVE && int_imm(def->first, value);
}

static bool int64_var(lir_operand_t *o) {
    if (!o || o->assert_type != LIR_OPERAND_VAR) {
        return false;
    }
    type_kind k = ((lir_var_t *) o->value)->type.map_imm_kind;
    return is_integer(k) && type_kind_sizeof(k) == 8;
}

/**
 * A multiply of a 64 bit integer by a power of two is a shift left, by one a move, as compilers make it: the
 * `len * @sizeof(T)` of a vec's push and the like would take a register for the constant and the multiplier's three
 * cycles in front of the store. Only 64 bit, where the shift and the multiply leave the same bits on every arch.
 */
static bool reduce_muls(info_t *info) {
    bool changed = false;
    closure_t *c = info->c;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op->code != LIR_OPCODE_MUL || !int64_var(op->output)) {
                continue;
            }
            lir_operand_t *x = NULL;
            int64_t v = 0;
            if (int64_var(op->first) && known_int(info, op->second, &v)) {
                x = op->first;
            } else if (int64_var(op->second) && known_int(info, op->first, &v)) {
                x = op->second;
            } else {
                continue;
            }
            if (v <= 0 || (v & (v - 1)) != 0) {
                continue;
            }
            int shift = __builtin_ctzll((uint64_t) v);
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
    linked_insert_before(block->operations, node, lir_op_new(code, first, second, out));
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

/**
 * A divide or a remainder of a 64 or 32 bit integer by a power of two k is shifts and masks, as compilers make it: an
 * x86 idiv takes tens of cycles. Unsigned, the quotient is a shift and the remainder the low bits. Signed, the quotient
 * rounds toward zero: x + (k - 1 when x < 0) shifted right; the remainder is x less that sum with its low bits cleared.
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
            // the masks are 32 bit immediates
            if (!div_var(op->output) || !div_var(op->first) || !known_int(info, op->second, &v) || v < 2 ||
                (v & (v - 1)) != 0) {
                continue;
            }
            type_kind k = lir_operand_type(op->output).map_imm_kind;
            int bits = type_kind_sizeof(k) * 8;
            if (v > ((int64_t) 1 << 31)) {
                continue;
            }
            int shift = __builtin_ctzll((uint64_t) v);
            lir_operand_t *x = op->first;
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
            lir_op_t *def = single_def(info, v->ident);
            if (!def || def->code != LIR_OPCODE_MOVE || def->first->assert_type != LIR_OPERAND_IMM) {
                continue;
            }
            lir_imm_t *imm = def->first->value;
            type_kind k = v->type.map_imm_kind;
            if (!is_integer(imm->kind) || !is_integer(k) || type_kind_sizeof(imm->kind) != type_kind_sizeof(k)) {
                continue;
            }
            op->second = lir_reset_operand(integer_operand(imm->int_value, k), LIR_FLAG_SECOND);
            changed = true;
        }
    }
    return changed | store_zeros(info);
}

// the var holds an address in the frame: a LEA of a stack slot, or an offset from one
static bool frame_address(info_t *info, lir_var_t *v) {
    for (int round = 0; round < 8; ++round) {
        lir_op_t *def = single_def(info, v->ident);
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
typedef struct {
    basic_block_t *block;
    linked_node *node;
} dead_op_t;

/**
 * A pure op nothing reads goes, then the ops that only it read, from a worklist. A pinned var keeps its def before
 * lower (the address of a stack aggregate went to code the compiler does not follow); after it only one made
 * straight from a stack slot does, a def nothing reads gives its address to no one
 */
static bool remove_dead_ops(closure_t *c, bool after_lower) {
    info_t *info = info_build(c);
    int nops = 0;
    for (int i = 0; i < c->blocks->count; ++i) {
        nops += ((basic_block_t *) c->blocks->take[i])->operations->count;
    }
    dead_op_t *ops = calloc(nops + 1, sizeof(dead_op_t));
    int n = 0;
    table_t *pure = table_new(); // var ident -> the dead_op_t of the pure op that alone makes it
    slice_t *work = slice_new();
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        for (linked_node *node = block->operations->front; node != block->operations->rear; node = node->succ) {
            lir_op_t *op = node->value;
            if (!op || !pure_op(info, op)) {
                continue;
            }
            lir_var_t *out = op->output->value;
            if (table_count(info->ndef, out->ident) != 1 || (pinned(c, out) && (!after_lower || reads_stack(op)))) {
                continue;
            }
            dead_op_t *d = &ops[n++];
            *d = (dead_op_t) {.block = block, .node = node};
            table_set(pure, out->ident, d);
            if (table_count(info->nuse, out->ident) == 0) {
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
        for (int j = 0; j < vars->count; ++j) {
            lir_var_t *v = vars->take[j];
            if (is_def(v)) {
                continue;
            }
            int uses = table_count(info->nuse, v->ident) - 1;
            table_set(info->nuse, v->ident, (void *) (intptr_t) uses);
            if (uses == 0 && table_exist(pure, v->ident)) {
                slice_push(work, table_get(pure, v->ident));
            }
        }
    }
    slice_free(vars);
    slice_free(work);
    table_free(pure);
    free(ops);
    info_free(info);
    return any;
}

static lir_var_t *live_var_new(lir_var_t *v) {
    lir_var_t *n = NEW(lir_var_t);
    n->ident = v->ident;
    n->old = v->old;
    n->type = v->type;
    n->flag = v->flag;
    return n;
}

static int var_index(table_t *index, slice_t *vars, lir_var_t *v) {
    intptr_t n = (intptr_t) table_get(index, v->ident);
    if (n) {
        return (int) n - 1;
    }
    slice_push(vars, v);
    table_set(index, v->ident, (void *) (intptr_t) vars->count);
    return vars->count - 1;
}

/**
 * live in and live out of every block over the vars as they are named now: live out is the live in of the
 * successors and the phi body vars they take from the block, live in is what the block reads before it writes it
 * and the live out it does not write.
 */
static void recompute_live(closure_t *c) {
    table_t *index = table_new();
    slice_t *vars = slice_new();
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            slice_t *vs = op_vars(LINKED_VALUE());
            for (int j = 0; j < vs->count; ++j) {
                var_index(index, vars, vs->take[j]);
            }
            slice_free(vs);
        }
    }
    int nblocks = c->blocks->count;
    int words = (vars->count + 63) / 64;
    if (words == 0) {
        words = 1;
    }
    uint64_t *use = calloc((size_t) nblocks * words, sizeof(uint64_t));
    uint64_t *def = calloc((size_t) nblocks * words, sizeof(uint64_t));
    uint64_t *in = calloc((size_t) nblocks * words, sizeof(uint64_t));
    uint64_t *out = calloc((size_t) nblocks * words, sizeof(uint64_t));
    uint64_t *tmp = calloc((size_t) words, sizeof(uint64_t));
#define BIT_SET(set, b, n) ((set)[(size_t) (b) * words + (n) / 64] |= (1ULL << ((n) % 64)))
#define BIT_HAS(set, b, n) (((set)[(size_t) (b) * words + (n) / 64] >> ((n) % 64)) & 1ULL)

    // block ids index c->blocks
    table_t *block_pos = table_new();
    for (int i = 0; i < nblocks; ++i) {
        basic_block_t *block = c->blocks->take[i];
        table_set(block_pos, block->name, (void *) (intptr_t) (i + 1));
    }

    for (int b = 0; b < nblocks; ++b) {
        basic_block_t *block = c->blocks->take[b];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            slice_t *vs = op_vars(op);
            // phi bodies are read on the edges, by the predecessors
            if (op->code != LIR_OPCODE_PHI) {
                for (int j = 0; j < vs->count; ++j) {
                    lir_var_t *v = vs->take[j];
                    int n = var_index(index, vars, v);
                    if (!is_def(v) && !BIT_HAS(def, b, n)) {
                        BIT_SET(use, b, n);
                    }
                }
            }
            for (int j = 0; j < vs->count; ++j) {
                lir_var_t *v = vs->take[j];
                if (is_def(v)) {
                    BIT_SET(def, b, var_index(index, vars, v));
                }
            }
            slice_free(vs);
        }
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (int b = nblocks - 1; b >= 0; --b) {
            basic_block_t *block = c->blocks->take[b];
            memset(tmp, 0, words * sizeof(uint64_t));
            for (int s = 0; s < block->succs->count; ++s) {
                basic_block_t *succ = block->succs->take[s];
                int sb = (int) (intptr_t) table_get(block_pos, succ->name) - 1;
                assert(sb >= 0);
                for (int w = 0; w < words; ++w) {
                    tmp[w] |= in[(size_t) sb * words + w];
                }
                linked_node *node = linked_first(succ->operations)->succ;
                while (node->value != NULL && OP(node)->code == LIR_OPCODE_PHI) {
                    lir_var_t *v = ssa_phi_body_of(OP(node)->first->value, succ->preds, block);
                    int n = var_index(index, vars, v);
                    tmp[n / 64] |= 1ULL << (n % 64);
                    node = node->succ;
                }
            }
            for (int w = 0; w < words; ++w) {
                size_t at = (size_t) b * words + w;
                if (out[at] != tmp[w]) {
                    out[at] = tmp[w];
                    changed = true;
                }
                uint64_t live = use[at] | (out[at] & ~def[at]);
                if (in[at] != live) {
                    in[at] = live;
                    changed = true;
                }
            }
        }
    }

    // the sets of all blocks share one copy of a var, in place of the one ssa made for each set. ssa_opt gets here once
    // a fn, and from here on the sets are only read
    lir_var_t **copies = calloc((size_t) vars->count + 1, sizeof(lir_var_t *));
    for (int n = 0; n < vars->count; ++n) {
        copies[n] = live_var_new(vars->take[n]);
    }
    for (int b = 0; b < nblocks; ++b) {
        basic_block_t *block = c->blocks->take[b];
        for (int i = 0; i < block->ssa_live_in->count; ++i) {
            free(block->ssa_live_in->take[i]);
        }
        for (int i = 0; i < block->live_out->count; ++i) {
            free(block->live_out->take[i]);
        }
        block->ssa_live_in->count = 0;
        block->live_out->count = 0;
        for (int n = 0; n < vars->count; ++n) {
            if (BIT_HAS(in, b, n)) {
                slice_push(block->ssa_live_in, copies[n]);
            }
            if (BIT_HAS(out, b, n)) {
                slice_push(block->live_out, copies[n]);
            }
        }
    }
    free(copies);
#undef BIT_SET
#undef BIT_HAS
    free(use);
    free(def);
    free(in);
    free(out);
    free(tmp);
    table_free(block_pos);
    table_free(index);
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

// how many operands name the stack slot `slot`, those in a list included
static int stack_slot_refs(lir_operand_t *o, int64_t slot) {
    if (!o) {
        return 0;
    }
    if (o->assert_type == LIR_OPERAND_STACK) {
        return ((lir_stack_t *) o->value)->slot == slot ? 1 : 0;
    }
    if (o->assert_type == LIR_OPERAND_ARGS) {
        slice_t *args = o->value;
        int n = 0;
        for (int i = 0; i < args->count; ++i) {
            n += stack_slot_refs(args->take[i], slot);
        }
        return n;
    }
    return 0;
}

static int op_stack_refs(lir_op_t *op, int64_t slot) {
    return stack_slot_refs(op->output, slot) + stack_slot_refs(op->first, slot) + stack_slot_refs(op->second, slot) +
           stack_slot_refs(op->addend, slot);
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

// whether r is made once, by `LEA STACK` of an aggregate slot nothing else names (the slot is r's alone)
static bool nrvo_candidate(closure_t *c, char *r) {
    int defs = 0;
    lir_op_t *def = NULL;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op->output && op->output->assert_type == LIR_OPERAND_VAR &&
                str_equal(((lir_var_t *) op->output->value)->ident, r)) {
                defs++;
                def = op;
            }
        }
    }
    if (defs != 1) {
        return false;
    }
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
    int refs = 0;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            refs += op_stack_refs(op, stack->slot);
        }
    }
    return refs == 1;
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
static void nrvo_mark(closure_t *c) {
    c->nrvo_ident = NULL;
    slice_t *idents = slice_new(); // in the order of their first RETURN
    table_t *counts = table_new();
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op->code != LIR_OPCODE_RETURN || !op->first || op->first->assert_type != LIR_OPERAND_VAR) {
                continue;
            }
            char *r = ((lir_var_t *) op->first->value)->ident;
            if (!table_exist(counts, r)) {
                slice_push(idents, r);
            }
            table_incr(counts, r);
        }
    }
    char *best = NULL;
    int best_count = 0;
    for (int k = 0; k < idents->count; ++k) {
        int n = table_count(counts, idents->take[k]);
        if (n >= best_count && nrvo_candidate(c, idents->take[k])) {
            best = idents->take[k];
            best_count = n;
        }
    }
    c->nrvo_ident = best;
    c->nrvo_more = NULL;
    table_free(counts);
    if (!best) {
        slice_free(idents);
        return;
    }

    // where each var is made: the block, and whether a RETURN of it follows there
    int best_block = -1;
    int *made_in = calloc(idents->count, sizeof(int));
    for (int k = 0; k < idents->count; ++k) {
        made_in[k] = -1;
    }
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (!op->output || op->output->assert_type != LIR_OPERAND_VAR) {
                continue;
            }
            char *ident = ((lir_var_t *) op->output->value)->ident;
            if (str_equal(ident, best)) {
                best_block = i;
                continue;
            }
            for (int k = 0; k < idents->count; ++k) {
                if (!str_equal(ident, idents->take[k])) {
                    continue;
                }
                // made here and returned further down the same block
                for (linked_node *n = LINKED_NODE()->succ; n != block->operations->rear; n = n->succ) {
                    lir_op_t *r = n->value;
                    if (r->code == LIR_OPCODE_RETURN && r->first && r->first->assert_type == LIR_OPERAND_VAR &&
                        str_equal(((lir_var_t *) r->first->value)->ident, ident)) {
                        made_in[k] = i;
                        break;
                    }
                }
            }
        }
    }
    if (best_block >= 0) {
        // the blocks the primary's block reaches, itself included
        bool *reach = reach_from(c, c->blocks->take[best_block]);
        reach[best_block] = true;
        for (int k = 0; k < idents->count; ++k) {
            if (made_in[k] < 0 || reach[made_in[k]] || str_equal(idents->take[k], best) ||
                !nrvo_candidate(c, idents->take[k])) {
                continue;
            }
            if (!c->nrvo_more) {
                c->nrvo_more = table_new();
            }
            table_set(c->nrvo_more, idents->take[k], idents->take[k]);
        }
        free(reach);
    }
    free(made_in);
    slice_free(idents);
}

// the vars that hold an address into what root points to, at their offset + 1: root, and each MOVE d or
// LEA [d + k] of one
static table_t *ref_derived(closure_t *c, char *root) {
    table_t *derived = table_new();
    table_set(derived, root, (void *) 1);
    bool grew;
    do {
        grew = false;
        for (int i = 0; i < c->blocks->count; ++i) {
            basic_block_t *block = c->blocks->take[i];
            LINKED_FOR(block->operations) {
                lir_op_t *op = LINKED_VALUE();
                if ((op->code != LIR_OPCODE_MOVE && op->code != LIR_OPCODE_LEA) || !op->output ||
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
                if (!from || from->assert_type != LIR_OPERAND_VAR ||
                    !table_exist(derived, ((lir_var_t *) from->value)->ident)) {
                    continue;
                }
                int64_t base = (int64_t) (intptr_t) table_get(derived, ((lir_var_t *) from->value)->ident) - 1;
                char *out = ((lir_var_t *) op->output->value)->ident;
                if (!table_exist(derived, out)) {
                    table_set(derived, out, (void *) (intptr_t) (base + k + 1));
                    grew = true;
                }
            }
        }
    } while (grew);
    return derived;
}

/**
 * A call in a loop gets the slot itself only if each round writes all of it before reading it, in the call's block,
 * and nothing else of the loop touches it: then what the callee wrote in a former round is never seen.
 */
static bool ref_rewritten(closure_t *c, basic_block_t *block, lir_op_t *call, table_t *derived, stack_agg_t *agg) {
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
            reads = agg_derived_offset(derived, args->take[1], &off);
        } else {
            lir_operand_t *ins[] = {op->first, op->second, op->addend};
            for (int k = 0; k < 3; ++k) {
                if (ins[k] && ins[k]->assert_type == LIR_OPERAND_INDIRECT_ADDR &&
                    agg_derived_offset(derived, ((lir_indirect_addr_t *) ins[k]->value)->base, &off)) {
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
            if (agg_derived_offset(derived, args->take[0], &off) && op->addend &&
                op->addend->assert_type == LIR_OPERAND_IMM) {
                from = off;
                n = ((lir_imm_t *) op->addend->value)->int_value;
            }
        } else if (op->output && op->output->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
            lir_indirect_addr_t *addr = op->output->value;
            if (!addr->index && agg_derived_offset(derived, addr->base, &off)) {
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
                if (agg_derived_offset(derived, args->take[0], &off) ||
                    agg_derived_offset(derived, args->take[1], &off)) {
                    return false;
                }
                continue;
            }
            lir_operand_t *all[] = {op->first, op->second, op->addend, op->output};
            for (int k = 0; k < 4; ++k) {
                if (all[k] && all[k]->assert_type == LIR_OPERAND_INDIRECT_ADDR &&
                    agg_derived_offset(derived, ((lir_indirect_addr_t *) all[k]->value)->base, &off)) {
                    return false;
                }
            }
        }
    }
    return true;
}

static bool ref_var(lir_operand_t *o, table_t *derived) {
    return o && o->assert_type == LIR_OPERAND_VAR && table_exist(derived, ((lir_var_t *) o->value)->ident);
}

/**
 * How `o` of `op` uses the vars of derived: *uses when it names one. False when one is used other than as the
 * address of memory, the source of another of them, an address MEMCPY takes, or `arg` itself.
 */
static bool ref_operand_ok(lir_op_t *op, lir_operand_t *o, table_t *derived, lir_operand_t *arg, bool *uses) {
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
                if (table_exist(derived, ((lir_var_t *) vars->take[i])->ident)) {
                    return false;
                }
            }
            return true;
        }
        default:
            return true;
    }
}

static bool ref_op_ok(lir_op_t *op, table_t *derived, lir_operand_t *arg, bool *uses) {
    return ref_operand_ok(op, op->first, derived, arg, uses) && ref_operand_ok(op, op->second, derived, arg, uses) &&
           ref_operand_ok(op, op->addend, derived, arg, uses) && ref_operand_ok(op, op->output, derived, arg, uses);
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
 * What call_args_by_ref asks about each arg, gathered in one pass over the closure: it does not change the ops,
 * so the answers hold for every call. Without it each arg took several passes over the whole closure.
 */
typedef struct {
    struct sc_map_sv uses; // ident -> slice of the ops that name it, each op once
    struct sc_map_sv def; // ident -> the last op that outputs it
    struct sc_map_s64 defs; // ident -> how many ops output it
    struct sc_map_64 place; // op -> block index << 32 | its place in the block
    struct sc_map_64 slot_refs; // stack slot -> how many operands name it (stack_slot_refs summed over the ops)
} ref_index_t;

static void ref_index_init(closure_t *c, ref_index_t *x) {
    sc_map_init_sv(&x->uses, 0, 0);
    sc_map_init_sv(&x->def, 0, 0);
    sc_map_init_s64(&x->defs, 0, 0);
    sc_map_init_64(&x->place, 0, 0);
    sc_map_init_64(&x->slot_refs, 0, 0);
    slice_t *idents = slice_new(); // the vars of one op
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        uint64_t at = 0;
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            sc_map_put_64(&x->place, (uint64_t) (uintptr_t) op, ((uint64_t) i << 32) | at++);
            if (op->output && op->output->assert_type == LIR_OPERAND_VAR) {
                char *out = ((lir_var_t *) op->output->value)->ident;
                sc_map_put_s64(&x->defs, out, sc_map_get_s64(&x->defs, out) + 1);
                sc_map_put_sv(&x->def, out, op);
            }
            count_stack_slots(op->output, &x->slot_refs);
            count_stack_slots(op->first, &x->slot_refs);
            count_stack_slots(op->second, &x->slot_refs);
            count_stack_slots(op->addend, &x->slot_refs);

            idents->count = 0;
            lir_operand_vars(op->first, idents);
            lir_operand_vars(op->second, idents);
            lir_operand_vars(op->addend, idents);
            lir_operand_vars(op->output, idents);
            for (int k = 0; k < idents->count; ++k) {
                char *ident = ((lir_var_t *) idents->take[k])->ident;
                slice_t *ops = sc_map_get_sv(&x->uses, ident);
                if (!sc_map_found(&x->uses)) {
                    ops = slice_new();
                    sc_map_put_sv(&x->uses, ident, ops);
                }
                if (ops->count == 0 || ops->take[ops->count - 1] != op) {
                    slice_push(ops, op);
                }
            }
        }
    }
    slice_free(idents);
}

static void ref_index_free(ref_index_t *x) {
    const char *key;
    void *ops;
    sc_map_foreach(&x->uses, key, ops) {
        slice_free(ops);
    }
    sc_map_term_sv(&x->uses);
    sc_map_term_sv(&x->def);
    sc_map_term_s64(&x->defs);
    sc_map_term_64(&x->place);
    sc_map_term_64(&x->slot_refs);
}

/**
 * An aggregate arg the callee gets by reference (larger than 16 bytes on arm64) is copied for the call, so that what
 * the callee writes stays its own. When the aggregate is a slot only one `LEA STACK -> a` names, whose address goes
 * nowhere but into memory accesses, and nothing uses it once the call is made (not in a loop, nothing after it), the
 * callee may have the slot itself: a->by_ref, read by lowering.
 */
static void call_args_by_ref(closure_t *c) {
    if (BUILD_ARCH != ARCH_ARM64) {
        return;
    }
    ref_index_t index;
    bool indexed = false;
    for (int bi = 0; bi < c->blocks->count; ++bi) {
        basic_block_t *block = c->blocks->take[bi];
        LINKED_FOR(block->operations) {
            lir_op_t *call = LINKED_VALUE();
            if (call->code != LIR_OPCODE_CALL || call->raw_call || !call->second ||
                call->second->assert_type != LIR_OPERAND_ARGS) {
                continue;
            }
            if (!indexed) {
                ref_index_init(c, &index);
                indexed = true;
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
                int64_t defs = (int64_t) sc_map_get_s64(&index.defs, var->ident);
                lir_op_t *lea = sc_map_get_sv(&index.def, var->ident);
                if (defs != 1 || lea->code != LIR_OPCODE_LEA || lea->first->assert_type != LIR_OPERAND_STACK) {
                    continue;
                }
                lir_stack_t *stack = lea->first->value;
                if (!stack->agg || (c->errable_storage && c->errable_storage->assert_type == LIR_OPERAND_STACK &&
                                    ((lir_stack_t *) c->errable_storage->value)->slot == stack->slot)) {
                    continue;
                }
                uint64_t refs = sc_map_get_64(&index.slot_refs, (uint64_t) stack->slot);
                if (refs != 1) {
                    continue;
                }

                // blocks reached from the call's block; it must not reach itself (a loop)
                bool *reach = reach_from(c, block);
                table_t *derived = ref_derived(c, var->ident);
                bool looped = reach[bi];
                bool ok = !looped || ref_rewritten(c, block, call, derived, stack->agg);
                if (looped) {
                    memset(reach, 0, (c->blocks->count + 1) * sizeof(bool)); // what follows is checked above
                }
                // only an op that names a var of derived can fail: the others are ok and use none of them
                slice_t *named = slice_new();
                struct sc_map_64 seen_ops;
                sc_map_init_64(&seen_ops, 0, 0);
                for (int e = 0; e < derived->capacity; ++e) {
                    char *ident = derived->entries[e].key;
                    if (!ident) {
                        continue;
                    }
                    slice_t *ops = sc_map_get_sv(&index.uses, ident);
                    if (!sc_map_found(&index.uses)) {
                        continue;
                    }
                    for (int k = 0; k < ops->count; ++k) {
                        sc_map_get_64(&seen_ops, (uint64_t) (uintptr_t) ops->take[k]);
                        if (!sc_map_found(&seen_ops)) {
                            sc_map_put_64(&seen_ops, (uint64_t) (uintptr_t) ops->take[k], 1);
                            slice_push(named, ops->take[k]);
                        }
                    }
                }
                sc_map_term_64(&seen_ops);
                uint64_t call_at = sc_map_get_64(&index.place, (uint64_t) (uintptr_t) call) & 0xffffffff;
                for (int k = 0; ok && k < named->count; ++k) {
                    lir_op_t *op = named->take[k];
                    bool uses = false;
                    if (!ref_op_ok(op, derived, op == call ? arg : NULL, &uses)) {
                        ok = false;
                        break;
                    }
                    if (op == call) {
                        // the arg once, nothing else of it in the call
                        int seen = 0;
                        for (int a = 0; a < args->count; ++a) {
                            bool u = false;
                            ref_operand_ok(op, args->take[a], derived, NULL, &u);
                            seen += u ? 1 : 0;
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
                    uint64_t place = sc_map_get_64(&index.place, (uint64_t) (uintptr_t) op);
                    int i = (int) (place >> 32);
                    bool after = reach[i] || (i == bi && (place & 0xffffffff) > call_at);
                    if (uses && after) {
                        ok = false;
                    }
                }
                slice_free(named);
                free(reach);
                if (ok) {
                    var->by_ref = true;
                }
            }
        }
    }
    if (indexed) {
        ref_index_free(&index);
    }
}

// how many operands of op name the var ident, those in a list or an address included
static int op_var_refs(lir_op_t *op, char *ident) {
    slice_t *vars = op_vars(op);
    int n = 0;
    for (int i = 0; i < vars->count; ++i) {
        n += str_equal(((lir_var_t *) vars->take[i])->ident, ident) ? 1 : 0;
    }
    slice_free(vars);
    return n;
}

static bool op_names_derived(lir_op_t *op, table_t *derived) {
    slice_t *vars = op_vars(op);
    bool names = false;
    for (int i = 0; i < vars->count && !names; ++i) {
        names = table_exist(derived, ((lir_var_t *) vars->take[i])->ident);
    }
    slice_free(vars);
    return names;
}

/**
 * `CALL f -> T; MEMCPY D <- T`: a result the callee writes where the caller's pointer points (result_by_ref), copied
 * at once into an aggregate slot of its type that nothing names before the copy, D its only LEA, and T read by the
 * copy alone. The callee may write D's slot itself: call->result_ref = D, read by lowering, and the copy goes. Not in
 * a loop: the callee could otherwise read, through an address D gave away on an earlier pass, what it is writing.
 */
static bool call_result_in_place(closure_t *c) {
    // .x only: in .n the collector may read D's slot while the callee runs, before the callee has written it
    if (!c->fndef->is_x) {
        return false;
    }
    bool changed = false;
    for (int bi = 0; bi < c->blocks->count; ++bi) {
        basic_block_t *block = c->blocks->take[bi];
        for (linked_node *node = block->operations->front; node != block->operations->rear; node = node->succ) {
            lir_op_t *call = node->value;
            if (call->code != LIR_OPCODE_CALL || call->raw_call || call->result_ref || !call->output ||
                call->output->assert_type != LIR_OPERAND_VAR || node->succ == block->operations->rear) {
                continue;
            }
            type_t rt = lir_operand_type(call->output);
            if (!result_by_ref(rt)) {
                continue;
            }
            linked_node *cp_node = node->succ;
            lir_op_t *cp = cp_node->value;
            // `x := f()` may name x's slot between the two: `CALL f -> T; LEA STACK -> D; MEMCPY D <- T`
            linked_node *lea_node = NULL;
            if (cp->code == LIR_OPCODE_LEA && cp->first && cp->first->assert_type == LIR_OPERAND_STACK &&
                cp_node->succ != block->operations->rear) {
                lea_node = cp_node;
                cp_node = cp_node->succ;
                cp = cp_node->value;
            }
            // a copy larger than LIR_MEMCPY_UNROLL_MAX is a loop: `MOVE IMM -> n; MEMCPY (D, T, n)`
            linked_node *count_node = NULL;
            if (cp->code == LIR_OPCODE_MOVE && cp->first && cp->first->assert_type == LIR_OPERAND_IMM &&
                cp->output && cp->output->assert_type == LIR_OPERAND_VAR && cp_node->succ != block->operations->rear) {
                count_node = cp_node;
                cp_node = cp_node->succ;
                cp = cp_node->value;
            }
            if (cp->code != LIR_OPCODE_MEMCPY || !cp->first || cp->first->assert_type != LIR_OPERAND_ARGS ||
                !cp->addend || cp->addend->assert_type != LIR_OPERAND_IMM) {
                continue;
            }
            slice_t *pair = cp->first->value;
            if (pair->count != (count_node ? 3 : 2)) {
                continue;
            }
            if (count_node) {
                lir_operand_t *n = pair->take[2];
                lir_op_t *count_op = count_node->value;
                char *count_ident = ((lir_var_t *) count_op->output->value)->ident;
                if (n->assert_type != LIR_OPERAND_VAR || !str_equal(((lir_var_t *) n->value)->ident, count_ident)) {
                    continue;
                }
                // n: the MOVE defines it, the copy reads it, nothing else names it
                int n_refs = 0;
                for (int i = 0; i < c->blocks->count; ++i) {
                    LINKED_FOR(((basic_block_t *) c->blocks->take[i])->operations) {
                        lir_op_t *op = LINKED_VALUE();
                        n_refs += op_var_refs(op, count_ident);
                    }
                }
                if (n_refs != 2) {
                    continue;
                }
            }
            lir_operand_t *dst = pair->take[0];
            lir_operand_t *src = pair->take[1];
            char *t = ((lir_var_t *) call->output->value)->ident;
            if (dst->assert_type != LIR_OPERAND_VAR || src->assert_type != LIR_OPERAND_VAR ||
                !str_equal(((lir_var_t *) src->value)->ident, t) ||
                ((lir_imm_t *) cp->addend->value)->int_value != (int64_t) rt.storage_size) {
                continue;
            }
            lir_var_t *d = dst->value;
            // a pin keeps D's slot for the whole function: the callee writing it changes nothing of that, and no
            // address of D exists before the copy (checked below)
            if (str_equal(d->ident, t)) {
                continue;
            }

            // T: the call writes it, the copy reads it, nothing else names it
            int t_refs = 0;
            lir_op_t *lea = NULL;
            int d_defs = 0;
            for (int i = 0; i < c->blocks->count; ++i) {
                LINKED_FOR(((basic_block_t *) c->blocks->take[i])->operations) {
                    lir_op_t *op = LINKED_VALUE();
                    t_refs += op_var_refs(op, t);
                    if (op->output && op->output->assert_type == LIR_OPERAND_VAR &&
                        str_equal(((lir_var_t *) op->output->value)->ident, d->ident)) {
                        d_defs++;
                        lea = op;
                    }
                }
            }
            if (t_refs != 2 || d_defs != 1 || lea->code != LIR_OPCODE_LEA || !lea->first ||
                lea->first->assert_type != LIR_OPERAND_STACK) {
                continue;
            }
            lir_stack_t *stack = lea->first->value;
            if (!stack->agg || stack->agg->type.storage_size != rt.storage_size ||
                type_hash(stack->agg->type) != type_hash(rt) ||
                (c->errable_storage && c->errable_storage->assert_type == LIR_OPERAND_STACK &&
                 ((lir_stack_t *) c->errable_storage->value)->slot == stack->slot)) {
                continue;
            }
            int slot_refs = 0;
            for (int i = 0; i < c->blocks->count; ++i) {
                LINKED_FOR(((basic_block_t *) c->blocks->take[i])->operations) {
                    lir_op_t *op = LINKED_VALUE();
                    slot_refs += op_stack_refs(op, stack->slot);
                }
            }
            if (slot_refs != 1) {
                continue;
            }
            // the LEA before the call in its block, so that lowering finds D defined, or right after it
            bool lea_before = false;
            for (linked_node *n = block->operations->front; n != node; n = n->succ) {
                lea_before |= n->value == lea;
            }
            if (lea_node ? lea_node->value != lea : !lea_before) {
                continue;
            }

            // the blocks after the call's block; it must not be one of them
            bool *reach = reach_from(c, block);
            bool ok = !reach[bi];

            // D and what points into it: named only after the copy (its LEA aside)
            table_t *derived = ref_derived(c, d->ident);
            for (int i = 0; ok && i < c->blocks->count; ++i) {
                basic_block_t *b = c->blocks->take[i];
                bool after = reach[i];
                LINKED_FOR(b->operations) {
                    lir_op_t *op = LINKED_VALUE();
                    if (i == bi && LINKED_NODE() == cp_node) {
                        after = true;
                        continue;
                    }
                    if (op == lea || after) {
                        continue;
                    }
                    if (op_names_derived(op, derived)) {
                        ok = false;
                        break;
                    }
                }
            }
            free(reach);
            if (!ok) {
                continue;
            }

            call->result_ref = lir_operand_copy(dst);
            if (lea_node) {
                // the LEA reads nothing: it may define D before the call
                linked_remove(block->operations, lea_node);
                linked_insert_before(block->operations, node, lea);
            }
            linked_remove(block->operations, cp_node);
            if (count_node) {
                linked_remove(block->operations, count_node);
            }
            changed = true;
        }
    }
    return changed;
}

#define FORWARD_MAX 32

typedef struct {
    char *base;
    int64_t offset;
    int64_t size;
    type_kind kind;
    lir_operand_t *value; // VAR or IMM
    char *slot;           // the slot the base is the LEA of, NULL for another base
    bool private;         // that slot is only ever reached through its LEA vars as the base of a scalar access
} known_t;

/**
 * The aggregate slots whose address never leaves the vars their LEA defines, each used only as the base of a scalar
 * load or store: no other pointer reaches them, so a store through another base, or a call, cannot write them, and a
 * store through them writes nothing else.
 */
typedef struct {
    table_t *slot_of; // LEA var ident -> slot key
    table_t *escaped; // slot key -> slot key
} slots_t;

static void slots_escape(slots_t *s, char *ident) {
    char *slot = table_get(s->slot_of, ident);
    if (slot) {
        table_set(s->escaped, slot, slot);
    }
}

// the aggregate a slot was made for names it: another stack operand into the same aggregate is the same slot
static char *slot_key(lir_stack_t *stack) {
    char buf[40];
    if (stack->agg) {
        snprintf(buf, sizeof(buf), "a%p", (void *) stack->agg);
    } else {
        snprintf(buf, sizeof(buf), "s%lld", (long long) stack->slot);
    }
    return strdup(buf);
}

static void slots_note(slots_t *s, lir_operand_t *o, bool address) {
    if (!o) {
        return;
    }
    switch (o->assert_type) {
        case LIR_OPERAND_VAR:
            slots_escape(s, ((lir_var_t *) o->value)->ident);
            break;
        case LIR_OPERAND_STACK: {
            char *key = slot_key(o->value);
            table_set(s->escaped, key, key);
            break;
        }
        case LIR_OPERAND_INDIRECT_ADDR: {
            lir_indirect_addr_t *addr = o->value;
            if (addr->base && addr->base->assert_type == LIR_OPERAND_VAR &&
                (address || addr->type.storage_kind != STORAGE_KIND_DIR)) {
                slots_escape(s, ((lir_var_t *) addr->base->value)->ident);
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
        case LIR_OPERAND_VARS: {
            slice_t *vars = o->value;
            for (int i = 0; i < vars->count; ++i) {
                slots_escape(s, ((lir_var_t *) vars->take[i])->ident);
            }
            break;
        }
        default:
            break;
    }
}

static slots_t slots_build(closure_t *c) {
    slots_t s = {table_new(), table_new()};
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
                    table_set(s.slot_of, ((lir_var_t *) op->output->value)->ident, slot_key(stack));
                }
            }
        }
    }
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

// known[n] is what [base + offset] holds, when there is room: the new count
static int forward_add(slots_t *s, known_t *known, int n, char *base, int64_t offset, int64_t size, type_kind kind,
                       lir_operand_t *value) {
    if (n == FORWARD_MAX) {
        return n;
    }
    char *slot = table_get(s->slot_of, base);
    known[n] = (known_t) {base, offset, size, kind, value, slot, slot && !table_exist(s->escaped, slot)};
    return n + 1;
}

// the value a later load of [base + offset] may take without reading: of the kind of the access, same width
static bool forward_ok(info_t *info, lir_operand_t *value, type_kind kind) {
    if (value->assert_type == LIR_OPERAND_VAR) {
        lir_var_t *v = value->value;
        return v->type.map_imm_kind == kind && ssa_value(info, v) && !pinned(info->c, v);
    }
    if (value->assert_type == LIR_OPERAND_IMM) {
        lir_imm_t *imm = value->value;
        return is_integer(kind) ? (is_integer(imm->kind) || imm->kind == TYPE_BOOL) &&
                                      type_kind_sizeof(imm->kind) == type_kind_sizeof(kind)
                                : imm->kind == kind;
    }
    return false;
}

// an op that reads its first and second as values and writes its output as one (or jumps): what forward_stores may
// hand a known value, or split a memory operand of into a load
static bool forward_value_op(lir_op_t *op) {
    return lir_op_ternary(op) || op->code == LIR_OPCODE_NOT || op->code == LIR_OPCODE_NEG || lir_op_scc(op) ||
           lir_op_convert(op) || lir_op_branch_cmp(op);
}

static bool forward_fresh_ok(info_t *info, table_t *fresh, lir_operand_t *value, type_kind kind) {
    if (value->assert_type == LIR_OPERAND_VAR && table_exist(fresh, ((lir_var_t *) value->value)->ident)) {
        return ((lir_var_t *) value->value)->type.map_imm_kind == kind;
    }
    return forward_ok(info, value, kind);
}

static int forward_find(known_t *known, int n, char *base, int64_t offset, int64_t size, type_kind kind) {
    for (int k = 0; k < n; ++k) {
        if (str_equal(known[k].base, base) && known[k].offset == offset && known[k].size == size &&
            known[k].kind == kind) {
            return k;
        }
    }
    return -1;
}

// [b + k] with b a var and no index, of a scalar: its base, or NULL
static char *forward_addr(lir_operand_t *o, int64_t *size) {
    if (!o || o->assert_type != LIR_OPERAND_INDIRECT_ADDR) {
        return NULL;
    }
    lir_indirect_addr_t *addr = o->value;
    *size = access_size(addr);
    if (*size <= 0 || addr->index || !addr->base || addr->base->assert_type != LIR_OPERAND_VAR) {
        return NULL;
    }
    return ((lir_var_t *) addr->base->value)->ident;
}

// a store of size bytes through [base + offset] (size < 0: any bytes of base): these bytes may be gone, and what
// another base holds unless one of the two is a slot no other pointer reaches (slots_t)
static int forward_kill(slots_t *s, known_t *known, int n, char *base, int64_t offset, int64_t size) {
    char *slot = table_get(s->slot_of, base);
    bool private = slot && !table_exist(s->escaped, slot);
    int kept = 0;
    for (int k = 0; k < n; ++k) {
        bool apart = size >= 0 && (known[k].offset + known[k].size <= offset || offset + size <= known[k].offset);
        bool same = str_equal(known[k].base, base) || (slot && known[k].slot && str_equal(known[k].slot, slot));
        if (same ? apart : (private || known[k].private)) {
            known[kept++] = known[k];
        }
    }
    return kept;
}

// a call or an op that may write any memory but the private slots
static int forward_kill_all(known_t *known, int n) {
    int kept = 0;
    for (int k = 0; k < n; ++k) {
        if (known[k].private) {
            known[kept++] = known[k];
        }
    }
    return kept;
}

/**
 * A load of [b + k] that a store or a load of the same bytes of the same base came before, with nothing between
 * that may write them (a store through another base, a call, a copy, a safepoint), takes the value:
 * `MOVE v -> [r+27]:u8; MOVE [r+27]:u8 -> w` is `MOVE v -> [r+27]:u8; MOVE v -> w`. What is known at the end of a
 * block holds at the start of a block it is the only pred of, as its values are defined where they dominate it.
 *
 * An op of values (an add, a compare, a branch on one) reads a memory operand from what is known; where nothing is,
 * the operand becomes a load of its own the next reads take, and a memory output a store of a temp, as lowering
 * would make them for arm64 and riscv64 (amd64 keeps them in the op): `if self.n == 0 {..}; self.n -= 1;
 * x = v[self.n]` reads self.n once.
 */
static bool forward_stores(info_t *info) {
    closure_t *c = info->c;
    bool changed = false;
    bool split = BUILD_ARCH != ARCH_AMD64;
    int nblocks = c->blocks->count;
    known_t *outs = calloc((size_t) nblocks * FORWARD_MAX + 1, sizeof(known_t));
    int *outn = calloc(nblocks + 1, sizeof(int));
    bool *done = calloc(nblocks + 1, sizeof(bool));
    table_t *fresh = table_new();
    slots_t slots = slots_build(c);
    known_t known[FORWARD_MAX];
    for (int i = 0; i < nblocks; ++i) {
        basic_block_t *block = c->blocks->take[i];
        int n = 0;
        if (block->preds->count == 1) {
            int p = block_index(c, block->preds->take[0]);
            if (p != i && done[p]) {
                n = outn[p];
                memcpy(known, outs + (size_t) p * FORWARD_MAX, n * sizeof(known_t));
            }
        }
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op->code == LIR_OPCODE_PHI || op->code == LIR_OPCODE_LABEL) {
                continue;
            }
            // a load
            if (op->code == LIR_OPCODE_MOVE && op->first && op->first->assert_type == LIR_OPERAND_INDIRECT_ADDR &&
                op->output && op->output->assert_type == LIR_OPERAND_VAR) {
                int64_t size;
                char *base = forward_addr(op->first, &size);
                if (!base) {
                    continue;
                }
                lir_indirect_addr_t *addr = op->first->value;
                type_kind kind = addr->type.map_imm_kind;
                lir_var_t *out = op->output->value;
                if (out->type.map_imm_kind != kind) {
                    continue;
                }
                int found = forward_find(known, n, base, addr->offset, size, kind);
                if (found >= 0 && forward_fresh_ok(info, fresh, known[found].value, kind)) {
                    op->first = lir_reset_operand(known[found].value, LIR_FLAG_FIRST);
                    changed = true;
                } else if (found < 0 && forward_fresh_ok(info, fresh, op->output, kind)) {
                    n = forward_add(&slots, known, n, base, addr->offset, size, kind, op->output);
                }
                continue;
            }

            // the memory operands an op of values reads: from what is known, or a load of their own
            if (forward_value_op(op)) {
                lir_operand_t **reads[2] = {&op->first, &op->second};
                uint8_t pos[2] = {LIR_FLAG_FIRST, LIR_FLAG_SECOND};
                for (int k = 0; k < 2; ++k) {
                    int64_t size;
                    char *base = forward_addr(*reads[k], &size);
                    if (!base) {
                        continue;
                    }
                    lir_indirect_addr_t *addr = (*reads[k])->value;
                    type_kind kind = addr->type.map_imm_kind;
                    int found = forward_find(known, n, base, addr->offset, size, kind);
                    if (found >= 0 && forward_fresh_ok(info, fresh, known[found].value, kind)) {
                        lir_operand_t *value = known[found].value;
                        if (value->assert_type == LIR_OPERAND_IMM) {
                            lir_operand_t *temp = temp_var_operand_with_alloc(c->module, addr->type);
                            table_set(fresh, ((lir_var_t *) temp->value)->ident, temp);
                            linked_insert_before(block->operations, LINKED_NODE(), lir_op_move(temp, value));
                            value = temp;
                        }
                        *reads[k] = lir_reset_operand(value, pos[k]);
                        changed = true;
                    } else if (found < 0 && split) {
                        lir_operand_t *temp = temp_var_operand_with_alloc(c->module, addr->type);
                        table_set(fresh, ((lir_var_t *) temp->value)->ident, temp);
                        linked_insert_before(block->operations, LINKED_NODE(), lir_op_move(temp, *reads[k]));
                        *reads[k] = lir_reset_operand(temp, pos[k]);
                        n = forward_add(&slots, known, n, base, addr->offset, size, kind, temp);
                        changed = true;
                    }
                }
                int64_t size;
                char *base = forward_addr(op->output, &size);
                if (base && split) {
                    // `op -> [b + k]` is `op -> t; MOVE t -> [b + k]`, and t what [b + k] holds
                    lir_indirect_addr_t *addr = op->output->value;
                    lir_operand_t *store = op->output;
                    lir_operand_t *temp = temp_var_operand_with_alloc(c->module, addr->type);
                    table_set(fresh, ((lir_var_t *) temp->value)->ident, temp);
                    op->output = lir_reset_operand(temp, LIR_FLAG_OUTPUT);
                    linked_insert_after(block->operations, LINKED_NODE(), lir_op_move(store, temp));
                    changed = true;
                    // the store that follows records it
                    continue;
                }
            }

            // the values a call reads before it runs
            if ((op->code == LIR_OPCODE_CALL || op->code == LIR_OPCODE_RT_CALL) && op->second &&
                op->second->assert_type == LIR_OPERAND_ARGS) {
                slice_t *args = op->second->value;
                for (int k = 0; k < args->count; ++k) {
                    int64_t size;
                    char *base = forward_addr(args->take[k], &size);
                    if (!base) {
                        continue;
                    }
                    lir_indirect_addr_t *addr = ((lir_operand_t *) args->take[k])->value;
                    type_kind kind = addr->type.map_imm_kind;
                    int found = forward_find(known, n, base, addr->offset, size, kind);
                    if (found >= 0 && known[found].value->assert_type == LIR_OPERAND_VAR &&
                        forward_fresh_ok(info, fresh, known[found].value, kind)) {
                        args->take[k] = lir_reset_operand(known[found].value, ((lir_operand_t *) args->take[k])->pos);
                        changed = true;
                    }
                }
            }

            // a store through [b + k]: what another base holds may be the same bytes
            if (op->output && op->output->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
                int64_t size;
                char *base = forward_addr(op->output, &size);
                if (!base || (op->code != LIR_OPCODE_MOVE && op->code != LIR_OPCODE_CLV && !forward_value_op(op))) {
                    lir_indirect_addr_t *addr = op->output->value;
                    if (addr->base && addr->base->assert_type == LIR_OPERAND_VAR && op->code != LIR_OPCODE_CALL &&
                        op->code != LIR_OPCODE_RT_CALL) {
                        n = forward_kill(&slots, known, n, ((lir_var_t *) addr->base->value)->ident, 0, -1);
                    } else {
                        n = forward_kill_all(known, n);
                    }
                    continue;
                }
                lir_indirect_addr_t *addr = op->output->value;
                n = forward_kill(&slots, known, n, base, addr->offset, size);
                type_kind kind = addr->type.map_imm_kind;
                if (op->code == LIR_OPCODE_MOVE && op->first && forward_fresh_ok(info, fresh, op->first, kind)) {
                    n = forward_add(&slots, known, n, base, addr->offset, size, kind, op->first);
                }
                continue;
            }
            // a store to a slot or a global by name
            if (op->output && (op->output->assert_type == LIR_OPERAND_STACK ||
                               op->output->assert_type == LIR_OPERAND_SYMBOL_VAR)) {
                n = forward_kill_all(known, n);
                continue;
            }
            if (op->code == LIR_OPCODE_CALL || op->code == LIR_OPCODE_RT_CALL || op->code == LIR_OPCODE_MEMCPY ||
                op->code == LIR_OPCODE_SAFEPOINT || op->code == LIR_OPCODE_RET || op->code == LIR_OPCODE_RETURN ||
                op->code == LIR_OPCODE_VSTORE) {
                // a value kept past a call costs a callee-saved register; the slot is read again instead
                n = 0;
            }
        }
        memcpy(outs + (size_t) i * FORWARD_MAX, known, n * sizeof(known_t));
        outn[i] = n;
        done[i] = true;
    }
    free(outs);
    free(outn);
    free(done);
    table_free(fresh);
    return changed;
}

// the ops the arms of a select may run before the branch would have chosen one, LLVM's
// two-entry-phi-node-folding-threshold
#define SELECT_SPECULATE 4

// the immediate a single MOVE put in v, NULL for another def
static lir_imm_t *imm_def(info_t *info, lir_var_t *v) {
    lir_op_t *def = single_def(info, v->ident);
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
    for (int i = 0; i < selects->count; ++i) {
        lir_op_t *sel = selects->take[i];
        linked_insert_before(a->operations, br_node, sel);
        table_set(info->def, ((lir_var_t *) sel->output->value)->ident, sel);
    }
    for (int i = 0; i < phis->count; ++i) {
        linked_remove(join->operations, phis->take[i]);
    }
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

static bool select_branches(closure_t *c) {
    info_t *info = info_build(c);
    bool changed = false;
    bool more = true;
    while (more) {
        more = false;
        for (int i = 0; i < c->blocks->count; ++i) {
            more |= select_branch(info, c->blocks->take[i]);
        }
        changed |= more;
    }
    info_free(info);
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
static bool thread_known_branch(info_t *info, table_t *headers, basic_block_t *e) {
    closure_t *c = info->c;
    lir_op_t *ops[2];
    if (e == c->entry || table_exist(headers, e->name) || block_body(e, ops, 2) != 2 ||
        ops[1]->code != LIR_OPCODE_BAL || strstr(e->name, MATCH_IDENT)) {
        return false;
    }
    uint64_t k;
    lir_var_t *v = eq_branch_test(ops[0], &k);
    lir_op_t *def = v && !pinned(c, v) ? single_def(info, v->ident) : NULL;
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
        if (known < 0 || target == pred || table_exist(headers, target->name)) {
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

// the blocks a back edge of a depth first walk from the entry goes to, the headers of the loops
static table_t *loop_headers(closure_t *c) {
    table_t *headers = table_new();
    table_t *seen = table_new();
    table_t *on_path = table_new();
    slice_t *path = slice_new(); // the blocks of the walk, each with the index of its next succ
    slice_t *next = slice_new();
    table_set(seen, c->entry->name, c->entry);
    table_set(on_path, c->entry->name, c->entry);
    slice_push(path, c->entry);
    slice_push(next, 0);
    while (path->count > 0) {
        basic_block_t *b = path->take[path->count - 1];
        intptr_t i = (intptr_t) next->take[next->count - 1];
        if (i == b->succs->count) {
            table_delete(on_path, b->name);
            path->count--;
            next->count--;
            continue;
        }
        next->take[next->count - 1] = (void *) (i + 1);
        basic_block_t *s = b->succs->take[i];
        if (table_exist(on_path, s->name)) {
            table_set(headers, s->name, s);
        } else if (!table_exist(seen, s->name)) {
            table_set(seen, s->name, s);
            table_set(on_path, s->name, s);
            slice_push(path, s);
            slice_push(next, 0);
        }
    }
    table_free(seen);
    table_free(on_path);
    slice_free(path);
    slice_free(next);
    return headers;
}

/**
 * Up to a fixpoint, as LLVM's JumpThreading, which keeps the loop headers out for the same reason: a branch threaded
 * into or over a header makes a loop of two entries, and with the headers out each thread takes an edge further
 * along a path without a cycle, so the rounds end
 */
static bool thread_known_branches(closure_t *c) {
    info_t *info = info_build(c);
    table_t *headers = loop_headers(c);
    bool changed = false;
    for (bool more = true; more;) {
        more = false;
        for (int i = 0; i < c->blocks->count; ++i) {
            more |= thread_known_branch(info, headers, c->blocks->take[i]);
        }
        changed |= more;
    }
    table_free(headers);
    info_free(info);
    if (changed) {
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

// the blocks a path from the entry reaches, the edge to its cut[b] left out of each block b
static table_t *reached_blocks(closure_t *c, table_t *cut) {
    table_t *reached = table_new();
    slice_t *todo = slice_new();
    table_set(reached, c->entry->name, c->entry);
    slice_push(todo, c->entry);
    while (todo->count > 0) {
        basic_block_t *b = todo->take[--todo->count];
        for (int i = 0; i < b->succs->count; ++i) {
            basic_block_t *s = b->succs->take[i];
            if (s != table_get(cut, b->name) && !table_exist(reached, s->name)) {
                table_set(reached, s->name, s);
                slice_push(todo, s);
            }
        }
    }
    slice_free(todo);
    return reached;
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
static bool fold_constant_branches(closure_t *c) {
    table_t *cut = table_new();
    bool any = false;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *b = c->blocks->take[i];
        bool taken;
        basic_block_t *gone = constant_branch_gone(b, &taken);
        if (gone) {
            table_set(cut, b->name, gone);
            any = true;
        }
    }
    table_t *reached = any ? reached_blocks(c, cut) : NULL;
    if (!reached || !table_exist(reached, c->end_label)) {
        table_free(cut);
        if (reached) {
            table_free(reached);
        }
        return false;
    }

    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *b = c->blocks->take[i];
        bool taken;
        basic_block_t *gone = table_get(cut, b->name) ? constant_branch_gone(b, &taken) : NULL;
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
    table_free(cut);

    slice_t *kept = slice_new();
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *b = c->blocks->take[i];
        if (table_exist(reached, b->name)) {
            slice_push(kept, b);
            continue;
        }
        for (int k = 0; k < b->succs->count; ++k) {
            basic_block_t *s = b->succs->take[k];
            pred_drop(s, pred_index(s, b));
        }
    }
    table_free(reached);
    c->blocks = kept;
    for (int i = 0; i < c->blocks->count; ++i) {
        ((basic_block_t *) c->blocks->take[i])->id = i;
    }
    return true;
}

// the domers of the blocks after a pass moved them, which the lower of arm64 reads
static void recompute_domers(closure_t *c) {
    for (int i = 0; i < c->blocks->count; ++i) {
        ((basic_block_t *) c->blocks->take[i])->domers->count = 0;
    }
    ssa_domers(c);
}

void ssa_opt(closure_t *c) {
    if (c->fndef->is_asm || c->fndef->is_naked) {
        return;
    }

    bool changed = fold_conversions(c);
    info_t *info = info_build(c);
    changed |= copy_propagate(info);
    info_free(info);

    info = info_build(c);
    changed |= propagate_imm(info);
    changed |= reduce_muls(info);
    changed |= reduce_divs(info);
    info_free(info);
    bool moved = fold_constant_branches(c);

    info = info_build(c);
    changed |= fold_addresses(info);
    info_free(info);

    info = info_build(c);
    bool forwarded = forward_stores(info);
    info_free(info);
    if (forwarded) {
        changed = true;
        info = info_build(c);
        copy_propagate(info);
        info_free(info);
    }

    // the copies copy_propagate left without a reader would stand between a join's phi and its branch
    changed |= remove_dead_ops(c, false);
    // a join's value goes into the next join's phi of a chain `a && b && c`: one join a round, from the last
    bool threaded = false;
    for (int round = 0; round < 16 && has_phi_join(c); ++round) {
        info = info_build(c);
        bool more = thread_phi_branches(info);
        info_free(info);
        if (!more) {
            break;
        }
        threaded = true;
    }
    if (threaded) {
        changed = true;
        // a target reached around a join is no longer dominated by it
        recompute_domers(c);
        info = info_build(c);
        copy_propagate(info);
        info_free(info);
        remove_dead_ops(c, false);
    }

    info = info_build(c);
    changed |= fuse_branches(info);
    info_free(info);

    // the ifs that pick a value become the conditional selects of amd64 and arm64 (riscv64 has none), then the
    // branches a test before them decided go; the blocks these and the folds moved have other domers
    if (BUILD_ARCH == ARCH_AMD64 || BUILD_ARCH == ARCH_ARM64) {
        moved |= select_branches(c);
    }
    moved |= thread_known_branches(c);
    if (moved) {
        changed = true;
        recompute_domers(c);
    }

    changed |= remove_dead_ops(c, false);
    changed |= merge_zero_stores(c);
    nrvo_mark(c);
    call_args_by_ref(c);
    changed |= call_result_in_place(c);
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
    if (c->fndef->is_asm || c->fndef->is_naked) {
        return;
    }
    if (!remove_dead_ops(c, true)) {
        return;
    }
    for (int i = 0; i < c->blocks->count; ++i) {
        lir_set_quick_op(c->blocks->take[i]);
    }
}
