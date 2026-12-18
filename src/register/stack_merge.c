#include "stack_merge.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

/**
 * Stack slot merging: aggregates (structs, arrays, ...) whose lives do not overlap share stack memory.
 *
 * lir_stack_alloc gives every aggregate its own slot and one LEA that puts the slot address in a var. Everything else
 * reaches the aggregate through that var and the vars made from it (its aliases), so the aggregate is alive while one
 * of them is. The pass runs after interval_build, so the intervals of the aliases are known, and before allocate_walk,
 * which puts the spill slots behind the new layout.
 *
 * An aggregate keeps memory of its own (pinned) when its address may be kept where the pass cannot follow it:
 * - a & or an `as anyptr` took it (linear_stack_pin), the address is good until the function returns, as in C
 * - an alias is stored in memory
 * - it has more than one LEA (the errable storage gets one at every use): a short var per access can leave the
 *   aggregate alive across a loop where no alias is
 * A call only uses its arguments while it runs: a callee keeping the address of a by-value argument after it returns
 * is the use of a dead value, as in C.
 */

typedef struct {
    stack_agg_t *agg;
    bool lea; // a LEA of it was seen
    bool pinned;
    int from;
    int to; // exclusive
    int64_t start; // it takes [start, start + size) of the aggregate area, its slot is -(start + size)
} merge_item_t;

typedef struct {
    closure_t *c;
    merge_item_t *items;
    table_t *table; // var ident -> slice_t of merge_item_t*, the aggregates the var may point into
    slice_t *vars; // lir_var_t*, one per ident in table
    bool changed;
} alias_t;

static void alias_add(alias_t *alias, lir_var_t *var, merge_item_t *item) {
    slice_t *items = table_get(alias->table, var->ident);
    if (!items) {
        items = slice_new();
        table_set(alias->table, var->ident, items);
        slice_push(alias->vars, var);
    }

    for (int i = 0; i < items->count; ++i) {
        if (items->take[i] == item) {
            return;
        }
    }

    slice_push(items, item);
    alias->changed = true;

    if (table_exist(alias->c->stack_pins, var->old)) {
        item->pinned = true;
    }
}

// the vars whose value the op reads: a var, the vars of a call or a phi, and for a lea the base and index of the
// address it computes. A var that is only the base of a load or a store gives an address the op reads or writes, not
// a value the op passes on. An ARGS operand is only in an asm body, which the pass leaves alone.
static void value_vars(lir_operand_t *operand, slice_t *out, bool address) {
    if (!operand) {
        return;
    }

    switch (operand->assert_type) {
        case LIR_OPERAND_VAR:
            slice_push(out, operand->value);
            break;
        case LIR_OPERAND_PHI_BODY:
        case LIR_OPERAND_VARS: {
            slice_t *vars = operand->value;
            for (int i = 0; i < vars->count; ++i) {
                slice_push(out, vars->take[i]);
            }
            break;
        }
        case LIR_OPERAND_INDIRECT_ADDR: {
            if (!address) {
                break;
            }
            lir_indirect_addr_t *addr = operand->value;
            if (addr->base && addr->base->assert_type == LIR_OPERAND_VAR) {
                slice_push(out, addr->base->value);
            }
            if (addr->index && addr->index->assert_type == LIR_OPERAND_VAR) {
                slice_push(out, addr->index->value);
            }
            break;
        }
        default:
            break;
    }
}

// one round over the function: the outputs of an op that reads an alias become aliases too
static void alias_round(alias_t *alias) {
    closure_t *c = alias->c;
    for (int b = 0; b < c->blocks->count; ++b) {
        basic_block_t *block = c->blocks->take[b];
        for (linked_node *node = linked_first(block->operations); node->value != NULL; node = node->succ) {
            lir_op_t *op = node->value;

            if (op->code == LIR_OPCODE_LEA && op->first->assert_type == LIR_OPERAND_STACK) {
                lir_stack_t *stack = op->first->value;
                if (stack->agg) {
                    alias_add(alias, op->output->value, &alias->items[stack->agg->id]);
                    continue;
                }
            }

            lir_operand_t *output = op->output;
            if (!output) {
                continue;
            }

            slice_t *inputs = slice_new();
            value_vars(op->first, inputs, op->code == LIR_OPCODE_LEA);
            value_vars(op->second, inputs, false);
            value_vars(op->addend, inputs, false);
            for (int i = 0; i < inputs->count; ++i) {
                slice_t *items = table_get(alias->table, ((lir_var_t *) inputs->take[i])->ident);
                for (int j = 0; items && j < items->count; ++j) {
                    merge_item_t *item = items->take[j];
                    if (output->assert_type == LIR_OPERAND_VAR) {
                        alias_add(alias, output->value, item);
                    } else if (output->assert_type == LIR_OPERAND_INDIRECT_ADDR ||
                               output->assert_type == LIR_OPERAND_STACK ||
                               output->assert_type == LIR_OPERAND_SYMBOL_VAR) {
                        item->pinned = true; // stored in memory
                    }
                }
            }
        }
    }
}

