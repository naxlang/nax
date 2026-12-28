#include "agg_opt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/build/config.h"
#include "src/lir.h"
#include "src/lower/abi.h"
#include "src/module.h"
#include "src/register/register.h"
#include "src/symbol/symbol.h"
#include "utils/linked.h"
#include "utils/table.h"

#define SROA_MAX_LEAVES 16

typedef struct {
    int64_t off;
    int64_t size;
    type_t type;
} leaf_t;

typedef struct {
    stack_agg_t *agg;
    leaf_t leaves[SROA_MAX_LEAVES];
    int nleaves;
    char *leaf_idents[SROA_MAX_LEAVES];
    bool rejected;
    lir_op_t *lea;
} cand_t;

typedef struct {
    cand_t *alias; // the aggregate the var points to
    int64_t alias_off; // where in it (LEA [a + k] -> var)
    uint32_t occ; // operands that name the var
    uint32_t defs; // ops that define it
    bool interior; // an alias made by such a LEA, or a copy of one
} sroa_var_t;

typedef struct {
    closure_t *c;
    module_t *m;
    lir_op_t **ops;
    int n;
    sroa_var_t *vars; // by lir_var_id
    uint32_t vars_cap;
    slice_t *cands;
    cand_t **by_agg; // by stack_agg_t.id
    int aggs;
    bool *pair; // ops[i], ops[i + 1] copy memory through a temp var
    bool changed;
} sroa_t;

static void reject(sroa_t *s, cand_t *c) {
    if (c && !c->rejected) {
        c->rejected = true;
        s->changed = true;
    }
}

// .x code has no collector: a pointer may live in a scalar like any integer. .n keeps pointers in their
// aggregates, so that the stack maps still find them.
static _Thread_local bool sroa_pointers = false;

static bool leaf_kind_ok(type_t t) {
    if (t.storage_kind == STORAGE_KIND_IND || t.storage_size <= 0 || t.storage_size > 8) {
        return false;
    }
    type_kind k = t.map_imm_kind;
    if (sroa_pointers && (k == TYPE_ANYPTR || k == TYPE_PTR || k == TYPE_REF)) {
        return true;
    }
    return is_integer(k) || is_float(k); // a bool is a u8
}

static bool flatten_leaf(type_t t, int64_t base, cand_t *c) {
    if (!leaf_kind_ok(t) || c->nleaves >= SROA_MAX_LEAVES) {
        return false;
    }
    c->leaves[c->nleaves++] = (leaf_t) {.off = base, .size = t.storage_size, .type = t};
    return true;
}

// a field of the aggregate as its scalars: false for a kind that has none sroa can keep in a register
static bool flatten_field(type_t t, int64_t base, void *ctx) {
    cand_t *c = ctx;
    // a .x xfn value is the address of its code
    if (sroa_pointers && t.kind == TYPE_FN && t.fn && t.fn->is_x && t.storage_size == POINTER_SIZE) {
        return flatten_leaf(type_kind_new(TYPE_ANYPTR), base, c);
    }

    if (t.storage_kind != STORAGE_KIND_IND) {
        return flatten_leaf(t, base, c);
    }

    // a .x string or vec is its header by value: data, length, capacity, element_size, hash and the two words of
    // its allocator
    if (sroa_pointers && (t.kind == TYPE_STRING || t.kind == TYPE_VEC) && t.storage_size == sizeof(n_vec_t)) {
        type_t ptr = type_kind_new(TYPE_ANYPTR);
        type_t i64 = type_kind_new(TYPE_INT64);
        return flatten_leaf(ptr, base + offsetof(n_vec_t, data), c) &&
               flatten_leaf(i64, base + offsetof(n_vec_t, length), c) &&
               flatten_leaf(i64, base + offsetof(n_vec_t, capacity), c) &&
               flatten_leaf(i64, base + offsetof(n_vec_t, element_size), c) &&
               flatten_leaf(i64, base + offsetof(n_vec_t, hash), c) &&
               flatten_leaf(ptr, base + offsetof(n_vec_t, allocator), c) &&
               flatten_leaf(ptr, base + offsetof(n_vec_t, allocator_vtable), c);
    }

    // a .x interface value is the value and its vtable
    if (sroa_pointers && t.kind == TYPE_INTERFACE && t.storage_size == sizeof(n_interface_t)) {
        type_t ptr = type_kind_new(TYPE_ANYPTR);
        return flatten_leaf(ptr, base + offsetof(n_interface_t, value), c) &&
               flatten_leaf(ptr, base + offsetof(n_interface_t, vtable), c);
    }
    return false;
}

static bool flatten(type_t t, int64_t base, cand_t *c) {
    return type_each_field(t, base, flatten_field, c);
}

typedef struct {
    bool *field;
    int64_t size;
} field_bytes_t;

static bool mark_field(type_t t, int64_t base, void *ctx) {
    field_bytes_t *f = ctx;
    for (int64_t i = 0; i < (int64_t) t.storage_size; ++i) {
        if (base + i >= 0 && base + i < f->size) {
            f->field[base + i] = true;
        }
    }
    return true;
}

void agg_mark_padding(type_t t, bool *bytes, int64_t size) {
    field_bytes_t f = {calloc(size, sizeof(bool)), size};
    type_each_field(t, 0, mark_field, &f);
    for (int64_t i = 0; i < size; ++i) {
        if (!f.field[i]) {
            bytes[i] = true;
        }
    }
    free(f.field);
}

static int leaf_index(cand_t *c, int64_t off) {
    for (int i = 0; i < c->nleaves; ++i) {
        if (c->leaves[i].off == off) {
            return i;
        }
    }
    return -1;
}

static bool class_compatible(type_t a, type_t b) {
    return a.storage_size == b.storage_size &&
           type_kind_trans_alloc(a.map_imm_kind) == type_kind_trans_alloc(b.map_imm_kind) &&
           lir_same_extension(a.map_imm_kind, b.map_imm_kind);
}

// what is known of var, valid until the next call
static sroa_var_t *sroa_var(sroa_t *s, lir_var_t *var) {
    uint32_t id = lir_var_id(s->c, var);
    if (id >= s->vars_cap) {
        uint32_t cap = s->vars_cap * 2 > id ? s->vars_cap * 2 : id + 1;
        s->vars = realloc(s->vars, cap * sizeof(sroa_var_t));
        memset(s->vars + s->vars_cap, 0, (cap - s->vars_cap) * sizeof(sroa_var_t));
        s->vars_cap = cap;
    }
    return &s->vars[id];
}

static cand_t *alias_of(sroa_t *s, lir_operand_t *o) {
    if (!o || o->assert_type != LIR_OPERAND_VAR) {
        return NULL;
    }
    return sroa_var(s, o->value)->alias;
}

// the offset in its aggregate the var o points to
static int64_t alias_off(sroa_t *s, lir_operand_t *o) {
    if (!o || o->assert_type != LIR_OPERAND_VAR) {
        return 0;
    }
    return sroa_var(s, o->value)->alias_off;
}

// the offset in its aggregate of the base of the memory operand o
static int64_t base_off(sroa_t *s, lir_operand_t *o) {
    return alias_off(s, ((lir_indirect_addr_t *) o->value)->base);
}

static cand_t *base_alias(sroa_t *s, lir_operand_t *o) {
    if (!o || o->assert_type != LIR_OPERAND_INDIRECT_ADDR) {
        return NULL;
    }
    return alias_of(s, ((lir_indirect_addr_t *) o->value)->base);
}

static cand_t *live(cand_t *c) {
    return c && !c->rejected ? c : NULL;
}

static void count_operand(sroa_t *s, lir_operand_t *o, bool output) {
    if (!o) {
        return;
    }
    switch (o->assert_type) {
        case LIR_OPERAND_VAR: {
            sroa_var_t *v = sroa_var(s, o->value);
            v->occ++;
            v->defs += output;
            break;
        }
        case LIR_OPERAND_INDIRECT_ADDR: {
            lir_indirect_addr_t *addr = o->value;
            count_operand(s, addr->base, false);
            count_operand(s, addr->index, false);
            break;
        }
        case LIR_OPERAND_ARGS: {
            slice_t *args = o->value;
            for (int i = 0; i < args->count; ++i) {
                count_operand(s, args->take[i], false);
            }
            break;
        }
        default:
            break;
    }
}

// MOVE t <- [x + o]; MOVE [y + p] <- t: the copy lir_memory_mov makes, in the width it picked
static bool is_pair(sroa_t *s, lir_op_t *ld, lir_op_t *st) {
    if (ld->code != LIR_OPCODE_MOVE || st->code != LIR_OPCODE_MOVE) {
        return false;
    }
    if (!ld->first || ld->first->assert_type != LIR_OPERAND_INDIRECT_ADDR || !ld->output ||
        ld->output->assert_type != LIR_OPERAND_VAR) {
        return false;
    }
    if (!st->output || st->output->assert_type != LIR_OPERAND_INDIRECT_ADDR || !st->first ||
        st->first->assert_type != LIR_OPERAND_VAR) {
        return false;
    }
    sroa_var_t *t = sroa_var(s, ld->output->value);
    if (lir_var_id(s->c, ld->output->value) != lir_var_id(s->c, st->first->value) || t->occ != 2 || t->defs != 1) {
        return false;
    }
    lir_indirect_addr_t *a = ld->first->value;
    lir_indirect_addr_t *b = st->output->value;
    return !a->index && !b->index && a->type.storage_kind != STORAGE_KIND_IND &&
           b->type.storage_kind != STORAGE_KIND_IND && a->type.storage_size == b->type.storage_size;
}

static bool address_op(lir_op_t *op) {
    switch (op->code) {
        case LIR_OPCODE_LEA:
        case LIR_OPCODE_MEMCPY:
        case LIR_OPCODE_CALL:
        case LIR_OPCODE_RT_CALL:
        case LIR_OPCODE_PHI:
            return true;
        default:
            return false;
    }
}

static void collect(sroa_t *s) {
    s->ops = lir_op_array(s->c->operations, &s->n);
    for (int k = 0; k < s->n; ++k) {
        lir_op_t *op = s->ops[k];
        // FN_BEGIN defines the params: a param assigned again has two defs
        if (op->code == LIR_OPCODE_FN_BEGIN) {
            slice_t *params = op->output && op->output->assert_type == LIR_OPERAND_PARAMS ? op->output->value : NULL;
            for (int i = 0; params && i < params->count; ++i) {
                sroa_var(s, params->take[i])->defs++;
            }
            continue;
        }
        count_operand(s, op->first, false);
        count_operand(s, op->second, false);
        count_operand(s, op->addend, false);
        // a nop only keeps the var defined on a path that gives it no value
        count_operand(s, op->output, op->code != LIR_OPCODE_NOP);
    }
}

static cand_t *cand_for(sroa_t *s, stack_agg_t *agg) {
    return agg->id < s->aggs ? s->by_agg[agg->id] : NULL;
}

static stack_agg_t *lea_agg(lir_op_t *op);

