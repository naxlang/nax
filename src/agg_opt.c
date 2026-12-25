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
    closure_t *c;
    module_t *m;
    lir_op_t **ops;
    int n;
    table_t *occ; // var ident -> operands that name it
    table_t *defs; // var ident -> ops that define it
    table_t *alias; // var ident -> cand_t*, the aggregate the var points to
    table_t *alias_off; // var ident -> intptr_t, where in that aggregate it points (LEA [a + k] -> var)
    table_t *interior; // var ident -> var ident: an alias made by such a LEA, or a copy of one
    slice_t *cands;
    table_t *by_agg; // agg id -> cand_t*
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
static bool sroa_pointers = false;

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
           type_kind_trans_alloc(a.map_imm_kind) == type_kind_trans_alloc(b.map_imm_kind);
}

static cand_t *alias_of(sroa_t *s, lir_operand_t *o) {
    if (!o || o->assert_type != LIR_OPERAND_VAR) {
        return NULL;
    }
    return table_get(s->alias, ((lir_var_t *) o->value)->ident);
}

// the offset in its aggregate the var o points to
static int64_t alias_off(sroa_t *s, lir_operand_t *o) {
    if (!o || o->assert_type != LIR_OPERAND_VAR) {
        return 0;
    }
    return (int64_t) (intptr_t) table_get(s->alias_off, ((lir_var_t *) o->value)->ident);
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
            char *ident = ((lir_var_t *) o->value)->ident;
            table_incr(s->occ, ident);
            if (output) table_incr(s->defs, ident);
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
    lir_var_t *t = ld->output->value;
    if (!str_equal(t->ident, ((lir_var_t *) st->first->value)->ident) || table_count(s->occ, t->ident) != 2 ||
        table_count(s->defs, t->ident) != 1) {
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
    s->n = s->c->operations->count;
    s->ops = calloc(s->n + 1, sizeof(lir_op_t *));
    int i = 0;
    LINKED_FOR(s->c->operations) {
        s->ops[i++] = LINKED_VALUE();
    }
    s->n = i;

    for (int k = 0; k < s->n; ++k) {
        lir_op_t *op = s->ops[k];
        // FN_BEGIN defines the params: a param assigned again has two defs
        if (op->code == LIR_OPCODE_FN_BEGIN) {
            slice_t *params = op->output && op->output->assert_type == LIR_OPERAND_PARAMS ? op->output->value : NULL;
            for (int i = 0; params && i < params->count; ++i) {
                table_incr(s->defs, ((lir_var_t *) params->take[i])->ident);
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
    char key[32];
    snprintf(key, sizeof(key), "%d", agg->id);
    return table_get(s->by_agg, key);
}

static void build_candidates(sroa_t *s) {
    stack_agg_t *errable_agg = NULL;
    if (s->c->errable_storage && s->c->errable_storage->assert_type == LIR_OPERAND_STACK) {
        errable_agg = ((lir_stack_t *) s->c->errable_storage->value)->agg;
    }

    for (int i = 0; i < s->n; ++i) {
        lir_op_t *op = s->ops[i];
        if (op->code != LIR_OPCODE_LEA || !op->first || op->first->assert_type != LIR_OPERAND_STACK ||
            !op->output || op->output->assert_type != LIR_OPERAND_VAR) {
            continue;
        }
        stack_agg_t *agg = ((lir_stack_t *) op->first->value)->agg;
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
        char key[32];
        snprintf(key, sizeof(key), "%d", agg->id);
        table_set(s->by_agg, key, c);
        slice_push(s->cands, c);

        if (agg == errable_agg) {
            c->rejected = true; // errable storage
        } else if (!flatten(agg->type, 0, c)) {
            c->rejected = true; // layout
        } else if (c->nleaves == 0) {
            c->rejected = true; // no scalar
        }
        if (table_count(s->defs, var->ident) != 1) {
            reject(s, c); // var defined twice
        }
        if (table_exist(s->c->stack_pins, var->old)) {
            reject(s, c); // address taken
        }
        table_set(s->alias, var->ident, c);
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
            cand_t *had = table_get(s->alias, to->ident);
            if (had) {
                if (had != from) {
                    reject(s, had); // two aggregates in one var
                    reject(s, from); // two aggregates in one var
                }
                continue;
            }
            table_set(s->alias, to->ident, from);
            table_set(s->alias_off, to->ident, (void *) (intptr_t) off);
            if (interior || (op->first->assert_type == LIR_OPERAND_VAR &&
                             table_exist(s->interior, ((lir_var_t *) op->first->value)->ident))) {
                table_set(s->interior, to->ident, to->ident);
            }
            grew = true;
            if (table_count(s->defs, to->ident) != 1) {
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
                       !table_exist(s->interior, ((lir_var_t *) o->value)->ident)) {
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
    lir_operand_t *v = lir_operand_copy(lir_var_operand(s->m, c->leaf_idents[index]));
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
static table_t *def_counts(ops_t *o, bool nop) {
    table_t *defs = table_new();
    for (int i = 0; i < o->n; ++i) {
        if (o->dead[i]) {
            continue;
        }
        lir_op_t *op = o->ops[i];
        if (op->code == LIR_OPCODE_FN_BEGIN && op->output && op->output->assert_type == LIR_OPERAND_PARAMS) {
            slice_t *params = op->output->value;
            for (int k = 0; k < params->count; ++k) {
                table_incr(defs, ((lir_var_t *) params->take[k])->ident);
            }
        } else if ((nop || op->code != LIR_OPCODE_NOP) && op->output && op->output->assert_type == LIR_OPERAND_VAR) {
            table_incr(defs, ((lir_var_t *) op->output->value)->ident);
        }
    }
    return defs;
}

// the integer value of o: an immediate, or a var in consts
static bool const_int(table_t *consts, lir_operand_t *o, int64_t *out) {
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
        lir_var_t *v = o->value;
        if (!table_exist(consts, v->ident)) {
            return false;
        }
        *out = *(int64_t *) table_get(consts, v->ident);
        return true;
    }
    return false;
}

static void const_index_operand(table_t *consts, lir_operand_t *o, bool *changed) {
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
    table_t *defs = def_counts(o, true);

    // a var one move of an immediate, or one zero extension of such a var, makes
    table_t *consts = table_new();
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
            if (table_exist(consts, v->ident) || table_count(defs, v->ident) != 1 ||
                table_exist(c->stack_pins, v->old) || !is_integer(v->type.kind)) {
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
            table_set(consts, v->ident, slot);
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

static stack_agg_t *lea_agg(lir_op_t *op);

// the pinned aggregate the var reaches, or NULL
static char *pin_root(table_t *alias, lir_operand_t *o) {
    if (!o || o->assert_type != LIR_OPERAND_VAR) {
        return NULL;
    }
    return table_get(alias, ((lir_var_t *) o->value)->ident);
}

// marks the roots a use of o lets go: anything but the base of an access, the args of a MEMCPY, a NOP and a def
static void pin_uses(table_t *alias, table_t *escaped, lir_op_t *op, lir_operand_t *o, bool output) {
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
                char *root = table_get(alias, ((lir_var_t *) vars->take[i])->ident);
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
    table_t *alias = table_new(); // var ident -> old ident of the pinned aggregate it points into
    for (int i = 0; i < o->n; ++i) {
        lir_op_t *op = o->ops[i];
        if (lea_agg(op)) {
            lir_var_t *v = op->output->value;
            if (table_exist(c->stack_pins, v->old)) {
                table_set(alias, v->ident, v->old);
            }
        }
    }
    if (alias->count == 0) {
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
            char *had = table_get(alias, x->ident);
            if (!had) {
                table_set(alias, x->ident, root);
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

// renames every var the live ops name that rename has: ident -> the var it becomes
static void rename_ops(ops_t *o, table_t *rename) {
    slice_t *vars = slice_new();
    for (int i = 0; i < o->n; ++i) {
        if (o->dead[i]) {
            continue;
        }
        lir_op_t *op = o->ops[i];
        lir_operand_vars(op->first, vars);
        lir_operand_vars(op->second, vars);
        lir_operand_vars(op->addend, vars);
        lir_operand_vars(op->output, vars);
    }
    for (int i = 0; i < vars->count; ++i) {
        lir_var_t *v = vars->take[i];
        lir_var_t *to = table_get(rename, v->ident);
        if (to) {
            v->ident = to->ident;
            v->old = to->old;
        }
    }
    slice_free(vars);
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
    table_t *defs = def_counts(o, false);

    table_t *rename = table_new();
    for (int i = 0; i < o->n; ++i) {
        lir_op_t *op = o->ops[i];
        if (op->code != LIR_OPCODE_MOVE || !ind_var(op->first) || !ind_var(op->output)) {
            continue;
        }
        lir_var_t *b = op->first->value;
        lir_var_t *a = op->output->value;
        if (table_count(defs, a->ident) != 1 || table_count(defs, b->ident) != 1 ||
            table_exist(c->stack_pins, a->old) || table_exist(c->stack_pins, b->old) ||
            a->type.storage_size != b->type.storage_size || a->type.kind != b->type.kind) {
            continue;
        }
        lir_var_t *root = table_get(rename, b->ident);
        table_set(rename, a->ident, root ? root : b);
        o->dead[i] = true;
        o->changed = true;
    }
    if (o->changed) {
        rename_ops(o, rename);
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

static int operand_use(lir_op_t *op, lir_operand_t *o, char *ident) {
    if (!o) {
        return USE_NONE;
    }
    switch (o->assert_type) {
        case LIR_OPERAND_VAR:
            if (!str_equal(((lir_var_t *) o->value)->ident, ident)) {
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
            int use = USE_NONE;
            if (addr->base && addr->base->assert_type == LIR_OPERAND_VAR &&
                str_equal(((lir_var_t *) addr->base->value)->ident, ident)) {
                use |= USE_BASE;
            }
            if (addr->index && addr->index->assert_type == LIR_OPERAND_VAR &&
                str_equal(((lir_var_t *) addr->index->value)->ident, ident)) {
                use |= USE_OTHER;
            }
            return use;
        }
        case LIR_OPERAND_ARGS: {
            slice_t *args = o->value;
            int use = USE_NONE;
            for (int i = 0; i < args->count; ++i) {
                int arg_use = operand_use(op, args->take[i], ident);
                // the addresses of a MEMCPY are its args
                use |= op->code == LIR_OPCODE_MEMCPY ? arg_use : (arg_use != USE_NONE ? USE_OTHER : USE_NONE);
            }
            return use;
        }
        default:
            return USE_NONE;
    }
}

static int op_use(lir_op_t *op, char *ident) {
    return operand_use(op, op->first, ident) | operand_use(op, op->second, ident) |
           operand_use(op, op->addend, ident) | operand_use(op, op->output, ident);
}

static stack_agg_t *lea_agg(lir_op_t *op) {
    if (op->code != LIR_OPCODE_LEA || !op->first || op->first->assert_type != LIR_OPERAND_STACK ||
        !op->output || op->output->assert_type != LIR_OPERAND_VAR) {
        return NULL;
    }
    return ((lir_stack_t *) op->first->value)->agg;
}

bool agg_derived_offset(table_t *derived, lir_operand_t *o, int64_t *offset) {
    if (!o || o->assert_type != LIR_OPERAND_VAR) {
        return false;
    }
    char *ident = ((lir_var_t *) o->value)->ident;
    if (!table_exist(derived, ident)) {
        return false;
    }
    *offset = (int64_t) (intptr_t) table_get(derived, ident) - 1;
    return true;
}

// the use the op makes of the vars in derived, as operand_use does for one var. A LEA or MOVE that makes a var of
// derived from one is a use as an address (USE_BASE), the var it makes is defined (USE_LEA_DEF)
static int derived_operand_use(lir_op_t *op, lir_operand_t *o, table_t *derived) {
    if (!o) {
        return USE_NONE;
    }
    int64_t offset;
    switch (o->assert_type) {
        case LIR_OPERAND_VAR:
            if (!agg_derived_offset(derived, o, &offset)) {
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
            if (op->code == LIR_OPCODE_MOVE && o == op->first && agg_derived_offset(derived, op->output, &offset)) {
                return USE_BASE;
            }
            return USE_OTHER;
        case LIR_OPERAND_INDIRECT_ADDR: {
            lir_indirect_addr_t *addr = o->value;
            int use = USE_NONE;
            if (agg_derived_offset(derived, addr->base, &offset)) {
                // LEA [d + i * s] -> x: derived_vars does not follow x, its address goes anywhere
                use |= op->code == LIR_OPCODE_LEA && o == op->first && addr->index ? USE_OTHER : USE_BASE;
            }
            if (agg_derived_offset(derived, addr->index, &offset)) {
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
                lir_operand_t v = {.assert_type = LIR_OPERAND_VAR, .value = vars->take[i]};
                if (agg_derived_offset(derived, &v, &offset)) {
                    return USE_OTHER;
                }
            }
            return USE_NONE;
        }
        default:
            return USE_NONE;
    }
}

static int derived_use(lir_op_t *op, table_t *derived) {
    return derived_operand_use(op, op->first, derived) | derived_operand_use(op, op->second, derived) |
           derived_operand_use(op, op->addend, derived) | derived_operand_use(op, op->output, derived);
}

/**
 * The vars that point into the aggregate var `root` names: root itself at 0, and the vars a LEA [d + off] or a MOVE d
 * makes from one of them, at their offset. Each has one def, else it may point elsewhere too, and no pin (a & of a
 * field, linear_stack_pin), else its address goes anywhere: NULL then.
 */
static table_t *derived_vars(ops_t *o, lir_var_t *root, table_t *defs) {
    table_t *derived = table_new();
    table_set(derived, root->ident, (void *) (intptr_t) 1);
    bool grew;
    do {
        grew = false;
        for (int i = 0; i < o->n; ++i) {
            lir_op_t *op = o->ops[i];
            if (o->dead[i] || (op->code != LIR_OPCODE_LEA && op->code != LIR_OPCODE_MOVE) || !op->output ||
                op->output->assert_type != LIR_OPERAND_VAR) {
                continue;
            }
            int64_t offset;
            if (op->code == LIR_OPCODE_MOVE) {
                if (!agg_derived_offset(derived, op->first, &offset)) {
                    continue;
                }
            } else {
                if (op->first->assert_type != LIR_OPERAND_INDIRECT_ADDR) {
                    continue;
                }
                lir_indirect_addr_t *addr = op->first->value;
                if (addr->index || !agg_derived_offset(derived, addr->base, &offset)) {
                    continue;
                }
                offset += addr->offset;
            }
            lir_var_t *x = op->output->value;
            if (table_exist(derived, x->ident)) {
                continue;
            }
            if (table_count(defs, x->ident) != 1 || offset < 0 || table_exist(o->c->stack_pins, x->old)) {
                return NULL;
            }
            table_set(derived, x->ident, (void *) (intptr_t) (offset + 1));
            grew = true;
        }
    } while (grew);
    return derived;
}

// marks the bytes of the aggregate a write through a var of derived covers
static void covered_bytes(lir_op_t *op, table_t *derived, int64_t agg_size, bool *bytes) {
    int64_t base;
    int64_t from = 0;
    int64_t size = 0;
    if (op->code == LIR_OPCODE_MEMCPY) {
        if (!agg_derived_offset(derived, memcpy_dst(op), &base) || !op->addend ||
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
        if (addr->index || !agg_derived_offset(derived, addr->base, &base)) {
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

// op passes the aggregate ident names to a call by value, and uses it no other way: the callee has it for the call only
static bool byvalue_arg_use(lir_op_t *op, char *ident) {
    if (op->code != LIR_OPCODE_CALL || !op->second || op->second->assert_type != LIR_OPERAND_ARGS) {
        return false;
    }
    if (operand_use(op, op->first, ident) != USE_NONE || operand_use(op, op->output, ident) != USE_NONE) {
        return false;
    }
    slice_t *args = op->second->value;
    bool seen = false;
    for (int i = 0; i < args->count; ++i) {
        lir_operand_t *a = args->take[i];
        if (a->assert_type == LIR_OPERAND_VAR) {
            lir_var_t *v = a->value;
            if (str_equal(v->ident, ident)) {
                if (v->type.kind != TYPE_STRUCT && v->type.kind != TYPE_ARR) {
                    return false;
                }
                seen = true;
            }
        } else if (operand_use(op, a, ident) != USE_NONE) {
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

/**
 * `MEMCPY dst, src, N` between two stack aggregates of the function: when nothing of src is used after the copy and
 * nothing of dst before it, they can be one aggregate.
 *
 *   - src: every use sits between its first write and the copy, which is a straight line that writes all of it, so it
 *     is dead when that line is entered again (a loop) and nothing else can observe it; the address goes nowhere
 *   - dst: every use is after the copy; its address may go anywhere, unless the copy is in a loop (a pointer taken in
 *     a former round would see src while it is being written)
 */
static bool copy_elim_one(ops_t *o, int m, bool *marks, table_t *lea_pos, table_t *defs, slice_t *removed_aggs) {
    lir_op_t *cp = o->ops[m];
    int64_t size;
    if (!memcpy_vars(cp, &size)) {
        return false;
    }
    lir_var_t *dst = memcpy_dst(cp)->value;
    lir_var_t *src = memcpy_src(cp)->value;
    if (str_equal(dst->ident, src->ident) || !table_exist(lea_pos, dst->ident) || !table_exist(lea_pos, src->ident) ||
        table_exist(o->c->stack_pins, src->old) || size > 4096) {
        return false;
    }

    int dst_lea = (int) (intptr_t) table_get(lea_pos, dst->ident) - 1;
    int src_lea = (int) (intptr_t) table_get(lea_pos, src->ident) - 1;
    stack_agg_t *dst_agg = lea_agg(o->ops[dst_lea]);
    stack_agg_t *src_agg = lea_agg(o->ops[src_lea]);
    if (!dst_agg || !src_agg || dst_agg->type.storage_size != size || src_agg->type.storage_size != size ||
        type_hash(dst_agg->type) != type_hash(src_agg->type) ||
        o->ops[dst_lea]->first == o->c->errable_storage || o->ops[src_lea]->first == o->c->errable_storage) {
        return false;
    }

    // src and the vars that point into it (LEA [src + off], MOVE src): every use of one is in the window
    table_t *derived = derived_vars(o, src, defs);
    if (!derived) {
        return false;
    }
    int first = -1;
    for (int i = 0; i < o->n; ++i) {
        if (o->dead[i] || i == src_lea) {
            continue;
        }
        int use = derived_use(o->ops[i], derived);
        if (use == USE_NONE || use == USE_LEA_DEF) {
            continue;
        }
        if (i > m || (use & USE_OTHER)) {
            return false;
        }
        if (first < 0) {
            first = i; // the copy itself reads src: there is one
        }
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
    table_t *dst_derived = derived_vars(o, dst, defs);
    if (!dst_derived) {
        return false;
    }
    for (int i = 0; i < o->n; ++i) {
        if (o->dead[i] || i == dst_lea || i == m) {
            continue;
        }
        int use = derived_use(o->ops[i], dst_derived);
        if (use == USE_NONE || use == USE_LEA_DEF) {
            continue;
        }
        if (i < m || (marks[m] && (use & USE_OTHER) && !byvalue_arg_use(o->ops[i], dst->ident))) {
            return false;
        }
    }

    // the uses of dst become uses of src, which the LEA of src need not dominate (it may sit in a branch and they in
    // another block). The LEA is only the address of a stack slot: moved to the entry, it dominates every use
    int last_dst = m;
    for (int i = m + 1; i < o->n; ++i) {
        if (!o->dead[i] && op_use(o->ops[i], dst->ident) != USE_NONE) {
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
    if (!straight) {
        // the entry: after FN_BEGIN, which defines the params the LEA must not come before
        int entry = 0;
        while (o->ops[entry]->code != LIR_OPCODE_FN_BEGIN) {
            entry++;
        }
        if (entry < src_lea) {
            hoist_ops(o, entry + 1, &src_lea, 1);
            if (dst_lea > entry && dst_lea < src_lea) {
                dst_lea++;
            }
            if (m > entry && m < src_lea) {
                m++;
            }
        }
    }

    // the address of dst may be kept from the copy on (a &, see linear_stack_pin): the one aggregate keeps it
    if (table_exist(o->c->stack_pins, dst->old)) {
        table_set(o->c->stack_pins, src->old, src);
    }

    table_t *rename = table_new();
    table_set(rename, dst->ident, src);
    o->dead[m] = true;
    o->dead[dst_lea] = true;
    o->changed = true;
    rename_ops(o, rename);
    slice_push(removed_aggs, dst_agg);
    return true;
}

// the op whose output is the var ident names, when exactly one op makes it
static lir_op_t *single_def(ops_t *o, table_t *defs, char *ident) {
    if (table_count(defs, ident) != 1) {
        return NULL;
    }
    for (int i = 0; i < o->n; ++i) {
        lir_op_t *op = o->ops[i];
        if (!o->dead[i] && op->code != LIR_OPCODE_NOP && op->output && op->output->assert_type == LIR_OPERAND_VAR &&
            str_equal(((lir_var_t *) op->output->value)->ident, ident)) {
            return op;
        }
    }
    return NULL;
}

// a and b, vars, hold one address: one var, or LEA [base + k] of one base that nothing makes twice
static bool same_address(ops_t *o, table_t *defs, lir_operand_t *a, lir_operand_t *b) {
    if (a->assert_type != LIR_OPERAND_VAR || b->assert_type != LIR_OPERAND_VAR) {
        return false;
    }
    char *ai = ((lir_var_t *) a->value)->ident;
    char *bi = ((lir_var_t *) b->value)->ident;
    if (str_equal(ai, bi)) {
        return table_count(defs, ai) <= 1;
    }
    lir_op_t *da = single_def(o, defs, ai);
    lir_op_t *db = single_def(o, defs, bi);
    if (!da || !db || da->code != LIR_OPCODE_LEA || db->code != LIR_OPCODE_LEA ||
        da->first->assert_type != LIR_OPERAND_INDIRECT_ADDR || db->first->assert_type != LIR_OPERAND_INDIRECT_ADDR) {
        return false;
    }
    lir_indirect_addr_t *x = da->first->value;
    lir_indirect_addr_t *y = db->first->value;
    if (x->index || y->index || x->offset != y->offset || !x->base || !y->base ||
        x->base->assert_type != LIR_OPERAND_VAR || y->base->assert_type != LIR_OPERAND_VAR) {
        return false;
    }
    char *base = ((lir_var_t *) x->base->value)->ident;
    return str_equal(base, ((lir_var_t *) y->base->value)->ident) && table_count(defs, base) <= 1;
}

// the LEA of the stack slot v points into, and the offset into it: v is that LEA's var, or a MOVE d or LEA [d + k] of
// such a d
static lir_op_t *root_lea_offset(ops_t *o, table_t *defs, lir_operand_t *v, int64_t *offset) {
    int64_t at = 0;
    for (int depth = 0; depth < 16; ++depth) {
        if (!v || v->assert_type != LIR_OPERAND_VAR) {
            return NULL;
        }
        lir_op_t *def = single_def(o, defs, ((lir_var_t *) v->value)->ident);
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
static lir_op_t *root_lea(ops_t *o, table_t *defs, lir_operand_t *v) {
    int64_t offset;
    return root_lea_offset(o, defs, v, &offset);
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
static bool address_apart(ops_t *o, table_t *defs, table_t *derived, lir_operand_t *base, int64_t offset,
                          int64_t size, into_t *into) {
    int64_t at;
    if (agg_derived_offset(derived, base, &at)) {
        return true;
    }
    lir_op_t *lea = root_lea_offset(o, defs, base, &at);
    if (!lea) {
        return into->hidden;
    }
    if (((lir_stack_t *) lea->first->value)->slot != into->region->slot) {
        return true;
    }
    at += offset;
    return size > 0 && (at + size <= into->from || at >= into->from + into->size);
}

static bool memory_apart(ops_t *o, table_t *defs, table_t *derived, lir_op_t *op, lir_operand_t *x, into_t *into) {
    if (!x) {
        return true;
    }
    if (x->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
        lir_indirect_addr_t *addr = x->value;
        return !addr->index &&
               address_apart(o, defs, derived, addr->base, addr->offset, addr->type.storage_size, into);
    }
    if (x->assert_type == LIR_OPERAND_ARGS) {
        slice_t *args = x->value;
        int64_t n = op->code == LIR_OPCODE_MEMCPY && op->addend && op->addend->assert_type == LIR_OPERAND_IMM
                            ? ((lir_imm_t *) op->addend->value)->int_value
                            : -1;
        for (int i = 0; i < args->count; ++i) {
            lir_operand_t *arg = args->take[i];
            if (op->code == LIR_OPCODE_MEMCPY && i < 2) {
                if (!address_apart(o, defs, derived, arg, 0, n, into)) {
                    return false;
                }
            } else if (!memory_apart(o, defs, derived, op, arg, into)) {
                return false;
            }
        }
    }
    return true;
}

// a read of t's bytes by op (a load through it, or a MEMCPY from it); a LEA [t + k] reads none
static bool reads_derived(lir_op_t *op, table_t *derived) {
    int64_t offset;
    if (op->code == LIR_OPCODE_LEA) {
        return false;
    }
    if (op->code == LIR_OPCODE_MEMCPY) {
        return agg_derived_offset(derived, memcpy_src(op), &offset);
    }
    lir_operand_t *ins[] = {op->first, op->second, op->addend};
    for (int k = 0; k < 3; ++k) {
        lir_operand_t *x = ins[k];
        if (x && x->assert_type == LIR_OPERAND_INDIRECT_ADDR &&
            agg_derived_offset(derived, ((lir_indirect_addr_t *) x->value)->base, &offset)) {
            return true;
        }
    }
    return false;
}

static int def_index(ops_t *o, table_t *defs, lir_operand_t *v) {
    if (v->assert_type != LIR_OPERAND_VAR) {
        return -1;
    }
    lir_op_t *def = single_def(o, defs, ((lir_var_t *) v->value)->ident);
    for (int i = 0; def && i < o->n; ++i) {
        if (o->ops[i] == def) {
            return i;
        }
    }
    return -1;
}

// the address of the slot lea makes goes only to accesses of this function, to copies and to its return
static bool region_hidden(ops_t *o, table_t *defs, lir_op_t *lea) {
    lir_var_t *root = lea->output->value;
    if (table_exist(o->c->stack_pins, root->old)) {
        return false;
    }
    table_t *derived = derived_vars(o, root, defs);
    if (!derived) {
        return false;
    }
    for (int i = 0; i < o->n; ++i) {
        if (o->dead[i]) {
            continue;
        }
        lir_op_t *op = o->ops[i];
        if (!(derived_use(op, derived) & USE_OTHER)) {
            continue;
        }
        int64_t at;
        if (op->code == LIR_OPCODE_RETURN && agg_derived_offset(derived, op->first, &at) && at == 0 &&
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
static bool address_chain(ops_t *o, table_t *defs, lir_operand_t *v, int a, int b, int *hoist, int *hoists) {
    int found[16];
    int n = 0;
    for (int depth = 0; depth < 16; ++depth) {
        int i = def_index(o, defs, v);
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
static bool copy_into_one(ops_t *o, int b, table_t *lea_pos, table_t *defs, slice_t *removed_aggs) {
    lir_op_t *cp = o->ops[b];
    int64_t size;
    if (!memcpy_vars(cp, &size)) {
        return false;
    }
    lir_var_t *t = memcpy_src(cp)->value;
    lir_operand_t *to = memcpy_dst(cp);
    if (!table_exist(lea_pos, t->ident) || table_exist(o->c->stack_pins, t->old) || size > 4096) {
        return false;
    }
    int t_lea = (int) (intptr_t) table_get(lea_pos, t->ident) - 1;
    stack_agg_t *agg = lea_agg(o->ops[t_lea]);
    if (!agg || agg->type.storage_size != size || o->ops[t_lea]->first == o->c->errable_storage) {
        return false;
    }
    table_t *derived = derived_vars(o, t, defs);
    if (!derived) {
        return false;
    }
    int64_t offset;
    if (agg_derived_offset(derived, to, &offset)) {
        return false;
    }
    into_t into = {.size = size};
    lir_op_t *region_lea = root_lea_offset(o, defs, to, &into.from);
    into.region = region_lea ? region_lea->first->value : NULL;
    lir_stack_t *region = into.region;
    if (!region || ((lir_stack_t *) o->ops[t_lea]->first->value)->slot == region->slot) {
        return false;
    }
    into.hidden = region_hidden(o, defs, region_lea);

    // t and what points into it: used only up to the copy, and only as an address of memory
    int a = -1;
    for (int i = 0; i < o->n; ++i) {
        if (o->dead[i] || i == t_lea) {
            continue;
        }
        int use = derived_use(o->ops[i], derived);
        if (use == USE_NONE) {
            continue;
        }
        if (i > b || (use & USE_OTHER)) {
            return false;
        }
        if (a < 0) {
            a = i; // the copy itself reads t: there is one
        }
    }
    if (a == b) {
        return false;
    }
    // the address of R, made after t is first written (the literal of `return T{.., f: t, ..}` is laid out at the
    // return), goes up before that: what makes it is only addresses of slots
    int hoist[16];
    int hoists = 0;
    int to_def = def_index(o, defs, to);
    if (to_def < 0) {
        return false;
    }
    if (to_def >= a && !address_chain(o, defs, to, a, b, hoist, &hoists)) {
        return false;
    }

    lir_op_t *first = o->ops[a];
    bool round = first->code == LIR_OPCODE_MEMCPY && first->addend && first->addend->assert_type == LIR_OPERAND_IMM &&
                 ((lir_imm_t *) first->addend->value)->int_value == size &&
                 agg_derived_offset(derived, memcpy_dst(first), &offset) && offset == 0 &&
                 !agg_derived_offset(derived, memcpy_src(first), &offset) &&
                 same_address(o, defs, memcpy_src(first), to);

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
        if ((op->code != LIR_OPCODE_LEA && !memory_apart(o, defs, derived, op, op->first, &into)) ||
            !memory_apart(o, defs, derived, op, op->second, &into) ||
            !memory_apart(o, defs, derived, op, op->addend, &into) ||
            !memory_apart(o, defs, derived, op, op->output, &into)) {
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

    if (hoists > 0) {
        hoist_ops(o, a, hoist, hoists);
        a += hoists;
    }
    table_t *rename = table_new();
    table_set(rename, t->ident, to->value);
    if (round) {
        o->dead[a] = true;
    }
    o->dead[b] = true;
    o->dead[t_lea] = true;
    o->changed = true;
    rename_ops(o, rename);
    slice_push(removed_aggs, agg);
    return true;
}
// a write through o, an address of memory, cannot reach what src points to: o points into a slot of this function
// whose address goes nowhere (no pin), and src does not point into that slot
static bool write_apart(ops_t *o, table_t *defs, lir_operand_t *base, lir_op_t *src_root) {
    lir_op_t *lea = root_lea(o, defs, base);
    if (!lea || table_exist(o->c->stack_pins, ((lir_var_t *) lea->output->value)->old)) {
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
static bool copy_read_one(ops_t *o, int m, table_t *lea_pos, table_t *defs, slice_t *removed_aggs) {
    lir_op_t *cp = o->ops[m];
    int64_t size;
    if (!memcpy_vars(cp, &size)) {
        return false;
    }
    lir_var_t *t = memcpy_dst(cp)->value;
    lir_operand_t *from = memcpy_src(cp);
    if (!table_exist(lea_pos, t->ident) || table_exist(o->c->stack_pins, t->old)) {
        return false;
    }
    char *from_ident = ((lir_var_t *) from->value)->ident;
    if (str_equal(from_ident, t->ident) || table_count(defs, from_ident) > 1) {
        return false;
    }
    int t_lea = (int) (intptr_t) table_get(lea_pos, t->ident) - 1;
    stack_agg_t *agg = lea_agg(o->ops[t_lea]);
    if (!agg || agg->type.storage_size != size || o->ops[t_lea]->first == o->c->errable_storage) {
        return false;
    }
    table_t *derived = derived_vars(o, t, defs);
    if (!derived) {
        return false;
    }
    int64_t offset;
    if (agg_derived_offset(derived, from, &offset)) {
        return false;
    }
    // t: written by the copy only, read after it, the address going nowhere else
    int first = -1;
    int last = -1;
    for (int i = 0; i < o->n; ++i) {
        if (o->dead[i] || i == t_lea || i == m) {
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
                writes = agg_derived_offset(derived, memcpy_dst(op), &offset);
            } else if (op->output && op->output->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
                writes = agg_derived_offset(derived, ((lir_indirect_addr_t *) op->output->value)->base, &offset);
            }
            if (writes) {
                return false;
            }
        }
        if (first < 0) {
            first = i;
        }
        last = i;
    }
    if (last < 0) {
        return false;
    }
    int from_def = def_index(o, defs, from);
    if (from_def >= 0 && from_def >= first) {
        return false;
    }
    if (from_def < 0 && table_count(defs, from_ident) != 0) {
        return false;
    }
    lir_op_t *src_root = root_lea(o, defs, from);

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
            if (op->code != LIR_OPCODE_LABEL) {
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
            if (!write_apart(o, defs, memcpy_dst(op), src_root)) {
                return false;
            }
        } else if (op->output && op->output->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
            lir_indirect_addr_t *addr = op->output->value;
            if (addr->index || !write_apart(o, defs, addr->base, src_root)) {
                return false;
            }
        }
    }

    table_t *rename = table_new();
    table_set(rename, t->ident, from->value);
    o->dead[m] = true;
    o->dead[t_lea] = true;
    o->changed = true;
    rename_ops(o, rename);
    slice_push(removed_aggs, agg);
    return true;
}

static void copy_elim(closure_t *c) {
    ops_t *o = ops_load(c);
    if (o->n > COPY_ELIM_MAX_OPS) {
        return;
    }
    slice_t *removed = slice_new();
    // each copy taken out starts the scan again where it was, a scan from the start that takes none ends: the copies
    // before it that one taken out later made removable are found then. At most 64 copies go
    int start = 0;
    for (int taken = 0; taken < 64;) {
        table_t *lea_pos = table_new();
        table_t *defs = def_counts(o, false);
        for (int i = 0; i < o->n; ++i) {
            if (o->dead[i] || !lea_agg(o->ops[i])) {
                continue;
            }
            char *ident = ((lir_var_t *) o->ops[i]->output->value)->ident;
            if (table_count(defs, ident) == 1) {
                table_set(lea_pos, ident, (void *) (intptr_t) (i + 1));
            }
        }

        bool *marks = lir_loop_spans(o->ops, o->dead, o->n);
        int m = start;
        bool done = false;
        for (; m < o->n && !done; ++m) {
            if (!o->dead[m] && o->ops[m]->code == LIR_OPCODE_MEMCPY) {
                done = copy_elim_one(o, m, marks, lea_pos, defs, removed) ||
                       copy_into_one(o, m, lea_pos, defs, removed) || copy_read_one(o, m, lea_pos, defs, removed);
            }
        }
        free(marks);
        table_free(lea_pos);
        table_free(defs);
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
        lir_op_t *nop = lir_op_nop_def(lir_var_operand(s->m, c->leaf_idents[j]));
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
    s.occ = table_new();
    s.defs = table_new();
    s.alias = table_new();
    s.alias_off = table_new();
    s.interior = table_new();
    s.by_agg = table_new();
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
            char *ident = var_unique_ident(s.m, TEMP_IDENT);
            symbol_table_set_var(ident, cd->leaves[k].type, s.m);
            cd->leaf_idents[k] = ident;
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
        bool handled = false;
        for (int k = 0; k < s.cands->count && !handled; ++k) {
            cand_t *cd = s.cands->take[k];
            if (cd->rejected || cd->lea != op) {
                continue;
            }
            leaf_nops(&s, cd, op, out);
            handled = true;
        }
        if (handled) {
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
        lir_op_t *n = NEW(lir_op_t);
        *n = *op;
        n->first = replace_operand(&s, op->first, &changed);
        n->second = replace_operand(&s, op->second, &changed);
        n->addend = replace_operand(&s, op->addend, &changed);
        n->output = replace_operand(&s, op->output, &changed);
        if (!changed) {
            linked_push(out, op);
            continue;
        }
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
