#include <math.h>
#include "ssa_opt.h"

#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "src/build/config.h"
#include "src/lir.h"
#include "src/register/register.h"
#include "src/agg_opt.h"
#include "src/ssa.h"
#include "utils/linked.h"
#include "utils/slice.h"
#include "utils/table.h"

#define DCE_ROUNDS 8

typedef struct {
    closure_t *c;
    table_t *ndef; // var ident -> how many ops define it
    table_t *def; // var ident -> the op that defines it
    table_t *nuse; // var ident -> how many operands read it
} info_t;

static int count_of(table_t *t, char *key) {
    return (int) (intptr_t) table_get(t, key);
}

static void count_incr(table_t *t, char *key) {
    table_set(t, key, (void *) (intptr_t) (count_of(t, key) + 1));
}

// every var an operand names, the base and index of a memory operand and the vars of a list included
static void var_slots(lir_operand_t *o, slice_t *out) {
    if (!o) {
        return;
    }
    switch (o->assert_type) {
        case LIR_OPERAND_VAR:
            slice_push(out, o->value);
            return;
        case LIR_OPERAND_INDIRECT_ADDR: {
            lir_indirect_addr_t *addr = o->value;
            if (addr->base && addr->base->assert_type == LIR_OPERAND_VAR) {
                slice_push(out, addr->base->value);
            }
            if (addr->index && addr->index->assert_type == LIR_OPERAND_VAR) {
                slice_push(out, addr->index->value);
            }
            return;
        }
        case LIR_OPERAND_ARGS: {
            slice_t *args = o->value;
            for (int i = 0; i < args->count; ++i) {
                var_slots(args->take[i], out);
            }
            return;
        }
        case LIR_OPERAND_PHI_BODY:
        case LIR_OPERAND_VARS:
        case LIR_OPERAND_PARAMS: {
            slice_t *vars = o->value;
            for (int i = 0; i < vars->count; ++i) {
                slice_push(out, vars->take[i]);
            }
            return;
        }
        default:
            return;
    }
}

static slice_t *op_vars(lir_op_t *op) {
    slice_t *out = slice_new();
    var_slots(op->output, out);
    var_slots(op->first, out);
    var_slots(op->second, out);
    var_slots(op->addend, out);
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
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            slice_t *vars = op_vars(op);
            for (int j = 0; j < vars->count; ++j) {
                lir_var_t *v = vars->take[j];
                if (is_def(v)) {
                    count_incr(info->ndef, v->ident);
                    table_set(info->def, v->ident, op);
                } else {
                    count_incr(info->nuse, v->ident);
                }
            }
            slice_free(vars);
        }
    }
    return info;
}

static void info_free(info_t *info) {
    table_free(info->ndef);
    table_free(info->def);
    table_free(info->nuse);
    free(info);
}

// the op that makes the var, NULL unless exactly one op does
static lir_op_t *single_def(info_t *info, char *ident) {
    if (count_of(info->ndef, ident) != 1) {
        return NULL;
    }
    return table_get(info->def, ident);
}