static void build_candidates(sroa_t *s) {
    stack_agg_t *errable_agg = NULL;
    if (s->c->errable_storage && s->c->errable_storage->assert_type == LIR_OPERAND_STACK) {
        errable_agg = ((lir_stack_t *) s->c->errable_storage->value)->agg;
    }

    for (int i = 0; i < s->n; ++i) {
        stack_agg_t *agg = lea_agg(s->ops[i]);
        if (agg && agg->id >= s->aggs) {
            s->aggs = agg->id + 1;
        }
    }
    s->by_agg = calloc(s->aggs, sizeof(cand_t *));

    for (int i = 0; i < s->n; ++i) {
        lir_op_t *op = s->ops[i];
        stack_agg_t *agg = lea_agg(op);
        if (!agg) {
            continue;
        }

        cand_t *c = cand_for(s, agg);
        lir_var_t *var = op->output->value;
        if (c) {
            reject(s, c); // more than one lea
            continue;
        }

        c = NEW(cand_t);
        c->agg = agg;
        c->lea = op;
        s->by_agg[agg->id] = c;
        slice_push(s->cands, c);

        if (agg == errable_agg) {
            c->rejected = true; // errable storage
        } else if (!flatten(agg->type, 0, c)) {
            c->rejected = true; // layout
        } else if (c->nleaves == 0) {
            c->rejected = true; // no scalar
        }
        if (sroa_var(s, var)->defs != 1) {
            reject(s, c); // var defined twice
        }
        if (table_exist(s->c->stack_pins, var->old)) {
            reject(s, c); // address taken
        }
        sroa_var(s, var)->alias = c;
    }

    // `MOVE a <- b` makes a another name of the aggregate b points to
    bool grew = true;
    while (grew) {
        grew = false;
        for (int i = 0; i < s->n; ++i) {
            lir_op_t *op = s->ops[i];
            // `LEA [a + k] -> d`, the address of a field of a nested aggregate: d points k into what a points to
            bool interior = op->code == LIR_OPCODE_LEA && op->first &&
                            op->first->assert_type == LIR_OPERAND_INDIRECT_ADDR && op->output &&
                            op->output->assert_type == LIR_OPERAND_VAR &&
                            !((lir_indirect_addr_t *) op->first->value)->index &&
                            alias_of(s, ((lir_indirect_addr_t *) op->first->value)->base);
            if (!interior && (op->code != LIR_OPCODE_MOVE || !op->first || op->first->assert_type != LIR_OPERAND_VAR ||
                              !op->output || op->output->assert_type != LIR_OPERAND_VAR)) {
                continue;
            }
            cand_t *from = interior ? base_alias(s, op->first) : alias_of(s, op->first);
            if (!from) {
                continue;
            }
            int64_t off = interior ? base_off(s, op->first) + ((lir_indirect_addr_t *) op->first->value)->offset
                                   : alias_off(s, op->first);
            lir_var_t *to = op->output->value;
            cand_t *had = sroa_var(s, to)->alias;
            if (had) {
                if (had != from) {
                    reject(s, had); // two aggregates in one var
                    reject(s, from); // two aggregates in one var
                }
                continue;
            }
            bool inside = interior || sroa_var(s, op->first->value)->interior;
            sroa_var_t *v = sroa_var(s, to);
            v->alias = from;
            v->alias_off = off;
            v->interior = v->interior || inside;
            grew = true;
            if (v->defs != 1) {
                reject(s, from); // alias defined twice
            }
            if (table_exist(s->c->stack_pins, to->old)) {
                reject(s, from); // address taken
            }
        }
    }
}

// the leaves of c inside [off, off + size) must be whole: returns false when one straddles the range
static bool range_whole(cand_t *c, int64_t off, int64_t size) {
    for (int i = 0; i < c->nleaves; ++i) {
        leaf_t *l = &c->leaves[i];
        bool inside = l->off >= off && l->off + l->size <= off + size;
        bool outside = l->off + l->size <= off || l->off >= off + size;
        if (!inside && !outside) {
            return false;
        }
    }
    return true;
}

static bool same_shape(cand_t *x, int64_t xoff, cand_t *y, int64_t yoff, int64_t size) {
    for (int i = 0; i < x->nleaves; ++i) {
        leaf_t *l = &x->leaves[i];
        if (l->off < xoff || l->off + l->size > xoff + size) {
            continue;
        }
        int j = leaf_index(y, yoff + (l->off - xoff));
        if (j < 0 || !class_compatible(l->type, y->leaves[j].type)) {
            return false;
        }
    }
    for (int j = 0; j < y->nleaves; ++j) {
        leaf_t *l = &y->leaves[j];
        if (l->off < yoff || l->off + l->size > yoff + size) {
            continue;
        }
        if (leaf_index(x, xoff + (l->off - yoff)) < 0) {
            return false;
        }
    }
    return true;
}

// MEMCPY (dst, src[, count]) -> data: the address it writes and the one it reads
static lir_operand_t *memcpy_dst(lir_op_t *op) {
    return ((slice_t *) op->first->value)->take[0];
}

static lir_operand_t *memcpy_src(lir_op_t *op) {
    return ((slice_t *) op->first->value)->take[1];
}

// `MEMCPY dst, src, size` of two vars and a constant size: the size
static bool memcpy_vars(lir_op_t *op, int64_t *size) {
    if (op->code != LIR_OPCODE_MEMCPY || !op->addend || op->addend->assert_type != LIR_OPERAND_IMM ||
        memcpy_dst(op)->assert_type != LIR_OPERAND_VAR || memcpy_src(op)->assert_type != LIR_OPERAND_VAR) {
        return false;
    }
    *size = ((lir_imm_t *) op->addend->value)->int_value;
    return true;
}

// MEMCPY dst, src, size between whole aggregates: returns the size when the op is such a copy and one side is one
static bool memcpy_copy(sroa_t *s, lir_op_t *op, int64_t *size) {
    return memcpy_vars(op, size) && (alias_of(s, memcpy_dst(op)) || alias_of(s, memcpy_src(op)));
}

// `LEA [a + k] -> d` that only makes another name of a place in the aggregate a points to
static bool interior_lea(sroa_t *s, lir_op_t *op) {
    if (op->code != LIR_OPCODE_LEA || !op->first || op->first->assert_type != LIR_OPERAND_INDIRECT_ADDR ||
        !op->output || op->output->assert_type != LIR_OPERAND_VAR) {
        return false;
    }
    lir_indirect_addr_t *addr = op->first->value;
    cand_t *c = base_alias(s, op->first);
    return c && !addr->index && alias_of(s, op->output) == c;
}

static void classify_operand(sroa_t *s, lir_op_t *op, lir_operand_t *o, bool nested) {
    if (!o) {
        return;
    }

    if (o->assert_type == LIR_OPERAND_VAR) {
        cand_t *c = live(alias_of(s, o));
        if (!c) {
            return;
        }
        bool ok = false;
        if (!nested) {
            if (op == c->lea) {
                ok = true;
            } else if (op->code == LIR_OPCODE_MOVE && op->first && op->output &&
                       op->first->assert_type == LIR_OPERAND_VAR && op->output->assert_type == LIR_OPERAND_VAR &&
                       alias_of(s, op->first) == c && alias_of(s, op->output) == c) {
                ok = true;
            } else if (op->code == LIR_OPCODE_NOP && o == op->output &&
                       !sroa_var(s, o->value)->interior) {
                ok = true;
            } else if (op->code == LIR_OPCODE_RETURN && op->exploded && o == op->first) {
                ok = true; // the fields it returns are read before it
            }
        }
        if (!ok) {
            reject(s, c); // escapes
        }
        return;
    }

    if (o->assert_type == LIR_OPERAND_ARGS) {
        slice_t *args = o->value;
        for (int i = 0; i < args->count; ++i) {
            classify_operand(s, op, args->take[i], true);
        }
        return;
    }

    if (o->assert_type != LIR_OPERAND_INDIRECT_ADDR) {
        return;
    }

    lir_indirect_addr_t *addr = o->value;
    if (addr->index && alias_of(s, addr->index)) {
        reject(s, live(alias_of(s, addr->index))); // indexed
    }
    cand_t *c = live(alias_of(s, addr->base));
    if (!c) {
        return;
    }
    if (nested || address_op(op) || addr->index) {
        reject(s, c); // address used
        return;
    }
    if (addr->type.storage_kind == STORAGE_KIND_IND) {
        reject(s, c); // aggregate access
        return;
    }
    int idx = leaf_index(c, alias_off(s, addr->base) + addr->offset);
    if (idx < 0 || !class_compatible(c->leaves[idx].type, addr->type)) {
        reject(s, c); // access does not match a field
        return;
    }

    // a constant moved into a field keeps the register file of the field
    if (op->code == LIR_OPCODE_MOVE) {
        lir_operand_t *other = o == op->output ? op->first : op->output;
        if (other && other->assert_type == LIR_OPERAND_IMM &&
            type_kind_trans_alloc(((lir_imm_t *) other->value)->kind) !=
                    type_kind_trans_alloc(c->leaves[idx].type.map_imm_kind)) {
            reject(s, c); // constant of another kind
        }
    }
}

static void classify(sroa_t *s) {
    for (int i = 0; i < s->n; ++i) {
        lir_op_t *op = s->ops[i];
        if (op->code == LIR_OPCODE_FN_BEGIN) {
            continue;
        }

        if (s->pair[i]) {
            lir_indirect_addr_t *a = op->first->value;
            lir_indirect_addr_t *b = s->ops[i + 1]->output->value;
            cand_t *cs = live(alias_of(s, a->base));
            cand_t *cd = live(alias_of(s, b->base));
            int64_t size = a->type.storage_size;
            int64_t aoff = alias_off(s, a->base) + a->offset;
            int64_t boff = alias_off(s, b->base) + b->offset;
            if (cs && !range_whole(cs, aoff, size)) {
                reject(s, cs); // copy splits a field
            }
            if (cd && !range_whole(cd, boff, size)) {
                reject(s, cd); // copy splits a field
            }
            cs = live(cs);
            cd = live(cd);
            if (cs && cd && !same_shape(cs, aoff, cd, boff, size)) {
                reject(s, cs); // copy between different shapes
                reject(s, cd); // copy between different shapes
            }
            // the temp and the base vars are plain uses of the aliases
            i++;
            continue;
        }

        int64_t copy_size;
        if (memcpy_copy(s, op, &copy_size)) {
            cand_t *cd = live(alias_of(s, memcpy_dst(op)));
            cand_t *cs = live(alias_of(s, memcpy_src(op)));
            if (cd && alias_off(s, memcpy_dst(op)) != 0) {
                reject(s, cd); // copy into a nested aggregate
            }
            if (cs && alias_off(s, memcpy_src(op)) != 0) {
                reject(s, cs); // copy from a nested aggregate
            }
            cd = live(cd);
            cs = live(cs);
            if (cd && !range_whole(cd, 0, copy_size)) {
                reject(s, cd); // copy splits a field
            }
            if (cs && !range_whole(cs, 0, copy_size)) {
                reject(s, cs); // copy splits a field
            }
            cd = live(cd);
            cs = live(cs);
            if (cs && cd && cs != cd && !same_shape(cs, 0, cd, 0, copy_size)) {
                reject(s, cs); // copy between different shapes
                reject(s, cd); // copy between different shapes
            }
            continue;
        }

        if (interior_lea(s, op)) {
            continue;
        }
        classify_operand(s, op, op->first, false);
        classify_operand(s, op, op->second, false);
        classify_operand(s, op, op->addend, false);
        classify_operand(s, op, op->output, false);
    }
}