// only lir_stack_alloc makes frame slots before allocate_walk, and an aggregate is only reached through its LEAs
static void scan_slots(closure_t *c, merge_item_t *items) {
    for (int b = 0; b < c->blocks->count; ++b) {
        basic_block_t *block = c->blocks->take[b];
        for (linked_node *node = linked_first(block->operations); node->value != NULL; node = node->succ) {
            lir_op_t *op = node->value;
            slice_t *operands = extract_all_operands(op, FLAG(LIR_OPERAND_STACK));
            for (int i = 0; i < operands->count; ++i) {
                lir_operand_t *operand = operands->take[i];
                lir_stack_t *stack = operand->value;
                if (!stack->agg) {
                    assert(stack->slot >= 0 && "only lir_stack_alloc makes frame slots before allocate_walk");
                    continue;
                }

                assert(op->code == LIR_OPCODE_LEA && op->first == operand &&
                       op->output->assert_type == LIR_OPERAND_VAR && "an aggregate is reached through its LEA");
                merge_item_t *item = &items[stack->agg->id];
                item->pinned |= item->lea;
                item->lea = true;
            }
        }
    }
}

static int item_compare(const void *a, const void *b) {
    merge_item_t *x = *(merge_item_t **) a;
    merge_item_t *y = *(merge_item_t **) b;
    if (x->agg->size != y->agg->size) {
        return x->agg->size > y->agg->size ? -1 : 1;
    }
    return x->agg->id - y->agg->id;
}

// two aggregates may not share memory when their lives overlap, and pointers never share memory with plain data, a
// word the gc scans stays a word that held a pointer
static bool item_conflict(merge_item_t *x, merge_item_t *y) {
    return x->agg->has_ptr != y->agg->has_ptr || (x->from < y->to && y->from < x->to);
}

// the largest aggregates first, each at the lowest start no conflicting aggregate placed before it uses. Returns the
// size of the aggregate area.
static int64_t layout(int count, merge_item_t *items) {
    merge_item_t **order = malloc(sizeof(merge_item_t *) * count);
    for (int i = 0; i < count; ++i) {
        order[i] = &items[i];
    }
    qsort(order, count, sizeof(merge_item_t *), item_compare);

    merge_item_t **placed = malloc(sizeof(merge_item_t *) * count); // by start
    int64_t end = 0;
    for (int i = 0; i < count; ++i) {
        merge_item_t *item = order[i];
        item->start = 0;
        for (int j = 0; j < i; ++j) {
            merge_item_t *p = placed[j];
            if (!item_conflict(p, item)) {
                continue;
            }
            if (item->start + item->agg->size <= p->start) {
                break;
            }
            if (p->start + p->agg->size > item->start) {
                item->start = p->start + p->agg->size;
            }
        }
        int at = 0;
        while (at < i && placed[at]->start <= item->start) {
            at++;
        }
        memmove(&placed[at + 1], &placed[at], sizeof(merge_item_t *) * (i - at));
        placed[at] = item;

        if (item->start + item->agg->size > end) {
            end = item->start + item->agg->size;
        }
    }

    free(order);
    free(placed);
    return end;
}

void stack_merge(closure_t *c) {
    int count = c->stack_aggs->count;
    // an asm body lays out its own slots, #naked is asm too
    if (count < 2 || c->fndef->is_asm) {
        return;
    }

    merge_item_t *items = mallocz(sizeof(merge_item_t) * count);
    for (int i = 0; i < count; ++i) {
        items[i].agg = c->stack_aggs->take[i];
        items[i].from = INT_MAX;
    }

    scan_slots(c, items);

    alias_t alias = {.c = c, .items = items, .table = table_new(), .vars = slice_new()};
    do {
        alias.changed = false;
        alias_round(&alias);
    } while (alias.changed);

    // the interval of an alias covers its def, the loops it lives across, and its uses up to the op of the last one,
    // which can be no other aggregate's LEA
    for (int i = 0; i < alias.vars->count; ++i) {
        lir_var_t *var = alias.vars->take[i];
        slice_t *var_items = table_get(alias.table, var->ident);
        interval_t *interval = table_get(c->interval_table, var->ident);
        for (int j = 0; j < var_items->count; ++j) {
            merge_item_t *item = var_items->take[j];
            if (interval->first_range->from < item->from) {
                item->from = interval->first_range->from;
            }
            if (interval->last_range->to > item->to) {
                item->to = interval->last_range->to;
            }
        }
    }

    for (int i = 0; i < count; ++i) {
        if (items[i].pinned) {
            items[i].from = 0;
            items[i].to = INT_MAX;
        }
    }

    // move every aggregate to its new slot, and build the gc bits of the new frame: a word holds a pointer when it does
    // in any of the aggregates that share it
    c->stack_offset = layout(count, items);
    c->stack_gc_bits = bitmap_new(c->stack_gc_bits->size);
    for (int i = 0; i < count; ++i) {
        stack_agg_t *agg = items[i].agg;
        int64_t end = items[i].start + agg->size;
        ((lir_stack_t *) agg->operand->value)->slot = -end;

        rtype_t rtype = *(rtype_t *) ct_list_value(ct_rtype_list, ct_rtype_index(type_hash(agg->type)));
        uint8_t *malloc_gc_bits = CTDATA(rtype.malloc_gc_bits_offset);
        uint64_t bit_index_count = agg->type.storage_size / POINTER_SIZE;
        for (int j = 0; j < bit_index_count; ++j) {
            if (bitmap_test(malloc_gc_bits, j)) {
                bitmap_grow_set(c->stack_gc_bits, (end - 1) / POINTER_SIZE - j, true);
            }
        }
    }

    free(items);
}