static bool reg_kind_ok(type_kind k) {
    return is_number(k) || is_vector(k) || k == TYPE_ANYPTR || k == TYPE_BOOL;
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
            if (str_equal(src->ident, dst->ident) || count_of(info->ndef, dst->ident) != 1 ||
                count_of(info->ndef, src->ident) != 1) {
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
    if (!(is_number(k) || k == TYPE_ANYPTR || k == TYPE_BOOL)) {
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
        if (count_of(info->ndef, next->ident) != 1) {
            break;
        }
        if (k > INT32_MAX || k < INT32_MIN) {
            break;
        }
        int64_t off = addr->offset + k;
        // arm64: an access reaches an offset below 16M with one add of its upper bits (src/native/arm64.c), so the
        // sole use of a def that needs two instructions itself (an offset or immediate beyond 4095) folds it in
        bool far = BUILD_ARCH == ARCH_ARM64 && !lea && (k > 4095 || k < -4095) && off >= 0 && off < (1 << 24) &&
                   count_of(info->nuse, base->ident) == 1;
        if (!far && !offset_fits(off, access_size(addr), lea)) {
            break;
        }
        // the use moves from the def's output to its base
        table_set(info->nuse, base->ident, (void *) (intptr_t) (count_of(info->nuse, base->ident) - 1));
        count_incr(info->nuse, next->ident);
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

/**
 * `t = a < b; BEE false, t -> L` jumps when a >= b. A compare of registers and immediates is computed again at the
 * branch, ssa vars hold the same value there. A compare that reads memory is left where it is, a store between could
 * change what it reads. Float compares are left too: not (a < b) is not a >= b with a NaN.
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
        if (count_of(info->nuse, t->ident) != 1) {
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
        if (!code || !reg_or_imm(def->first) || !reg_or_imm(def->second)) {
            return false;
        }
        if (def->first->assert_type == LIR_OPERAND_IMM && def->second->assert_type == LIR_OPERAND_IMM) {
            return false;
        }
        if (is_float(lir_operand_type(def->first).map_imm_kind) ||
            is_float(lir_operand_type(def->second).map_imm_kind)) {
            return false;
        }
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
        if (block->last_op && fuse_branch(info, OP(block->last_op))) {
            changed = true;
        }
        // a block can end in two branches, the conditional one is not last
        linked_node *last = block->last_op;
        if (last && last->prev && last->prev->value && fuse_branch(info, OP(last->prev))) {
            changed = true;
        }
    }
    return changed;
}

static uint64_t mask_of(int64_t size) {
    return size >= 8 ? UINT64_MAX : ((1ULL << (size * 8)) - 1);
}

static uint64_t sign_extend(uint64_t v, int64_t size) {
    if (size >= 8) {
        return v;
    }
    uint64_t sign = 1ULL << (size * 8 - 1);
    v &= mask_of(size);
    return (v ^ sign) - sign;
}

/**
 * TRUNC, UEXT and SEXT of an integer immediate are the moves of the immediate they make, so `none = 4294967295 as
 * u32` is a constant and not a conversion in the loop that tests it.
 */
static bool fold_conversions(closure_t *c) {
    bool changed = false;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op->code != LIR_OPCODE_TRUNC && op->code != LIR_OPCODE_UEXT && op->code != LIR_OPCODE_SEXT &&
                op->code != LIR_OPCODE_FTRUNC && op->code != LIR_OPCODE_FEXT) {
                continue;
            }
            if (!op->first || op->first->assert_type != LIR_OPERAND_IMM || !op->output ||
                op->output->assert_type != LIR_OPERAND_VAR) {
                continue;
            }
            lir_imm_t *imm = op->first->value;
            type_kind to = ((lir_var_t *) op->output->value)->type.map_imm_kind;
            // `0.0 as f32`: the f32 immediate, as an f32 literal is one
            if (op->code == LIR_OPCODE_FTRUNC || op->code == LIR_OPCODE_FEXT) {
                bool from64 = imm->kind == TYPE_FLOAT64 || imm->kind == TYPE_FLOAT;
                if (op->code == LIR_OPCODE_FTRUNC && from64 && to == TYPE_FLOAT32) {
                    op->first = lir_reset_operand(float32_operand((float) imm->f64_value), LIR_FLAG_FIRST);
                } else if (op->code == LIR_OPCODE_FEXT && imm->kind == TYPE_FLOAT32 &&
                           (to == TYPE_FLOAT64 || to == TYPE_FLOAT)) {
                    lir_operand_t *f = float_operand((double) imm->f32_value);
                    ((lir_imm_t *) f->value)->kind = to;
                    op->first = lir_reset_operand(f, LIR_FLAG_FIRST);
                } else {
                    continue;
                }
                op->code = LIR_OPCODE_MOVE;
                changed = true;
                continue;
            }
            if (!is_integer(imm->kind) || !is_integer(to)) {
                continue;
            }
            int64_t from_size = type_kind_sizeof(imm->kind);
            int64_t to_size = type_kind_sizeof(to);
            uint64_t v = imm->uint_value;
            if (op->code == LIR_OPCODE_SEXT) {
                v = sign_extend(v, from_size);
            } else if (op->code == LIR_OPCODE_UEXT) {
                v &= mask_of(from_size);
            }
            v &= mask_of(to_size);
            if (is_signed(to)) {
                v = sign_extend(v, to_size);
            }
            op->code = LIR_OPCODE_MOVE;
            op->first = lir_reset_operand(integer_operand((int64_t) v, to), LIR_FLAG_FIRST);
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

/**
 * A var made by moving an integer immediate is the immediate where an op takes one for its second operand: a
 * compare, a compare branch, an add or a sub. Lower loads one that does not fit the instruction again, next to it.
 */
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
            } else if (is_integer(k) || k == TYPE_BOOL) {
                zero = k == TYPE_BOOL ? bool_operand(false) : integer_operand(0, k);
            } else {
                continue;
            }
            op->first = lir_reset_operand(zero, LIR_FLAG_FIRST);
            changed = true;
        }
    }
    return changed;
}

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
            break;
        default:
            return false;
    }
    if (op->code == LIR_OPCODE_MOVE) {
        return true;
    }
    // a memory operand is a load
    lir_operand_t *ins[] = {op->first, op->second, op->addend};
    for (int i = 0; i < 3; ++i) {
        lir_operand_t *o = ins[i];
        if (o && op->code != LIR_OPCODE_LEA &&
            (o->assert_type == LIR_OPERAND_INDIRECT_ADDR || o->assert_type == LIR_OPERAND_SYMBOL_VAR ||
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

/**
 * A pure op nothing reads goes. A pinned var keeps its def before lower (the address of a stack aggregate went to
 * code the compiler does not follow); after it only one made straight from a stack slot does, a def nothing reads
 * gives its address to no one
 */
static bool remove_dead_ops(closure_t *c, bool after_lower) {
    bool any = false;
    for (int round = 0; round < DCE_ROUNDS; ++round) {
        info_t *info = info_build(c);
        bool changed = false;
        for (int i = 0; i < c->blocks->count; ++i) {
            basic_block_t *block = c->blocks->take[i];
            linked_node *node = block->operations->front;
            while (node != block->operations->rear) {
                linked_node *next = node->succ;
                lir_op_t *op = node->value;
                if (op && pure_op(info, op)) {
                    lir_var_t *out = op->output->value;
                    if (count_of(info->nuse, out->ident) == 0 && count_of(info->ndef, out->ident) == 1 &&
                        !(pinned(c, out) && (!after_lower || reads_stack(op)))) {
                        linked_remove(block->operations, node);
                        changed = true;
                    }
                }
                node = next;
            }
        }
        info_free(info);
        if (!changed) {
            break;
        }
        any = true;
    }
    return any;
}

typedef struct {
    uint64_t *bits;
} bitset_t;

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

    for (int b = 0; b < nblocks; ++b) {
        basic_block_t *block = c->blocks->take[b];
        slice_t *live_in = slice_new();
        slice_t *live_out = slice_new();
        for (int n = 0; n < vars->count; ++n) {
            if (BIT_HAS(in, b, n)) {
                slice_push(live_in, live_var_new(vars->take[n]));
            }
            if (BIT_HAS(out, b, n)) {
                slice_push(live_out, live_var_new(vars->take[n]));
            }
        }
        block->ssa_live_in = live_in;
        block->live_out = live_out;
    }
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

static bool ssa_opt_enabled() {
    static int enabled = -1;
    if (enabled < 0) {
        char *env = getenv("NAX_SSA_OPT");
        enabled = !(env && strcmp(env, "0") == 0);
    }
    return enabled;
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

// [base + offset] of n bytes (no index) a store writes, else NULL
static lir_indirect_addr_t *store_addr(lir_op_t *op, int64_t *n) {
    if ((op->code != LIR_OPCODE_MOVE && op->code != LIR_OPCODE_CLV) || !op->output ||
        op->output->assert_type != LIR_OPERAND_INDIRECT_ADDR) {
        return NULL;
    }
    if (op->code == LIR_OPCODE_MOVE && (!op->first || op->first->assert_type == LIR_OPERAND_INDIRECT_ADDR ||
                                        op->first->assert_type == LIR_OPERAND_STACK)) {
        return NULL;
    }
    lir_indirect_addr_t *addr = op->output->value;
    if (addr->index || !addr->base || addr->base->assert_type != LIR_OPERAND_VAR) {
        return NULL;
    }
    *n = access_size(addr);
    return *n > 0 ? addr : NULL;
}

// an op between two stores that the first can be dropped across: it reads no memory, calls nothing, is no safepoint
// (the collector reads the frame), and is no branch
static bool store_transparent(info_t *info, lir_op_t *op) {
    int64_t n = 0;
    if (store_addr(op, &n)) {
        return true;
    }
    return pure_op(info, op) && op->code != LIR_OPCODE_PHI &&
           !(op->code == LIR_OPCODE_MOVE && op->first && op->first->assert_type == LIR_OPERAND_INDIRECT_ADDR);
}

/**
 * A store that a later one to the same bytes of the same base overwrites, with nothing in between that may read them,
 * goes: `CLV [r+0]:u64; MOVE id -> [r+0]:u64` (the default of a field the literal then sets) is the second alone.
 */
static bool remove_dead_stores(info_t *info) {
    bool changed = false;
    closure_t *c = info->c;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        linked_node *node = block->operations->front;
        while (node != block->operations->rear) {
            linked_node *next = node->succ;
            int64_t n = 0;
            lir_indirect_addr_t *addr = node->value ? store_addr(node->value, &n) : NULL;
            if (addr) {
                char *base = ((lir_var_t *) addr->base->value)->ident;
                for (linked_node *later = node->succ; later != block->operations->rear && later->value;
                     later = later->succ) {
                    int64_t m = 0;
                    lir_indirect_addr_t *b = store_addr(later->value, &m);
                    if (b && str_equal(((lir_var_t *) b->base->value)->ident, base) && b->offset <= addr->offset &&
                        b->offset + m >= addr->offset + n) {
                        linked_remove(block->operations, node);
                        changed = true;
                        break;
                    }
                    if (!store_transparent(info, later->value)) {
                        break;
                    }
                }
            }
            node = next;
        }
    }
    return changed;
}

#define ZERO_RUN_SPAN 512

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
                type_kind kind = width_of[k] == 8 ? TYPE_UINT64 : width_of[k] == 4 ? TYPE_UINT32
                                                              : width_of[k] == 2 ? TYPE_UINT16 : TYPE_UINT8;
                na->type = type_kind_new(kind);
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

/**
 * The var every RETURN returns, when one `LEA STACK -> r` of a slot nothing else names makes it: lowering may make r
 * the caller's return buffer instead of the slot (c->nrvo_ident), as the buffer is a slot of the caller's own that
 * nothing here can reach otherwise. Only a mark: the LIR does not change.
 */
static void nrvo_mark(closure_t *c) {
    c->nrvo_ident = NULL;
    char *ident = NULL;
    lir_op_t *lea = NULL;
    int defs = 0;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op->code == LIR_OPCODE_RETURN && op->first) {
                if (op->first->assert_type != LIR_OPERAND_VAR) {
                    return;
                }
                char *r = ((lir_var_t *) op->first->value)->ident;
                if (ident && !str_equal(ident, r)) {
                    return;
                }
                ident = r;
            }
        }
    }
    if (!ident) {
        return;
    }
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op->output && op->output->assert_type == LIR_OPERAND_VAR &&
                str_equal(((lir_var_t *) op->output->value)->ident, ident)) {
                defs++;
                lea = op;
            }
        }
    }
    if (defs != 1 || lea->code != LIR_OPCODE_LEA || lea->first->assert_type != LIR_OPERAND_STACK) {
        return;
    }
    lir_stack_t *stack = lea->first->value;
    if (!stack->agg || (c->errable_storage && c->errable_storage->assert_type == LIR_OPERAND_STACK &&
                        ((lir_stack_t *) c->errable_storage->value)->slot == stack->slot)) {
        return;
    }
    int refs = 0;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            refs += stack_slot_refs(op->output, stack->slot) + stack_slot_refs(op->first, stack->slot) +
                    stack_slot_refs(op->second, stack->slot) + stack_slot_refs(op->addend, stack->slot);
        }
    }
    if (refs != 1) {
        return;
    }
    c->nrvo_ident = ident;
}