static lir_operand_t *leaf_var(sroa_t *s, cand_t *c, int index, int pos) {
    lir_operand_t *v = operand_new(LIR_OPERAND_VAR, lir_var_typed(c->leaf_idents[index], c->leaves[index].type));
    v->pos = pos;
    return v;
}

static lir_operand_t *replace_operand(sroa_t *s, lir_operand_t *o, bool *changed) {
    cand_t *c = live(base_alias(s, o));
    if (!c) {
        return o;
    }
    lir_indirect_addr_t *addr = o->value;
    int idx = leaf_index(c, alias_off(s, addr->base) + addr->offset);
    assert(idx >= 0);
    *changed = true;
    return leaf_var(s, c, idx, o->pos);
}

static lir_operand_t *memory_operand(lir_indirect_addr_t *addr, int64_t offset, type_t type, int pos) {
    lir_indirect_addr_t *n = NEW(lir_indirect_addr_t);
    *n = *addr;
    n->base = lir_operand_copy(addr->base);
    n->index = NULL;
    n->offset = offset;
    n->type = type;
    lir_operand_t *o = operand_new(LIR_OPERAND_INDIRECT_ADDR, n);
    o->pos = pos;
    return o;
}

static void stamp(lir_op_t *n, lir_op_t *like) {
    n->line = like->line;
    n->column = like->column;
}

static void relayout(closure_t *c) {
    c->stack_offset = 0;
    c->stack_gc_bits = bitmap_new(1024);
    for (int i = 0; i < c->stack_aggs->count; ++i) {
        stack_agg_t *agg = c->stack_aggs->take[i];
        agg->id = i;
        c->stack_offset += agg->type.storage_size == 0 ? 1 : agg->type.storage_size;
        c->stack_offset = align_up(c->stack_offset, POINTER_SIZE);

        stack_gc_bits_mark(c, agg->type, c->stack_offset);
        ((lir_stack_t *) agg->operand->value)->slot = -c->stack_offset;
    }
}


// ---------------------------------------------------------------------------------------------------------------
// cleanup after inlining, alias propagation and whole aggregate copy elimination
// ---------------------------------------------------------------------------------------------------------------

typedef struct {
    closure_t *c;
    lir_op_t **ops;
    bool *dead;
    int n;
    bool changed;
} ops_t;

static ops_t *ops_load(closure_t *c) {
    ops_t *o = NEW(ops_t);
    o->c = c;
    o->ops = lir_op_array(c->operations, &o->n);
    o->dead = calloc(o->n + 1, sizeof(bool));
    return o;
}

static void ops_store(ops_t *o) {
    if (!o->changed) {
        return;
    }
    linked_t *out = linked_new();
    for (int i = 0; i < o->n; ++i) {
        if (!o->dead[i]) {
            linked_push(out, o->ops[i]);
        }
    }
    o->c->operations = out;
}

// `<ident>.L<site>`: a label the inliner made
static bool clone_label(const char *ident) {
    size_t n = strlen(ident);
    size_t i = n;
    while (i > 0 && ident[i - 1] >= '0' && ident[i - 1] <= '9') {
        i--;
    }
    return i < n && i >= 2 && ident[i - 1] == 'L' && ident[i - 2] == '.';
}

static char *label_ident(lir_operand_t *o) {
    return o && o->assert_type == LIR_OPERAND_SYMBOL_LABEL ? ((lir_symbol_label_t *) o->value)->ident : NULL;
}

static void count_label_refs(lir_operand_t *o, table_t *refs) {
    if (!o) {
        return;
    }
    switch (o->assert_type) {
        case LIR_OPERAND_SYMBOL_LABEL:
            table_incr(refs, ((lir_symbol_label_t *) o->value)->ident);
            break;
        case LIR_OPERAND_INDIRECT_ADDR: {
            lir_indirect_addr_t *addr = o->value;
            count_label_refs(addr->base, refs);
            count_label_refs(addr->index, refs);
            break;
        }
        case LIR_OPERAND_ARGS: {
            slice_t *args = o->value;
            for (int i = 0; i < args->count; ++i) {
                count_label_refs(args->take[i], refs);
            }
            break;
        }
        default:
            break;
    }
}

// the count of the jumps and other references to each label of the ops that are not dead
static table_t *label_refs(ops_t *o) {
    table_t *refs = table_new();
    for (int i = 0; i < o->n; ++i) {
        if (o->dead[i]) {
            continue;
        }
        lir_op_t *op = o->ops[i];
        count_label_refs(op->first, refs);
        count_label_refs(op->second, refs);
        count_label_refs(op->addend, refs);
        if (op->code != LIR_OPCODE_LABEL) {
            count_label_refs(op->output, refs);
        }
    }
    return refs;
}

/**
 * What a splice leaves behind: `BAL end.L0; NOP r; BAL end.L0; LABEL end.L0`. Drops the code after a jump to a
 * label of the inliner, the jump to the next op, and the labels nothing jumps to, so that a straight line of the
 * caller is a straight line for the passes below and for the cfg.
 */
static void cleanup_clone_branches(closure_t *c) {
    ops_t *o = ops_load(c);
    bool clones = false;
    for (int i = 0; i < o->n && !clones; ++i) {
        clones = o->ops[i]->code == LIR_OPCODE_LABEL && clone_label(label_ident(o->ops[i]->output));
    }
    if (!clones) {
        return;
    }
    bool again;
    do {
        again = false;

        bool unreachable = false;
        for (int i = 0; i < o->n; ++i) {
            if (o->dead[i]) {
                continue;
            }
            lir_op_t *op = o->ops[i];
            if (op->code == LIR_OPCODE_LABEL) {
                unreachable = false;
            } else if (unreachable) {
                o->dead[i] = true;
                again = o->changed = true;
                continue;
            }
            char *target = op->code == LIR_OPCODE_BAL ? label_ident(op->output) : NULL;
            if (target && clone_label(target)) {
                unreachable = true;
            }
        }

        for (int i = 0; i < o->n; ++i) {
            if (o->dead[i] || o->ops[i]->code != LIR_OPCODE_BAL) {
                continue;
            }
            char *target = label_ident(o->ops[i]->output);
            if (!target || !clone_label(target)) {
                continue;
            }
            int j = i + 1;
            while (j < o->n && o->dead[j]) {
                j++;
            }
            if (j < o->n && o->ops[j]->code == LIR_OPCODE_LABEL &&
                str_equal(((lir_symbol_label_t *) o->ops[j]->output->value)->ident, target)) {
                o->dead[i] = true;
                again = o->changed = true;
            }
        }

        table_t *refs = label_refs(o);
        for (int i = 0; i < o->n; ++i) {
            if (o->dead[i] || o->ops[i]->code != LIR_OPCODE_LABEL) {
                continue;
            }
            char *ident = ((lir_symbol_label_t *) o->ops[i]->output->value)->ident;
            if (clone_label(ident) && table_count(refs, ident) == 0) {
                o->dead[i] = true;
                again = o->changed = true;
            }
        }
    } while (again);
    ops_store(o);
}

// the count of the definitions of each var: the params and the live ops that write it, a NOP one when nop
static var_counts_t *def_counts(ops_t *o, bool nop) {
    var_counts_t *defs = var_counts_new(o->c);
    for (int i = 0; i < o->n; ++i) {
        if (o->dead[i]) {
            continue;
        }
        lir_op_t *op = o->ops[i];
        if (op->code == LIR_OPCODE_FN_BEGIN && op->output && op->output->assert_type == LIR_OPERAND_PARAMS) {
            slice_t *params = op->output->value;
            for (int k = 0; k < params->count; ++k) {
                var_counts_add(defs, params->take[k], 1);
            }
        } else if ((nop || op->code != LIR_OPCODE_NOP) && op->output && op->output->assert_type == LIR_OPERAND_VAR) {
            var_counts_add(defs, op->output->value, 1);
        }
    }
    return defs;
}

// the integer value of o: an immediate, or a var in consts
static bool const_int(var_map_t *consts, lir_operand_t *o, int64_t *out) {
    if (!o) {
        return false;
    }
    if (o->assert_type == LIR_OPERAND_IMM) {
        lir_imm_t *imm = o->value;
        if (!is_integer(imm->kind)) {
            return false;
        }
        *out = imm->int_value;
        return true;
    }
    if (o->assert_type == LIR_OPERAND_VAR) {
        int64_t *value = var_map_get(consts, o->value);
        if (!value) {
            return false;
        }
        *out = *value;
        return true;
    }
    return false;
}

static void const_index_operand(var_map_t *consts, lir_operand_t *o, bool *changed) {
    if (!o) {
        return;
    }
    if (o->assert_type == LIR_OPERAND_ARGS) {
        slice_t *args = o->value;
        for (int i = 0; i < args->count; ++i) {
            const_index_operand(consts, args->take[i], changed);
        }
        return;
    }
    if (o->assert_type != LIR_OPERAND_INDIRECT_ADDR) {
        return;
    }
    lir_indirect_addr_t *addr = o->value;
    int64_t index;
    if (!addr->index || addr->index->assert_type != LIR_OPERAND_VAR || !const_int(consts, addr->index, &index)) {
        return;
    }
    int64_t offset = addr->offset + index * addr->scale;
    // an address takes a 32 bit displacement (amd64)
    if (offset < INT32_MIN || offset > INT32_MAX) {
        return;
    }
    addr->offset = offset;
    addr->index = NULL;
    addr->scale = 0;
    *changed = true;
}

/**
 * An index the inliner made constant (an argument that is an immediate), or one the source wrote as one:
 *
 *   BULT idx, len, end; RT_CALL throw_index_out_error; BAL error; LABEL end
 *
 * with idx an immediate, or a var that one MOVE of an immediate makes, below the immediate len never reaches the
 * error, so the check and the path to the error go away. An access [base + idx * scale] with such an idx becomes
 * [base + offset].
 */
static void const_index_fold(closure_t *c) {
    ops_t *o = ops_load(c);
    var_counts_t *defs = def_counts(o, true);

    // a var one move of an immediate, or one zero extension of such a var, makes
    var_map_t *consts = var_map_new(c);
    bool grew;
    do {
        grew = false;
        for (int i = 0; i < o->n; ++i) {
            lir_op_t *op = o->ops[i];
            if ((op->code != LIR_OPCODE_MOVE && op->code != LIR_OPCODE_UEXT) || !op->output ||
                op->output->assert_type != LIR_OPERAND_VAR) {
                continue;
            }
            lir_var_t *v = op->output->value;
            if (var_map_get(consts, v) || var_counts_get(defs, v) != 1 || table_exist(c->stack_pins, v->old) ||
                !is_integer(v->type.kind)) {
                continue;
            }
            int64_t value;
            if (!const_int(consts, op->first, &value)) {
                continue;
            }
            if (op->code == LIR_OPCODE_UEXT) {
                int64_t size = operand_type_storage_size(op->first);
                if (size <= 0 || size > 8) {
                    continue;
                }
                if (size < 8) {
                    value &= (int64_t) ((1ULL << (size * 8)) - 1);
                }
            }
            // only a value the var holds as it is: no bits cut off, no sign to extend
            int64_t var_size = type_kind_sizeof(v->type.kind);
            if (var_size <= 0 || var_size > 8 || value < 0 ||
                (var_size < 8 && (uint64_t) value >= (1ULL << (var_size * 8)))) {
                continue;
            }
            int64_t *slot = NEW(int64_t);
            *slot = value;
            var_map_set(consts, v, slot);
            grew = true;
        }
    } while (grew);

    table_t *refs = label_refs(o);

    for (int i = 0; i < o->n; ++i) {
        lir_op_t *op = o->ops[i];
        if (o->dead[i]) {
            continue;
        }
        const_index_operand(consts, op->first, &o->changed);
        const_index_operand(consts, op->second, &o->changed);
        const_index_operand(consts, op->output, &o->changed);

        int64_t index, length;
        char *end = op->code == LIR_OPCODE_BULT ? label_ident(op->output) : NULL;
        if (!end || !const_int(consts, op->first, &index) || op->second->assert_type != LIR_OPERAND_IMM ||
            !const_int(consts, op->second, &length) || (uint64_t) index >= (uint64_t) length) {
            continue;
        }
        // RT_CALL throw_index_out_error and BAL, or a BAL to the catch, up to the end label
        int j = i + 1;
        bool shape = true;
        for (; j < o->n; ++j) {
            lir_op_t *next = o->ops[j];
            if (next->code == LIR_OPCODE_LABEL) {
                break;
            }
            bool throw = next->code == LIR_OPCODE_RT_CALL && label_ident(next->first) &&
                         str_equal(label_ident(next->first), RT_CALL_THROW_INDEX_OUT_ERROR);
            if (!throw && next->code != LIR_OPCODE_BAL) {
                shape = false;
                break;
            }
        }
        if (!shape || j >= o->n || !str_equal(label_ident(o->ops[j]->output), end)) {
            continue;
        }
        for (int k = i; k < j; ++k) {
            o->dead[k] = true;
        }
        if (table_count(refs, end) == 1) {
            o->dead[j] = true;
        }
        o->changed = true;
    }
    ops_store(o);
}

// the pinned aggregate the var reaches, or NULL
static char *pin_root(var_map_t *alias, lir_operand_t *o) {
    if (!o || o->assert_type != LIR_OPERAND_VAR) {
        return NULL;
    }
    return var_map_get(alias, o->value);
}

// marks the roots a use of o lets go: anything but the base of an access, the args of a MEMCPY, a NOP and a def
static void pin_uses(var_map_t *alias, table_t *escaped, lir_op_t *op, lir_operand_t *o, bool output) {
    if (!o) {
        return;
    }
    switch (o->assert_type) {
        case LIR_OPERAND_VAR: {
            char *root = pin_root(alias, o);
            if (!root || output || op->code == LIR_OPCODE_NOP || op->code == LIR_OPCODE_MEMCPY) {
                return;
            }
            // MOVE a -> x and LEA [a + off] -> x into a var make an alias, which is followed in turn
            if (op->code == LIR_OPCODE_MOVE && o == op->first && op->output &&
                op->output->assert_type == LIR_OPERAND_VAR) {
                return;
            }
            table_set(escaped, root, (void *) 1);
            return;
        }
        case LIR_OPERAND_INDIRECT_ADDR: {
            lir_indirect_addr_t *addr = o->value;
            char *root = pin_root(alias, addr->index);
            // LEA [a + i * s] -> x: unpin_followed does not follow x
            if (!root && op->code == LIR_OPCODE_LEA && o == op->first && addr->index) {
                root = pin_root(alias, addr->base);
            }
            if (root) {
                table_set(escaped, root, (void *) 1);
            }
            return;
        }
        case LIR_OPERAND_ARGS: {
            slice_t *args = o->value;
            for (int i = 0; i < args->count; ++i) {
                lir_operand_t *arg = args->take[i];
                if (op->code == LIR_OPCODE_MEMCPY) {
                    pin_uses(alias, escaped, op, arg, false);
                    continue;
                }
                char *root = arg->assert_type == LIR_OPERAND_VAR ? pin_root(alias, arg) : NULL;
                if (!root && arg->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
                    lir_indirect_addr_t *addr = arg->value;
                    root = pin_root(alias, addr->base);
                    if (!root) {
                        root = pin_root(alias, addr->index);
                    }
                }
                if (root) {
                    table_set(escaped, root, (void *) 1);
                }
            }
            return;
        }
        case LIR_OPERAND_VARS: {
            // the params FN_BEGIN defines are no stack aggregate, any other list lets them go
            if (op->code == LIR_OPCODE_FN_BEGIN) {
                return;
            }
            slice_t *vars = o->value;
            for (int i = 0; i < vars->count; ++i) {
                char *root = var_map_get(alias, vars->take[i]);
                if (root) {
                    table_set(escaped, root, (void *) 1);
                }
            }
            return;
        }
        default:
            return;
    }
}

/**
 * A & or an `as anyptr` pins the stack aggregate it takes the address of (linear_stack_pin): the address may go to
 * code the compiler does not follow. Once the callees it went to are inlined, it may only reach accesses of this
 * function, as `style_defaults_on_zero(&s)` does. Then the pin goes, and the aggregate is one the copy elimination,
 * the scalar replacement and stack_merge follow like any other. The address is followed while it is only the base
 * of an access, an operand of a MEMCPY, or moved or LEA'd into a var that is followed in turn.
 */
static void unpin_followed(closure_t *c) {
    if (c->stack_pins->count == 0) {
        return;
    }
    ops_t *o = ops_load(c);
    var_map_t *alias = var_map_new(c); // var -> old ident of the pinned aggregate it points into
    bool pinned = false;
    for (int i = 0; i < o->n; ++i) {
        lir_op_t *op = o->ops[i];
        if (lea_agg(op)) {
            lir_var_t *v = op->output->value;
            if (table_exist(c->stack_pins, v->old)) {
                var_map_set(alias, v, v->old);
                pinned = true;
            }
        }
    }
    if (!pinned) {
        return;
    }

    table_t *escaped = table_new();
    bool grew;
    do {
        grew = false;
        for (int i = 0; i < o->n; ++i) {
            lir_op_t *op = o->ops[i];
            if ((op->code != LIR_OPCODE_MOVE && op->code != LIR_OPCODE_LEA) || !op->output ||
                op->output->assert_type != LIR_OPERAND_VAR) {
                continue;
            }
            char *root = NULL;
            if (op->code == LIR_OPCODE_MOVE) {
                root = pin_root(alias, op->first);
            } else if (op->first->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
                lir_indirect_addr_t *addr = op->first->value;
                root = addr->index ? NULL : pin_root(alias, addr->base);
            }
            if (!root) {
                continue;
            }
            lir_var_t *x = op->output->value;
            char *had = var_map_get(alias, x);
            if (!had) {
                var_map_set(alias, x, root);
                grew = true;
            } else if (!str_equal(had, root)) {
                // one var reaches two of them: neither is followed through it
                table_set(escaped, had, (void *) 1);
                table_set(escaped, root, (void *) 1);
            }
        }
    } while (grew);

    for (int i = 0; i < o->n; ++i) {
        lir_op_t *op = o->ops[i];
        pin_uses(alias, escaped, op, op->first, false);
        pin_uses(alias, escaped, op, op->second, false);
        pin_uses(alias, escaped, op, op->addend, false);
        pin_uses(alias, escaped, op, op->output, true);
        // an address stored to memory, MOVE a -> [x]: the output is no var, so pin_uses kept the source
        if (op->code == LIR_OPCODE_MOVE && op->output && op->output->assert_type != LIR_OPERAND_VAR) {
            char *root = pin_root(alias, op->first);
            if (root) {
                table_set(escaped, root, (void *) 1);
            }
        }
    }

    for (int i = 0; i < o->n; ++i) {
        lir_op_t *op = o->ops[i];
        if (!lea_agg(op)) {
            continue;
        }
        lir_var_t *v = op->output->value;
        if (table_exist(c->stack_pins, v->old) && !table_exist(escaped, v->old)) {
            table_delete(c->stack_pins, v->old);
        }
    }
}

static void rename_var(lir_var_t *v, lir_var_t *to) {
    v->ident = to->ident;
    v->old = to->old;
    v->id = to->id;
}

static bool ind_var(lir_operand_t *o) {
    if (!o || o->assert_type != LIR_OPERAND_VAR) {
        return false;
    }
    type_t t = ((lir_var_t *) o->value)->type;
    return t.storage_kind == STORAGE_KIND_IND && t.storage_size > 0;
}

/**
 * `MOVE a <- b` of two aggregate vars copies the address. When a has no other definition and b never changes, a is
 * b: the move goes away and a is renamed, so that the aggregate has one name for the passes that follow.
 */
static void alias_propagate(closure_t *c) {
    ops_t *o = ops_load(c);
    var_counts_t *defs = def_counts(o, false);

    var_map_t *rename = var_map_new(c); // var -> the var it becomes
    for (int i = 0; i < o->n; ++i) {
        lir_op_t *op = o->ops[i];
        if (op->code != LIR_OPCODE_MOVE || !ind_var(op->first) || !ind_var(op->output)) {
            continue;
        }
        lir_var_t *b = op->first->value;
        lir_var_t *a = op->output->value;
        if (var_counts_get(defs, a) != 1 || var_counts_get(defs, b) != 1 || table_exist(c->stack_pins, a->old) || table_exist(c->stack_pins, b->old) ||
            a->type.storage_size != b->type.storage_size || a->type.kind != b->type.kind) {
            continue;
        }
        lir_var_t *root = var_map_get(rename, b);
        var_map_set(rename, a, root ? root : b);
        o->dead[i] = true;
        o->changed = true;
    }
    if (o->changed) {
        slice_t *vars = slice_new();
        for (int i = 0; i < o->n; ++i) {
            if (o->dead[i]) {
                continue;
            }
            lir_op_vars(o->ops[i], LIR_VAR_ANY, vars);
            for (int k = 0; k < vars->count; ++k) {
                lir_var_t *to = var_map_get(rename, vars->take[k]);
                if (to) {
                    rename_var(vars->take[k], to);
                }
            }
        }
    }
    ops_store(o);
}

typedef enum {
    USE_NONE = 0,
    USE_LEA_DEF = 1, // the LEA that defines the var, or a nop def
    USE_BASE = 2, // the base of an access to memory
    USE_MEMCPY = 4, // an operand of a MEMCPY
    USE_OTHER = 8, // the address goes anywhere else
} use_t;