// the vars that hold an address into what root points to: root, and each MOVE d or LEA [d + k] of one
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

static bool ref_offset(lir_operand_t *o, table_t *derived, int64_t *offset) {
    if (!o || o->assert_type != LIR_OPERAND_VAR || !table_exist(derived, ((lir_var_t *) o->value)->ident)) {
        return false;
    }
    *offset = (int64_t) (intptr_t) table_get(derived, ((lir_var_t *) o->value)->ident) - 1;
    return true;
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
            reads = ref_offset(args->take[1], derived, &off);
        } else {
            lir_operand_t *ins[] = {op->first, op->second, op->addend};
            for (int k = 0; k < 3; ++k) {
                if (ins[k] && ins[k]->assert_type == LIR_OPERAND_INDIRECT_ADDR &&
                    ref_offset(((lir_indirect_addr_t *) ins[k]->value)->base, derived, &off)) {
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
            if (ref_offset(args->take[0], derived, &off) && op->addend && op->addend->assert_type == LIR_OPERAND_IMM) {
                from = off;
                n = ((lir_imm_t *) op->addend->value)->int_value;
            }
        } else if (op->output && op->output->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
            lir_indirect_addr_t *addr = op->output->value;
            if (!addr->index && ref_offset(addr->base, derived, &off)) {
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
                if (ref_offset(args->take[0], derived, &off) || ref_offset(args->take[1], derived, &off)) {
                    return false;
                }
                continue;
            }
            lir_operand_t *all[] = {op->first, op->second, op->addend, op->output};
            for (int k = 0; k < 4; ++k) {
                if (all[k] && all[k]->assert_type == LIR_OPERAND_INDIRECT_ADDR &&
                    ref_offset(((lir_indirect_addr_t *) all[k]->value)->base, derived, &off)) {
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
        case LIR_OPERAND_VARS: {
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
                lir_op_t *lea = NULL;
                int defs = 0;
                for (int i = 0; i < c->blocks->count; ++i) {
                    LINKED_FOR(((basic_block_t *) c->blocks->take[i])->operations) {
                        lir_op_t *op = LINKED_VALUE();
                        if (op->output && op->output->assert_type == LIR_OPERAND_VAR &&
                            str_equal(((lir_var_t *) op->output->value)->ident, var->ident)) {
                            defs++;
                            lea = op;
                        }
                    }
                }
                if (defs != 1 || lea->code != LIR_OPCODE_LEA || lea->first->assert_type != LIR_OPERAND_STACK) {
                    continue;
                }
                lir_stack_t *stack = lea->first->value;
                if (!stack->agg || (c->errable_storage && c->errable_storage->assert_type == LIR_OPERAND_STACK &&
                                    ((lir_stack_t *) c->errable_storage->value)->slot == stack->slot)) {
                    continue;
                }
                int refs = 0;
                for (int i = 0; i < c->blocks->count; ++i) {
                    LINKED_FOR(((basic_block_t *) c->blocks->take[i])->operations) {
                        lir_op_t *op = LINKED_VALUE();
                        refs += stack_slot_refs(op->output, stack->slot) + stack_slot_refs(op->first, stack->slot) +
                                stack_slot_refs(op->second, stack->slot) + stack_slot_refs(op->addend, stack->slot);
                    }
                }
                if (refs != 1) {
                    continue;
                }

                // blocks reached from the call's block; it must not reach itself (a loop)
                bool *reach = calloc(c->blocks->count + 1, sizeof(bool));
                slice_t *work = slice_new();
                for (int i = 0; i < block->succs->count; ++i) {
                    slice_push(work, block->succs->take[i]);
                }
                while (work->count > 0) {
                    basic_block_t *b = work->take[--work->count];
                    int idx = -1;
                    for (int i = 0; i < c->blocks->count; ++i) {
                        if (c->blocks->take[i] == b) {
                            idx = i;
                            break;
                        }
                    }
                    if (idx < 0 || reach[idx]) {
                        continue;
                    }
                    reach[idx] = true;
                    for (int i = 0; i < b->succs->count; ++i) {
                        slice_push(work, b->succs->take[i]);
                    }
                }
                table_t *derived = ref_derived(c, var->ident);
                bool looped = reach[bi];
                bool ok = !looped || ref_rewritten(c, block, call, derived, stack->agg);
                if (looped) {
                    memset(reach, 0, (c->blocks->count + 1) * sizeof(bool)); // what follows is checked above
                }
                for (int i = 0; ok && i < c->blocks->count; ++i) {
                    basic_block_t *b = c->blocks->take[i];
                    bool after = reach[i];
                    LINKED_FOR(b->operations) {
                        lir_op_t *op = LINKED_VALUE();
                        bool uses = false;
                        if (!ref_op_ok(op, derived, op == call ? arg : NULL, &uses)) {
                            ok = false;
                            break;
                        }
                        if (op == call) {
                            // the arg once, nothing else of it in the call
                            int seen = 0;
                            for (int k = 0; k < args->count; ++k) {
                                bool u = false;
                                ref_operand_ok(op, args->take[k], derived, NULL, &u);
                                seen += u ? 1 : 0;
                            }
                            bool other = false;
                            ref_operand_ok(op, op->first, derived, NULL, &other);
                            ref_operand_ok(op, op->output, derived, NULL, &other);
                            if (seen != 1 || other) {
                                ok = false;
                                break;
                            }
                            if (i == bi) {
                                after = true;
                            }
                            continue;
                        }
                        if (uses && after) {
                            ok = false;
                            break;
                        }
                    }
                }
                free(reach);
                if (ok) {
                    var->by_ref = true;
                }
            }
        }
    }
}

#define FORWARD_MAX 32

typedef struct {
    char *base;
    int64_t offset;
    int64_t size;
    type_kind kind;
    lir_operand_t *value; // VAR or IMM
} known_t;

// the value a later load of [base + offset] may take without reading: of the kind of the access, same width
static bool forward_ok(info_t *info, lir_operand_t *value, type_kind kind) {
    if (value->assert_type == LIR_OPERAND_VAR) {
        lir_var_t *v = value->value;
        return v->type.map_imm_kind == kind && count_of(info->ndef, v->ident) == 1 && !pinned(info->c, v);
    }
    if (value->assert_type == LIR_OPERAND_IMM) {
        lir_imm_t *imm = value->value;
        return (is_integer(kind) || kind == TYPE_BOOL) ? (is_integer(imm->kind) || imm->kind == TYPE_BOOL) &&
                                                             type_kind_sizeof(imm->kind) == type_kind_sizeof(kind)
                                                       : imm->kind == kind;
    }
    return false;
}

/**
 * Within a block, a load of [b + k] that a store or a load of the same bytes of the same base came before, with
 * nothing between that may write them (a store through another base, a call, a copy, a safepoint), takes the value:
 * `MOVE v -> [r+27]:u8; MOVE [r+27]:u8 -> w` is `MOVE v -> [r+27]:u8; MOVE v -> w`.
 */
static bool forward_stores(info_t *info) {
    closure_t *c = info->c;
    bool changed = false;
    known_t known[FORWARD_MAX];
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        int n = 0;
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op->code == LIR_OPCODE_PHI || op->code == LIR_OPCODE_LABEL) {
                continue;
            }
            // a load
            if (op->code == LIR_OPCODE_MOVE && op->first && op->first->assert_type == LIR_OPERAND_INDIRECT_ADDR &&
                op->output && op->output->assert_type == LIR_OPERAND_VAR) {
                lir_indirect_addr_t *addr = op->first->value;
                int64_t size = access_size(addr);
                if (size <= 0 || addr->index || !addr->base || addr->base->assert_type != LIR_OPERAND_VAR) {
                    continue;
                }
                char *base = ((lir_var_t *) addr->base->value)->ident;
                type_kind kind = addr->type.map_imm_kind;
                lir_var_t *out = op->output->value;
                if (out->type.map_imm_kind != kind) {
                    continue;
                }
                int found = -1;
                for (int k = 0; k < n; ++k) {
                    if (str_equal(known[k].base, base) && known[k].offset == addr->offset && known[k].size == size &&
                        known[k].kind == kind) {
                        found = k;
                        break;
                    }
                }
                if (found >= 0 && forward_ok(info, known[found].value, kind)) {
                    op->first = lir_reset_operand(known[found].value, LIR_FLAG_FIRST);
                    changed = true;
                } else if (found < 0 && n < FORWARD_MAX && forward_ok(info, op->output, kind)) {
                    known[n++] = (known_t) {base, addr->offset, size, kind, op->output};
                }
                continue;
            }
            // a store through [b + k]: what another base holds may be the same bytes
            if (op->output && op->output->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
                lir_indirect_addr_t *addr = op->output->value;
                int64_t size = access_size(addr);
                if (size <= 0 || addr->index || !addr->base || addr->base->assert_type != LIR_OPERAND_VAR ||
                    (op->code != LIR_OPCODE_MOVE && op->code != LIR_OPCODE_CLV)) {
                    n = 0;
                    continue;
                }
                char *base = ((lir_var_t *) addr->base->value)->ident;
                int kept = 0;
                for (int k = 0; k < n; ++k) {
                    bool apart = known[k].offset + known[k].size <= addr->offset ||
                                 addr->offset + size <= known[k].offset;
                    if (str_equal(known[k].base, base) && apart) {
                        known[kept++] = known[k];
                    }
                }
                n = kept;
                type_kind kind = addr->type.map_imm_kind;
                if (op->code == LIR_OPCODE_MOVE && op->first && forward_ok(info, op->first, kind) && n < FORWARD_MAX) {
                    known[n++] = (known_t) {base, addr->offset, size, kind, op->first};
                }
                continue;
            }
            if (op->code == LIR_OPCODE_CALL || op->code == LIR_OPCODE_RT_CALL || op->code == LIR_OPCODE_MEMCPY ||
                op->code == LIR_OPCODE_RAW_ASM || op->code == LIR_OPCODE_PUSH || op->code == LIR_OPCODE_POP ||
                op->code == LIR_OPCODE_SAFEPOINT || op->code == LIR_OPCODE_RET || op->code == LIR_OPCODE_RETURN) {
                n = 0;
            }
        }
    }
    return changed;
}