// everything copy_elim asks about the ops, built again after each copy it takes out
typedef struct {
    closure_t *c;
    ops_t *o;
    op_index_t *index; // of the live ops
    bool *marks; // lir_loop_spans of them, made when first asked for
    derived_t *derived; // of the aggregate a copy may take out
    derived_t *other; // of the one it goes to
    int *uses; // derived_uses
    int uses_cap;
    slice_t *removed; // stack_agg_t*, the aggregates that are gone
} copies_t;

// how many ops and params make var
static uint32_t var_defs(copies_t *x, lir_var_t *var) {
    var_ops_t ops = op_index_get(x->index, lir_var_id(x->c, var));
    return ops.defs + ops.params;
}

static bool is_var(copies_t *x, lir_operand_t *o, uint32_t id) {
    return o && o->assert_type == LIR_OPERAND_VAR && lir_var_id(x->c, o->value) == id;
}

static int operand_use(copies_t *x, lir_op_t *op, lir_operand_t *o, uint32_t id) {
    if (!o) {
        return USE_NONE;
    }
    switch (o->assert_type) {
        case LIR_OPERAND_VAR:
            if (!is_var(x, o, id)) {
                return USE_NONE;
            }
            if (op->code == LIR_OPCODE_MEMCPY) {
                return USE_MEMCPY;
            }
            if (op->code == LIR_OPCODE_NOP || (op->code == LIR_OPCODE_LEA && o == op->output)) {
                return USE_LEA_DEF;
            }
            return USE_OTHER;
        case LIR_OPERAND_INDIRECT_ADDR: {
            lir_indirect_addr_t *addr = o->value;
            return (is_var(x, addr->base, id) ? USE_BASE : USE_NONE) |
                   (is_var(x, addr->index, id) ? USE_OTHER : USE_NONE);
        }
        case LIR_OPERAND_ARGS: {
            slice_t *args = o->value;
            int use = USE_NONE;
            for (int i = 0; i < args->count; ++i) {
                int arg_use = operand_use(x, op, args->take[i], id);
                // the addresses of a MEMCPY are its args
                use |= op->code == LIR_OPCODE_MEMCPY ? arg_use : (arg_use != USE_NONE ? USE_OTHER : USE_NONE);
            }
            return use;
        }
        default:
            return USE_NONE;
    }
}

static int op_use(copies_t *x, lir_op_t *op, uint32_t id) {
    return operand_use(x, op, op->first, id) | operand_use(x, op, op->second, id) |
           operand_use(x, op, op->addend, id) | operand_use(x, op, op->output, id);
}

static stack_agg_t *lea_agg(lir_op_t *op) {
    if (op->code != LIR_OPCODE_LEA || !op->first || op->first->assert_type != LIR_OPERAND_STACK ||
        !op->output || op->output->assert_type != LIR_OPERAND_VAR) {
        return NULL;
    }
    return ((lir_stack_t *) op->first->value)->agg;
}

// the use the op makes of the vars in derived, as operand_use does for one var. A LEA or MOVE that makes a var of
// derived from one is a use as an address (USE_BASE), the var it makes is defined (USE_LEA_DEF)
static int derived_operand_use(lir_op_t *op, lir_operand_t *o, derived_t *derived) {
    if (!o) {
        return USE_NONE;
    }
    int64_t offset;
    switch (o->assert_type) {
        case LIR_OPERAND_VAR:
            if (!derived_offset(derived, o, &offset)) {
                return USE_NONE;
            }
            if (op->code == LIR_OPCODE_MEMCPY) {
                return USE_MEMCPY;
            }
            if (op->code == LIR_OPCODE_NOP || o == op->output) {
                return o == op->output && op->code != LIR_OPCODE_LEA && op->code != LIR_OPCODE_MOVE &&
                                       op->code != LIR_OPCODE_NOP
                               ? USE_OTHER // made by something that is no address of it
                               : USE_LEA_DEF;
            }
            if (op->code == LIR_OPCODE_MOVE && o == op->first && derived_offset(derived, op->output, &offset)) {
                return USE_BASE;
            }
            return USE_OTHER;
        case LIR_OPERAND_INDIRECT_ADDR: {
            lir_indirect_addr_t *addr = o->value;
            int use = USE_NONE;
            if (derived_offset(derived, addr->base, &offset)) {
                // LEA [d + i * s] -> x: derived_vars does not follow x, its address goes anywhere
                use |= op->code == LIR_OPCODE_LEA && o == op->first && addr->index ? USE_OTHER : USE_BASE;
            }
            if (derived_offset(derived, addr->index, &offset)) {
                use |= USE_OTHER;
            }
            return use;
        }
        case LIR_OPERAND_ARGS: {
            slice_t *args = o->value;
            int use = USE_NONE;
            for (int i = 0; i < args->count; ++i) {
                int arg_use = derived_operand_use(op, args->take[i], derived);
                use |= op->code == LIR_OPCODE_MEMCPY ? arg_use : (arg_use != USE_NONE ? USE_OTHER : USE_NONE);
            }
            return use;
        }
        case LIR_OPERAND_VARS: {
            slice_t *vars = o->value;
            for (int i = 0; i < vars->count; ++i) {
                if (derived_has(derived, vars->take[i])) {
                    return USE_OTHER;
                }
            }
            return USE_NONE;
        }
        default:
            return USE_NONE;
    }
}

static int derived_use(lir_op_t *op, derived_t *derived) {
    return derived_operand_use(op, op->first, derived) | derived_operand_use(op, op->second, derived) |
           derived_operand_use(op, op->addend, derived) | derived_operand_use(op, op->output, derived);
}

/**
 * The vars that point into the aggregate var `root` names: root itself at 0, and the vars a LEA [d + off] or a MOVE d
 * makes from one of them, at their offset. Each has one def, else it may point elsewhere too, and no pin (a & of a
 * field, linear_stack_pin), else its address goes anywhere: false then.
 */
static bool derived_vars(copies_t *x, lir_var_t *root, derived_t *derived) {
    derived_start(derived, root);
    for (int k = 0; k < derived->count; ++k) {
        var_ops_t v = op_index_get(x->index, derived->ids[k]);
        for (uint32_t u = v.uses; u < v.uses_end; ++u) {
            lir_op_t *op = x->index->ops[x->index->places[u]];
            if ((op->code != LIR_OPCODE_LEA && op->code != LIR_OPCODE_MOVE) || !op->output ||
                op->output->assert_type != LIR_OPERAND_VAR) {
                continue;
            }
            int64_t offset;
            if (op->code == LIR_OPCODE_MOVE) {
                if (!derived_offset(derived, op->first, &offset)) {
                    continue;
                }
            } else {
                if (op->first->assert_type != LIR_OPERAND_INDIRECT_ADDR) {
                    continue;
                }
                lir_indirect_addr_t *addr = op->first->value;
                if (addr->index || !derived_offset(derived, addr->base, &offset)) {
                    continue;
                }
                offset += addr->offset;
            }
            lir_var_t *to = op->output->value;
            if (derived_has(derived, to)) {
                continue;
            }
            if (var_defs(x, to) != 1 || offset < 0 ||
                table_exist(x->c->stack_pins, to->old)) {
                return false;
            }
            derived_add(derived, to, offset);
        }
    }
    return true;
}

// the places of the ops that name a var of derived into x->uses, in no order, one that names two of them twice: how many
static int derived_uses(copies_t *x, derived_t *derived) {
    int count = 0;
    for (int k = 0; k < derived->count; ++k) {
        var_ops_t v = op_index_get(x->index, derived->ids[k]);
        int n = (int) (v.uses_end - v.uses);
        if (count + n > x->uses_cap) {
            x->uses_cap = (count + n) * 2;
            x->uses = realloc(x->uses, x->uses_cap * sizeof(int));
        }
        for (int u = 0; u < n; ++u) {
            x->uses[count++] = (int) x->index->places[v.uses + u];
        }
    }
    return count;
}

// marks the bytes of the aggregate a write through a var of derived covers
static void covered_bytes(lir_op_t *op, derived_t *derived, int64_t agg_size, bool *bytes) {
    int64_t base;
    int64_t from = 0;
    int64_t size = 0;
    if (op->code == LIR_OPCODE_MEMCPY) {
        if (!derived_offset(derived, memcpy_dst(op), &base) || !op->addend ||
            op->addend->assert_type != LIR_OPERAND_IMM) {
            return;
        }
        from = base;
        size = ((lir_imm_t *) op->addend->value)->int_value;
    } else if (op->code == LIR_OPCODE_CLV || op->code == LIR_OPCODE_MOVE) {
        lir_operand_t *dst = op->output;
        if (!dst || dst->assert_type != LIR_OPERAND_INDIRECT_ADDR) {
            return;
        }
        lir_indirect_addr_t *addr = dst->value;
        if (addr->index || !derived_offset(derived, addr->base, &base)) {
            return;
        }
        from = base + addr->offset;
        size = addr->type.storage_size;
    } else {
        return;
    }
    if (from < 0 || size <= 0 || from + size > agg_size) {
        return;
    }
    for (int64_t i = 0; i < size; ++i) {
        bytes[from + i] = true;
    }
}

// op passes the aggregate var id to a call by value, and uses it no other way: the callee has it for the call only
static bool byvalue_arg_use(copies_t *x, lir_op_t *op, uint32_t id) {
    if (op->code != LIR_OPCODE_CALL || !op->second || op->second->assert_type != LIR_OPERAND_ARGS) {
        return false;
    }
    if (operand_use(x, op, op->first, id) != USE_NONE || operand_use(x, op, op->output, id) != USE_NONE) {
        return false;
    }
    slice_t *args = op->second->value;
    bool seen = false;
    for (int i = 0; i < args->count; ++i) {
        lir_operand_t *a = args->take[i];
        if (is_var(x, a, id)) {
            lir_var_t *v = a->value;
            if (v->type.kind != TYPE_STRUCT && v->type.kind != TYPE_ARR) {
                return false;
            }
            seen = true;
        } else if (operand_use(x, op, a, id) != USE_NONE) {
            return false;
        }
    }
    return seen;
}

// the ops at the indexes in hoist (rising, all after a) move to just before a, in their order
static void hoist_ops(ops_t *o, int a, int *hoist, int hoists) {
    lir_op_t **ops = calloc(o->n + 1, sizeof(lir_op_t *));
    bool *dead = calloc(o->n + 1, sizeof(bool));
    int n = 0;
    for (int i = 0; i < a; ++i) {
        ops[n] = o->ops[i];
        dead[n++] = o->dead[i];
    }
    for (int k = 0; k < hoists; ++k) {
        ops[n] = o->ops[hoist[k]];
        dead[n++] = false;
    }
    for (int i = a; i < o->n; ++i) {
        bool moved = false;
        for (int k = 0; k < hoists && !moved; ++k) {
            moved = hoist[k] == i;
        }
        if (!moved) {
            ops[n] = o->ops[i];
            dead[n++] = o->dead[i];
        }
    }
    free(o->ops);
    free(o->dead);
    o->ops = ops;
    o->dead = dead;
}

#define COPY_ELIM_MAX_OPS 20000

// the place of the op whose output is the var v, when exactly one op makes it, else -1
static int def_index(copies_t *x, lir_operand_t *v) {
    if (v->assert_type != LIR_OPERAND_VAR) {
        return -1;
    }
    var_ops_t ops = op_index_get(x->index, lir_var_id(x->c, v->value));
    return ops.defs + ops.params == 1 ? (int) ops.def - 1 : -1;
}

static lir_op_t *single_def(copies_t *x, lir_operand_t *v) {
    int i = def_index(x, v);
    return i < 0 ? NULL : x->o->ops[i];
}

// the place of the LEA of a stack aggregate that is the one op making the var v, else -1
static int agg_lea_index(copies_t *x, lir_operand_t *v) {
    int i = def_index(x, v);
    return i >= 0 && lea_agg(x->o->ops[i]) ? i : -1;
}

static bool in_loop(copies_t *x, int i) {
    if (!x->marks) {
        x->marks = lir_loop_spans(x->o->ops, x->o->dead, x->o->n);
    }
    return x->marks[i];
}

// every live op that names `from` names `to` instead
static void rename_uses(copies_t *x, lir_var_t *from, lir_var_t *to) {
    uint32_t id = lir_var_id(x->c, from);
    var_ops_t ops = op_index_get(x->index, id);
    slice_t *vars = slice_new();
    for (uint32_t u = ops.uses; u < ops.uses_end; ++u) {
        int i = (int) x->index->places[u];
        if (x->o->dead[i]) {
            continue;
        }
        lir_op_vars(x->o->ops[i], LIR_VAR_ANY, vars);
        for (int k = 0; k < vars->count; ++k) {
            if (lir_var_id(x->c, vars->take[k]) == id) {
                rename_var(vars->take[k], to);
            }
        }
    }
}

/**
 * `MEMCPY dst, src, N` between two stack aggregates of the function: when nothing of src is used after the copy and
 * nothing of dst before it, they can be one aggregate.
 *
 *   - src: every use sits between its first write and the copy, which is a straight line that writes all of it, so it
 *     is dead when that line is entered again (a loop) and nothing else can observe it; the address goes nowhere
 *   - dst: every use is after the copy; its address may go anywhere, unless the copy is in a loop (a pointer taken in
 *     a former round would see src while it is being written)
 */
static bool copy_elim_one(copies_t *x, int m) {
    ops_t *o = x->o;
    lir_op_t *cp = o->ops[m];
    int64_t size;
    if (!memcpy_vars(cp, &size)) {
        return false;
    }
    lir_var_t *dst = memcpy_dst(cp)->value;
    lir_var_t *src = memcpy_src(cp)->value;
    int dst_lea = agg_lea_index(x, memcpy_dst(cp));
    int src_lea = agg_lea_index(x, memcpy_src(cp));
    if (dst_lea < 0 || src_lea < 0 || dst_lea == src_lea || table_exist(o->c->stack_pins, src->old) || size > 4096) {
        return false;
    }

    stack_agg_t *dst_agg = lea_agg(o->ops[dst_lea]);
    stack_agg_t *src_agg = lea_agg(o->ops[src_lea]);
    if (dst_agg->type.storage_size != size || src_agg->type.storage_size != size ||
        type_hash(dst_agg->type) != type_hash(src_agg->type) ||
        o->ops[dst_lea]->first == o->c->errable_storage || o->ops[src_lea]->first == o->c->errable_storage) {
        return false;
    }

    // src and the vars that point into it (LEA [src + off], MOVE src): every use of one is in the window
    derived_t *derived = x->derived;
    if (!derived_vars(x, src, derived)) {
        return false;
    }
    int first = m; // the copy itself reads src
    int uses = derived_uses(x, derived);
    for (int k = 0; k < uses; ++k) {
        int i = x->uses[k];
        if (i == src_lea) {
            continue;
        }
        int use = derived_use(o->ops[i], derived);
        if (use == USE_NONE || use == USE_LEA_DEF) {
            continue;
        }
        if (i > m || (use & USE_OTHER)) {
            return false;
        }
        first = i < first ? i : first;
    }

    bool *bytes = calloc(size, sizeof(bool));
    agg_mark_padding(src_agg->type, bytes, size);
    for (int i = first; i < m; ++i) {
        if (o->dead[i]) {
            continue;
        }
        lir_op_t *op = o->ops[i];
        if (op->code == LIR_OPCODE_LABEL || lir_op_branch(op) || op->code == LIR_OPCODE_RETURN) {
            return false;
        }
        covered_bytes(op, derived, size, bytes);
    }
    for (int64_t i = 0; i < size; ++i) {
        if (!bytes[i]) {
            return false;
        }
    }

    // dst and the vars that point into it: none used before the copy, none let go in a loop
    derived_t *dst_derived = x->other;
    if (!derived_vars(x, dst, dst_derived)) {
        return false;
    }
    uint32_t dst_id = lir_var_id(x->c, dst);
    uses = derived_uses(x, dst_derived);
    for (int k = 0; k < uses; ++k) {
        int i = x->uses[k];
        if (i == dst_lea || i == m) {
            continue;
        }
        int use = derived_use(o->ops[i], dst_derived);
        if (use == USE_NONE || use == USE_LEA_DEF) {
            continue;
        }
        if (i < m || ((use & USE_OTHER) && in_loop(x, m) && !byvalue_arg_use(x, o->ops[i], dst_id))) {
            return false;
        }
    }

    // the uses of dst become uses of src, which the LEA of src need not dominate (it may sit in a branch and they in
    // another block). The LEA is only the address of a stack slot: moved to the entry, it dominates every use
    int last_dst = m;
    var_ops_t dst_ops = op_index_get(x->index, dst_id);
    for (uint32_t u = dst_ops.uses; u < dst_ops.uses_end; ++u) {
        int i = (int) x->index->places[u];
        if (i > last_dst && op_use(x, o->ops[i], dst_id) != USE_NONE) {
            last_dst = i;
        }
    }
    bool straight = src_lea < last_dst;
    for (int i = src_lea + 1; straight && i < last_dst; ++i) {
        if (o->dead[i]) {
            continue;
        }
        lir_op_t *op = o->ops[i];
        straight = !(op->code == LIR_OPCODE_LABEL || lir_op_branch(op) || op->code == LIR_OPCODE_RETURN);
    }

    // the address of dst may be kept from the copy on (a &, see linear_stack_pin): the one aggregate keeps it
    if (table_exist(o->c->stack_pins, dst->old)) {
        table_set(o->c->stack_pins, src->old, src);
    }

    o->dead[m] = true;
    o->dead[dst_lea] = true;
    o->changed = true;
    rename_uses(x, dst, src);
    if (!straight) {
        // the entry: after FN_BEGIN, which defines the params the LEA must not come before
        int entry = 0;
        while (o->ops[entry]->code != LIR_OPCODE_FN_BEGIN) {
            entry++;
        }
        if (entry < src_lea) {
            hoist_ops(o, entry + 1, &src_lea, 1);
        }
    }
    slice_push(x->removed, dst_agg);
    return true;
}

// a and b, vars, hold one address: one var, or LEA [base + k] of one base that nothing makes twice
static bool same_address(copies_t *x, lir_operand_t *a, lir_operand_t *b) {
    if (a->assert_type != LIR_OPERAND_VAR || b->assert_type != LIR_OPERAND_VAR) {
        return false;
    }
    if (is_var(x, b, lir_var_id(x->c, a->value))) {
        return var_defs(x, a->value) <= 1;
    }
    lir_op_t *da = single_def(x, a);
    lir_op_t *db = single_def(x, b);
    if (!da || !db || da->code != LIR_OPCODE_LEA || db->code != LIR_OPCODE_LEA ||
        da->first->assert_type != LIR_OPERAND_INDIRECT_ADDR || db->first->assert_type != LIR_OPERAND_INDIRECT_ADDR) {
        return false;
    }
    lir_indirect_addr_t *p = da->first->value;
    lir_indirect_addr_t *q = db->first->value;
    if (p->index || q->index || p->offset != q->offset || !p->base || !q->base ||
        p->base->assert_type != LIR_OPERAND_VAR || q->base->assert_type != LIR_OPERAND_VAR) {
        return false;
    }
    return is_var(x, q->base, lir_var_id(x->c, p->base->value)) && var_defs(x, p->base->value) <= 1;
}

// the LEA of the stack slot v points into, and the offset into it: v is that LEA's var, or a MOVE d or LEA [d + k] of
// such a d
static lir_op_t *root_lea_offset(copies_t *x, lir_operand_t *v, int64_t *offset) {
    int64_t at = 0;
    for (int depth = 0; depth < 16; ++depth) {
        lir_op_t *def = v ? single_def(x, v) : NULL;
        if (!def) {
            return NULL;
        }
        if (def->code == LIR_OPCODE_MOVE) {
            v = def->first;
            continue;
        }
        if (def->code != LIR_OPCODE_LEA || !def->first) {
            return NULL;
        }
        if (def->first->assert_type == LIR_OPERAND_STACK) {
            *offset = at;
            return def;
        }
        if (def->first->assert_type != LIR_OPERAND_INDIRECT_ADDR) {
            return NULL;
        }
        lir_indirect_addr_t *addr = def->first->value;
        if (addr->index) {
            return NULL;
        }
        at += addr->offset;
        v = addr->base;
    }
    return NULL;
}

// the LEA of the stack slot the address var v points into
static lir_op_t *root_lea(copies_t *x, lir_operand_t *v) {
    int64_t offset;
    return root_lea_offset(x, v, &offset);
}

// where t is to go: bytes from..from+size of the slot region. hidden: the address of region goes nowhere but to
// accesses of this function, so a pointer from elsewhere does not reach it
typedef struct {
    lir_stack_t *region;
    int64_t from;
    int64_t size;
    bool hidden;
} into_t;

// an access of size bytes (-1 unknown) at base + offset is t's (derived), of a slot other than the region's, of the
// region's bytes other than those t goes to, or through a pointer that cannot reach the region
static bool address_apart(copies_t *x, lir_operand_t *base, int64_t offset, int64_t size, into_t *into) {
    int64_t at;
    if (derived_offset(x->derived, base, &at)) {
        return true;
    }
    lir_op_t *lea = root_lea_offset(x, base, &at);
    if (!lea) {
        return into->hidden;
    }
    if (((lir_stack_t *) lea->first->value)->slot != into->region->slot) {
        return true;
    }
    at += offset;
    return size > 0 && (at + size <= into->from || at >= into->from + into->size);
}

static bool memory_apart(copies_t *x, lir_op_t *op, lir_operand_t *o, into_t *into) {
    if (!o) {
        return true;
    }
    if (o->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
        lir_indirect_addr_t *addr = o->value;
        return !addr->index && address_apart(x, addr->base, addr->offset, addr->type.storage_size, into);
    }
    if (o->assert_type == LIR_OPERAND_ARGS) {
        slice_t *args = o->value;
        int64_t n = op->code == LIR_OPCODE_MEMCPY && op->addend && op->addend->assert_type == LIR_OPERAND_IMM
                            ? ((lir_imm_t *) op->addend->value)->int_value
                            : -1;
        for (int i = 0; i < args->count; ++i) {
            lir_operand_t *arg = args->take[i];
            if (op->code == LIR_OPCODE_MEMCPY && i < 2) {
                if (!address_apart(x, arg, 0, n, into)) {
                    return false;
                }
            } else if (!memory_apart(x, op, arg, into)) {
                return false;
            }
        }
    }
    return true;
}