void ssa_opt(closure_t *c) {
    if (!ssa_opt_enabled()) {
        return;
    }
    if (c->fndef && (c->fndef->is_asm || c->fndef->is_naked)) {
        return;
    }
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            if (OP(node)->code == LIR_OPCODE_RAW_ASM) {
                return;
            }
        }
    }

    bool changed = fold_conversions(c);
    info_t *info = info_build(c);
    changed |= copy_propagate(info);
    info_free(info);

    info = info_build(c);
    changed |= propagate_imm(info);
    info_free(info);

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

    info = info_build(c);
    changed |= fuse_branches(info);
    info_free(info);

    changed |= remove_dead_ops(c, false);
    info = info_build(c);
    changed |= remove_dead_stores(info);
    info_free(info);
    changed |= merge_zero_stores(c);
    nrvo_mark(c);
    call_args_by_ref(c);

    if (!changed) {
        return;
    }
    for (int i = 0; i < c->blocks->count; ++i) {
        lir_set_quick_op(c->blocks->take[i]);
    }
    recompute_live(c);
}

/**
 * A block that is only `LABEL L; BAL M` (an edge split for the phi moves that got none) is jumped over: a branch to
 * L goes to M. The block stays, nothing falls into it unless something did before.
 */
void jump_thread(closure_t *c) {
    if (!ssa_opt_enabled()) {
        return;
    }
    if (c->fndef && (c->fndef->is_asm || c->fndef->is_naked)) {
        return;
    }
    table_t *to = table_new(); // label ident -> the label its block jumps to
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        linked_node *first = linked_first(block->operations);
        if (!first || !first->value || OP(first)->code != LIR_OPCODE_LABEL) {
            continue;
        }
        linked_node *next = first->succ;
        if (!next || !next->value || OP(next)->code != LIR_OPCODE_BAL || next->succ != block->operations->rear) {
            continue;
        }
        lir_operand_t *label = OP(first)->output;
        lir_operand_t *target = OP(next)->output;
        if (!label || label->assert_type != LIR_OPERAND_SYMBOL_LABEL || !target ||
            target->assert_type != LIR_OPERAND_SYMBOL_LABEL) {
            continue;
        }
        lir_symbol_label_t *l = label->value;
        lir_symbol_label_t *t = target->value;
        if (!l->is_local || !t->is_local || str_equal(l->ident, t->ident)) {
            continue;
        }
        table_set(to, l->ident, t->ident);
    }
    if (to->count == 0) {
        table_free(to);
        return;
    }
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (!(op->code == LIR_OPCODE_BAL || lir_op_branch_cmp(op)) || !op->output ||
                op->output->assert_type != LIR_OPERAND_SYMBOL_LABEL) {
                continue;
            }
            lir_symbol_label_t *l = op->output->value;
            if (!l->is_local) {
                continue;
            }
            char *ident = l->ident;
            for (int k = 0; k < 32; ++k) {
                char *next = table_get(to, ident);
                if (!next) {
                    break;
                }
                ident = next;
            }
            if (ident != l->ident) {
                lir_operand_t *label = lir_label_operand(ident, true);
                label->pos = op->output->pos;
                op->output = label;
            }
        }
    }
    table_free(to);
}

/**
 * The ops lower and the peephole leave without a reader go: the lea of an address the peephole folded into the
 * loads and stores that used it, a param nothing reads
 */
void lir_dce(closure_t *c) {
    if (!ssa_opt_enabled() || !c->fndef || c->fndef->is_asm || c->fndef->is_naked) {
        return;
    }
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            if (OP(node)->code == LIR_OPCODE_RAW_ASM) {
                return;
            }
        }
    }
    if (!remove_dead_ops(c, true)) {
        return;
    }
    for (int i = 0; i < c->blocks->count; ++i) {
        lir_set_quick_op(c->blocks->take[i]);
    }
}