// a read of t's bytes by op (a load through it, or a MEMCPY from it); a LEA [t + k] reads none
static bool reads_derived(lir_op_t *op, derived_t *derived) {
    int64_t offset;
    if (op->code == LIR_OPCODE_LEA) {
        return false;
    }
    if (op->code == LIR_OPCODE_MEMCPY) {
        return derived_offset(derived, memcpy_src(op), &offset);
    }
    lir_operand_t *ins[] = {op->first, op->second, op->addend};
    for (int k = 0; k < 3; ++k) {
        lir_operand_t *x = ins[k];
        if (x && x->assert_type == LIR_OPERAND_INDIRECT_ADDR &&
            derived_offset(derived, ((lir_indirect_addr_t *) x->value)->base, &offset)) {
            return true;
        }
    }
    return false;
}

// the address of the slot lea makes goes only to accesses of this function, to copies and to its return
static bool region_hidden(copies_t *x, lir_op_t *lea) {
    lir_var_t *root = lea->output->value;
    if (table_exist(x->c->stack_pins, root->old)) {
        return false;
    }
    derived_t *derived = x->other;
    if (!derived_vars(x, root, derived)) {
        return false;
    }
    int uses = derived_uses(x, derived);
    for (int k = 0; k < uses; ++k) {
        lir_op_t *op = x->o->ops[x->uses[k]];
        if (!(derived_use(op, derived) & USE_OTHER)) {
            continue;
        }
        int64_t at;
        if (op->code == LIR_OPCODE_RETURN && derived_offset(derived, op->first, &at) && at == 0 &&
            (!op->second || op->exploded) && !op->output) {
            continue;
        }
        return false;
    }
    return true;
}

/**
 * The ops at or after a that make the address v, a MOVE d or LEA [d + k] of a slot's LEA: none of them before b,
 * none reading memory. They go to hoist, in their order, to move before a.
 */
static bool address_chain(copies_t *x, lir_operand_t *v, int a, int b, int *hoist, int *hoists) {
    ops_t *o = x->o;
    int found[16];
    int n = 0;
    for (int depth = 0; depth < 16; ++depth) {
        int i = def_index(x, v);
        if (i < 0) {
            return false;
        }
        lir_op_t *def = o->ops[i];
        if (i >= a) {
            if (i >= b || o->dead[i]) {
                return false;
            }
            found[n++] = i;
        }
        if (def->code == LIR_OPCODE_MOVE && def->first->assert_type == LIR_OPERAND_VAR) {
            v = def->first;
            continue;
        }
        if (def->code != LIR_OPCODE_LEA || !def->first) {
            return false;
        }
        if (def->first->assert_type == LIR_OPERAND_STACK) {
            // in the order they come
            *hoists = n;
            for (int k = 0; k < n; ++k) {
                hoist[k] = found[n - 1 - k];
            }
            return true;
        }
        if (def->first->assert_type != LIR_OPERAND_INDIRECT_ADDR ||
            ((lir_indirect_addr_t *) def->first->value)->index) {
            return false;
        }
        v = ((lir_indirect_addr_t *) def->first->value)->base;
    }
    return false;
}

/**
 * `MEMCPY R, t, N` with t a stack aggregate of N bytes nothing reads afterwards and R part of another slot: t is built
 * on a straight line before the copy, either from R itself (`MEMCPY t, R, N`: the round trip of
 * `x.f = x.f.with(v)` once the method is inlined) or written whole before it is read (`x.f = make()`). Meanwhile
 * nothing reads or writes R's slot but through t, so t can be R.
 */
static bool copy_into_one(copies_t *x, int b) {
    ops_t *o = x->o;
    lir_op_t *cp = o->ops[b];
    int64_t size;
    if (!memcpy_vars(cp, &size)) {
        return false;
    }
    lir_var_t *t = memcpy_src(cp)->value;
    lir_operand_t *to = memcpy_dst(cp);
    int t_lea = agg_lea_index(x, memcpy_src(cp));
    if (t_lea < 0 || table_exist(o->c->stack_pins, t->old) || size > 4096) {
        return false;
    }
    stack_agg_t *agg = lea_agg(o->ops[t_lea]);
    if (agg->type.storage_size != size || o->ops[t_lea]->first == o->c->errable_storage) {
        return false;
    }
    derived_t *derived = x->derived;
    if (!derived_vars(x, t, derived)) {
        return false;
    }
    int64_t offset;
    if (derived_offset(derived, to, &offset)) {
        return false;
    }
    into_t into = {.size = size};
    lir_op_t *region_lea = root_lea_offset(x, to, &into.from);
    into.region = region_lea ? region_lea->first->value : NULL;
    lir_stack_t *region = into.region;
    if (!region || ((lir_stack_t *) o->ops[t_lea]->first->value)->slot == region->slot) {
        return false;
    }

    // t and what points into it: used only up to the copy, and only as an address of memory
    int a = b; // the copy itself reads t
    int uses = derived_uses(x, derived);
    for (int k = 0; k < uses; ++k) {
        int i = x->uses[k];
        if (i == t_lea) {
            continue;
        }
        int use = derived_use(o->ops[i], derived);
        if (use == USE_NONE) {
            continue;
        }
        if (i > b || (use & USE_OTHER)) {
            return false;
        }
        a = i < a ? i : a;
    }
    if (a == b) {
        return false;
    }
    into.hidden = region_hidden(x, region_lea);
    // the address of R, made after t is first written (the literal of `return T{.., f: t, ..}` is laid out at the
    // return), goes up before that: what makes it is only addresses of slots
    int hoist[16];
    int hoists = 0;
    int to_def = def_index(x, to);
    if (to_def < 0) {
        return false;
    }
    if (to_def >= a && !address_chain(x, to, a, b, hoist, &hoists)) {
        return false;
    }

    lir_op_t *first = o->ops[a];
    bool round = first->code == LIR_OPCODE_MEMCPY && first->addend && first->addend->assert_type == LIR_OPERAND_IMM &&
                 ((lir_imm_t *) first->addend->value)->int_value == size &&
                 derived_offset(derived, memcpy_dst(first), &offset) && offset == 0 &&
                 !derived_offset(derived, memcpy_src(first), &offset) &&
                 same_address(x, memcpy_src(first), to);

    bool *bytes = calloc(size, sizeof(bool));
    agg_mark_padding(agg->type, bytes, size);
    bool whole = round;
    bool ok = true;
    for (int i = a; ok && i < b; ++i) {
        if (o->dead[i] || (round && i == a)) {
            continue;
        }
        lir_op_t *op = o->ops[i];
        if (op->code == LIR_OPCODE_LABEL || lir_op_branch(op) || op->code == LIR_OPCODE_RETURN ||
            op->code == LIR_OPCODE_CALL || op->code == LIR_OPCODE_RT_CALL || op->code == LIR_OPCODE_PHI) {
            ok = false;
            break;
        }
        // a LEA reads no memory
        if ((op->code != LIR_OPCODE_LEA && !memory_apart(x, op, op->first, &into)) ||
            !memory_apart(x, op, op->second, &into) || !memory_apart(x, op, op->addend, &into) ||
            !memory_apart(x, op, op->output, &into)) {
            ok = false;
            break;
        }
        if (!whole && reads_derived(op, derived)) {
            ok = false;
            break;
        }
        if (!whole) {
            covered_bytes(op, derived, size, bytes);
            whole = true;
            for (int64_t k = 0; k < size && whole; ++k) {
                whole = bytes[k];
            }
        }
    }
    free(bytes);
    if (!ok || !whole) {
        return false;
    }

    if (round) {
        o->dead[a] = true;
    }
    o->dead[b] = true;
    o->dead[t_lea] = true;
    o->changed = true;
    rename_uses(x, t, to->value);
    if (hoists > 0) {
        hoist_ops(o, a, hoist, hoists);
    }
    slice_push(x->removed, agg);
    return true;
}

// a write through o, an address of memory, cannot reach what src points to: o points into a slot of this function
// whose address goes nowhere (no pin), and src does not point into that slot
static bool write_apart(copies_t *x, lir_operand_t *base, lir_op_t *src_root) {
    lir_op_t *lea = root_lea(x, base);
    if (!lea || table_exist(x->c->stack_pins, ((lir_var_t *) lea->output->value)->old)) {
        return false;
    }
    return !src_root || ((lir_stack_t *) lea->first->value)->slot != ((lir_stack_t *) src_root->first->value)->slot;
}

/**
 * `MEMCPY t, P, N` with t a stack aggregate of N bytes that is only read afterwards (a by-value aggregate parameter
 * of an inlined callee that only reads it): when nothing from the copy to the last read can write what P points to,
 * the reads can be of P itself. Writes between are only to slots whose address goes nowhere, other than P's; no calls;
 * and no jump enters that stretch from outside it.
 */
static bool copy_read_one(copies_t *x, int m) {
    ops_t *o = x->o;
    lir_op_t *cp = o->ops[m];
    int64_t size;
    if (!memcpy_vars(cp, &size)) {
        return false;
    }
    lir_var_t *t = memcpy_dst(cp)->value;
    lir_operand_t *from = memcpy_src(cp);
    int t_lea = agg_lea_index(x, memcpy_dst(cp));
    if (t_lea < 0 || table_exist(o->c->stack_pins, t->old)) {
        return false;
    }
    if (is_var(x, from, lir_var_id(x->c, t)) || var_defs(x, from->value) > 1) {
        return false;
    }
    stack_agg_t *agg = lea_agg(o->ops[t_lea]);
    if (agg->type.storage_size != size || o->ops[t_lea]->first == o->c->errable_storage) {
        return false;
    }
    derived_t *derived = x->derived;
    if (!derived_vars(x, t, derived)) {
        return false;
    }
    int64_t offset;
    if (derived_offset(derived, from, &offset)) {
        return false;
    }
    // t: written by the copy only, read after it, the address going nowhere else
    int first = o->n;
    int last = -1;
    int uses = derived_uses(x, derived);
    for (int k = 0; k < uses; ++k) {
        int i = x->uses[k];
        if (i == t_lea || i == m) {
            continue;
        }
        lir_op_t *op = o->ops[i];
        int use = derived_use(op, derived);
        if (use == USE_NONE) {
            continue;
        }
        if (use & USE_OTHER) {
            return false;
        }
        if (use != USE_LEA_DEF) {
            if (i < m) {
                return false;
            }
            bool writes = false;
            if (op->code == LIR_OPCODE_MEMCPY) {
                writes = derived_offset(derived, memcpy_dst(op), &offset);
            } else if (op->output && op->output->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
                writes = derived_offset(derived, ((lir_indirect_addr_t *) op->output->value)->base, &offset);
            }
            if (writes) {
                return false;
            }
        }
        first = i < first ? i : first;
        last = i > last ? i : last;
    }
    if (last < 0) {
        return false;
    }
    int from_def = def_index(x, from);
    if (from_def >= 0 && from_def >= first) {
        return false;
    }
    if (from_def < 0 && var_defs(x, from->value) != 0) {
        return false;
    }
    lir_op_t *src_root = root_lea(x, from);

    // the stretch: no calls, no write that may reach P, no jump into it from outside
    table_t *inside = table_new();
    for (int i = m + 1; i <= last; ++i) {
        if (!o->dead[i] && o->ops[i]->code == LIR_OPCODE_LABEL) {
            table_set(inside, ((lir_symbol_label_t *) o->ops[i]->output->value)->ident, (void *) 1);
        }
    }
    for (int i = 0; i < o->n; ++i) {
        if (o->dead[i]) {
            continue;
        }
        lir_op_t *op = o->ops[i];
        bool within = i > m && i <= last;
        if (!within) {
            if (inside->count > 0 && op->code != LIR_OPCODE_LABEL) {
                char *target = label_ident(op->output);
                if (target && table_exist(inside, target)) {
                    return false;
                }
            }
            continue;
        }
        // the index check's throw writes no memory of the program
        bool index_throw = op->code == LIR_OPCODE_RT_CALL && label_ident(op->first) &&
                           str_equal(label_ident(op->first), RT_CALL_THROW_INDEX_OUT_ERROR);
        if ((op->code == LIR_OPCODE_CALL || op->code == LIR_OPCODE_RT_CALL) && !index_throw) {
            return false;
        }
        if (op->code == LIR_OPCODE_MEMCPY) {
            if (!write_apart(x, memcpy_dst(op), src_root)) {
                return false;
            }
        } else if (op->output && op->output->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
            lir_indirect_addr_t *addr = op->output->value;
            if (addr->index || !write_apart(x, addr->base, src_root)) {
                return false;
            }
        }
    }

    o->dead[m] = true;
    o->dead[t_lea] = true;
    o->changed = true;
    rename_uses(x, t, from->value);
    slice_push(x->removed, agg);
    return true;
}

static void copy_elim(closure_t *c) {
    ops_t *o = ops_load(c);
    if (o->n > COPY_ELIM_MAX_OPS) {
        return;
    }
    copies_t x = {
            .c = c,
            .o = o,
            .index = op_index_new(c),
            .derived = derived_new(c),
            .other = derived_new(c),
            .removed = slice_new(),
    };
    // each copy taken out starts the scan again where it was, a scan from the start that takes none ends: the copies
    // before it that one taken out later made removable are found then. At most 64 copies go
    int start = 0;
    bool stale = true;
    for (int taken = 0; taken < 64;) {
        if (stale) {
            op_index_build(x.index, o->ops, o->dead, o->n, false);
            x.marks = NULL;
        }
        int m = start;
        bool done = false;
        for (; m < o->n && !done; ++m) {
            if (!o->dead[m] && o->ops[m]->code == LIR_OPCODE_MEMCPY) {
                done = copy_elim_one(&x, m) || copy_into_one(&x, m) || copy_read_one(&x, m);
            }
        }
        stale = done;
        if (done) {
            taken++;
            start = m - 1;
        } else if (start > 0) {
            start = 0;
        } else {
            break;
        }
    }
    ops_store(o);

    slice_t *removed = x.removed;
    if (removed->count > 0) {
        slice_t *kept = slice_new();
        for (int i = 0; i < c->stack_aggs->count; ++i) {
            stack_agg_t *agg = c->stack_aggs->take[i];
            bool gone = false;
            for (int k = 0; k < removed->count; ++k) {
                gone = gone || removed->take[k] == agg;
            }
            if (!gone) {
                slice_push(kept, agg);
            }
        }
        c->stack_aggs = kept;
        relayout(c);
    }
}

// the scalars of c start undefined at op
static void leaf_nops(sroa_t *s, cand_t *c, lir_op_t *op, linked_t *out) {
    for (int j = 0; j < c->nleaves; ++j) {
        lir_op_t *nop = lir_op_nop_def(leaf_var(s, c, j, LIR_FLAG_OUTPUT));
        stamp(nop, op);
        linked_push(out, nop);
    }
}

// a copy of size bytes from a to b (by op) as moves of the scalars of the side that became scalars: false when
// neither did
static bool copy_leaves(sroa_t *s, lir_op_t *op, lir_indirect_addr_t *a, lir_indirect_addr_t *b, int64_t size,
                        linked_t *out) {
    cand_t *cs = live(alias_of(s, a->base));
    cand_t *cd = live(alias_of(s, b->base));
    if (!cs && !cd) {
        return false;
    }
    int64_t aoff = alias_off(s, a->base) + a->offset;
    int64_t boff = alias_off(s, b->base) + b->offset;
    if (cs == cd && aoff == boff) {
        return true; // a copy onto itself
    }
    cand_t *ref = cs ? cs : cd;
    int64_t roff = cs ? aoff : boff;
    for (int k = 0; k < ref->nleaves; ++k) {
        leaf_t *l = &ref->leaves[k];
        if (l->off < roff || l->off + l->size > roff + size) {
            continue;
        }
        int64_t rel = l->off - roff;
        lir_operand_t *src = cs ? leaf_var(s, cs, leaf_index(cs, aoff + rel), LIR_FLAG_FIRST)
                                : memory_operand(a, a->offset + rel, l->type, LIR_FLAG_FIRST);
        lir_operand_t *dst = cd ? leaf_var(s, cd, leaf_index(cd, boff + rel), LIR_FLAG_OUTPUT)
                                : memory_operand(b, b->offset + rel, l->type, LIR_FLAG_OUTPUT);
        lir_op_t *mv = lir_op_move(dst, src);
        stamp(mv, op);
        linked_push(out, mv);
    }
    return true;
}

static void sroa(closure_t *c) {
    sroa_pointers = c->fndef->is_x;
    sroa_t s = {0};
    s.c = c;
    s.m = c->module;
    s.vars_cap = c->var_count + 1;
    s.vars = calloc(s.vars_cap, sizeof(sroa_var_t));
    s.cands = slice_new();
    collect(&s);

    build_candidates(&s);

    s.pair = calloc(s.n + 1, sizeof(bool));
    for (int i = 0; i + 1 < s.n; ++i) {
        if (is_pair(&s, s.ops[i], s.ops[i + 1]) &&
            (base_alias(&s, s.ops[i]->first) || base_alias(&s, s.ops[i + 1]->output))) {
            s.pair[i] = true;
            i++;
        }
    }

    do {
        s.changed = false;
        classify(&s);
    } while (s.changed);

    int accepted = 0;
    for (int i = 0; i < s.cands->count; ++i) {
        cand_t *cd = s.cands->take[i];
        if (cd->rejected) {
            continue;
        }
        accepted++;
        for (int k = 0; k < cd->nleaves; ++k) {
            cd->leaf_idents[k] = var_unique_ident(s.m, TEMP_IDENT);
        }
    }
    if (accepted == 0) {
        return;
    }

    linked_t *out = linked_new();
    for (int i = 0; i < s.n; ++i) {
        lir_op_t *op = s.ops[i];

        if (op->code == LIR_OPCODE_FN_BEGIN) {
            linked_push(out, op);
            continue;
        }

        // the lea of an aggregate: its scalars start undefined
        stack_agg_t *agg = lea_agg(op);
        cand_t *made = agg ? live(cand_for(&s, agg)) : NULL;
        if (made && made->lea == op) {
            leaf_nops(&s, made, op, out);
            continue;
        }

        // another name of the aggregate, or of a place in it
        if (op->code == LIR_OPCODE_MOVE && op->first && op->output && op->first->assert_type == LIR_OPERAND_VAR &&
            op->output->assert_type == LIR_OPERAND_VAR && live(alias_of(&s, op->first)) &&
            alias_of(&s, op->first) == alias_of(&s, op->output)) {
            continue;
        }
        if (interior_lea(&s, op) && live(base_alias(&s, op->first))) {
            continue;
        }
        if (op->code == LIR_OPCODE_NOP && op->output && live(alias_of(&s, op->output))) {
            // a path that defines the aggregate without a value (the error path of an inlined call) must define each
            // of its scalars the same way, or they have no definition where the paths meet
            leaf_nops(&s, live(alias_of(&s, op->output)), op, out);
            continue;
        }

        // a RETURN that gives the fields of an aggregate that became scalars
        if (op->code == LIR_OPCODE_RETURN && op->exploded && live(alias_of(&s, op->first))) {
            lir_op_t *n = NEW(lir_op_t);
            *n = *op;
            n->first = NULL;
            linked_push(out, n);
            continue;
        }

        int64_t copy_size;
        if (memcpy_copy(&s, op, &copy_size)) {
            lir_indirect_addr_t from = {.base = memcpy_src(op)};
            lir_indirect_addr_t to = {.base = memcpy_dst(op)};
            if (!copy_leaves(&s, op, &from, &to, copy_size, out)) {
                linked_push(out, op);
            }
            continue;
        }

        if (s.pair[i]) {
            lir_indirect_addr_t *from = op->first->value;
            if (!copy_leaves(&s, op, from, s.ops[i + 1]->output->value, from->type.storage_size, out)) {
                linked_push(out, op);
                linked_push(out, s.ops[i + 1]);
            }
            i++;
            continue;
        }

        bool changed = false;
        lir_operand_t *first = replace_operand(&s, op->first, &changed);
        lir_operand_t *second = replace_operand(&s, op->second, &changed);
        lir_operand_t *addend = replace_operand(&s, op->addend, &changed);
        lir_operand_t *output = replace_operand(&s, op->output, &changed);
        if (!changed) {
            linked_push(out, op);
            continue;
        }
        lir_op_t *n = NEW(lir_op_t);
        *n = *op;
        n->first = first;
        n->second = second;
        n->addend = addend;
        n->output = output;
        if (n->first != op->first) set_operand_flag(n->first);
        if (n->second != op->second) set_operand_flag(n->second);
        if (n->addend != op->addend) set_operand_flag(n->addend);
        if (n->output != op->output) set_operand_flag(n->output);
        linked_push(out, n);
    }
    c->operations = out;

    // the aggregates that became scalars take no frame
    slice_t *kept = slice_new();
    for (int i = 0; i < c->stack_aggs->count; ++i) {
        stack_agg_t *agg = c->stack_aggs->take[i];
        cand_t *cd = cand_for(&s, agg);
        if (cd && !cd->rejected) {
            continue;
        }
        slice_push(kept, agg);
    }
    c->stack_aggs = kept;
    relayout(c);
}

void agg_opt(closure_t *c) {
    if (c->fndef->is_asm || c->fndef->is_naked) {
        return;
    }

    // an aggregate returned in registers goes in and out of the calls as its fields, which sroa may keep in registers
    abi_explode(c);

    const_index_fold(c);
    cleanup_clone_branches(c);
    if (c->stack_aggs->count > 0) {
        unpin_followed(c);
        alias_propagate(c);
        copy_elim(c);
    }
    if (c->stack_aggs->count > 0) {
        sroa(c);
    }
}
