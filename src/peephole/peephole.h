#ifndef NAX_SRC_PEEPHOLE_PEEPHOLE_H_
#define NAX_SRC_PEEPHOLE_PEEPHOLE_H_

#include "src/lir.h"

// 公共窥孔优化函数

// add delta to the count of key, in place once the table has the key: table_set copies the key on every call
static inline void peephole_add_count(table_t *counts, char *key, intptr_t delta) {
    if (counts->count > 0) {
        table_entry *entry = table_find_entry(counts->entries, counts->capacity, key);
        if (entry->key) {
            entry->value = (void *) ((intptr_t) entry->value + delta);
            return;
        }
    }
    table_set(counts, key, (void *) delta);
}

// add delta to the count of each var the operand reads, the ones extract_op_operands gives for LIR_FLAG_USE
static inline void peephole_count_operand(table_t *reads, lir_operand_t *operand, intptr_t delta) {
    if (!operand) {
        return;
    }
    switch (operand->assert_type) {
        case LIR_OPERAND_VAR: {
            lir_var_t *var = operand->value;
            if (var->flag & FLAG(LIR_FLAG_USE)) {
                peephole_add_count(reads, var->ident, delta);
            }
            return;
        }
        case LIR_OPERAND_INDIRECT_ADDR: {
            lir_indirect_addr_t *addr = operand->value;
            peephole_count_operand(reads, addr->base, delta);
            peephole_count_operand(reads, addr->index, delta);
            return;
        }
        case LIR_OPERAND_ARGS: {
            slice_t *args = operand->value;
            for (int i = 0; i < args->count; ++i) {
                peephole_count_operand(reads, args->take[i], delta);
            }
            return;
        }
        case LIR_OPERAND_PHI_BODY:
        case LIR_OPERAND_VARS:
        case LIR_OPERAND_PARAMS: {
            slice_t *vars = operand->value;
            for (int i = 0; i < vars->count; ++i) {
                lir_var_t *var = vars->take[i];
                if (var->flag & FLAG(LIR_FLAG_USE)) {
                    peephole_add_count(reads, var->ident, delta);
                }
            }
            return;
        }
        default:
            return;
    }
}

// add delta to the count of each var an op reads, a phi included: it reads its body on the edges into its block
static inline void peephole_count_reads(table_t *reads, lir_op_t *op, intptr_t delta) {
    peephole_count_operand(reads, op->output, delta);
    peephole_count_operand(reads, op->first, delta);
    peephole_count_operand(reads, op->second, delta);
    peephole_count_operand(reads, op->addend, delta);
}

// the reads of each var in the fn, lower's vars included: what the live sets of ssa do not know
static inline table_t *peephole_fn_reads(closure_t *c) {
    table_t *reads = table_new();
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            peephole_count_reads(reads, LINKED_VALUE(), 1);
        }
    }
    return reads;
}

/**
 * 构建 block 的变量使用计数表
 * 仅统计 USE 标志的变量出现次数
 *
 * Counts over `ops`, the list the optimization loop is actually rewriting.
 * block->operations is only written back once the loop ends, so counting from it
 * would miss this round's rewrites: an op the loop replaced still contributes its
 * old uses, and an op the loop inserted contributes none.
 */
static inline void peephole_build_use_count(basic_block_t *block, slice_t *ops) {
    if (block->use_count) {
        table_free(block->use_count);
    }

    block->use_count = table_new();

    for (int i = 0; i < ops->count; ++i) {
        peephole_count_reads(block->use_count, ops->take[i], 1);
    }
}

/**
 * 重置 block 的 use_count 表（优化后需要重新构建）
 */
static inline void peephole_free_use_count(basic_block_t *block) {
    if (block->use_count != NULL) {
        table_free(block->use_count);
        block->use_count = NULL;
    }
}

// var is read by `uses` ops of the fn at most
static inline bool peephole_reads_at_most(basic_block_t *block, lir_var_t *var, intptr_t uses) {
    return table_count(block->use_count, var->ident) + table_count(block->reads_outside, var->ident) <= uses;
}

// no op of the fn but the one that reads var here: the op that writes it can go
static inline bool peephole_can_remove_var(basic_block_t *block, lir_var_t *var) {
    return peephole_reads_at_most(block, var, 1);
}

// the index in ops of the op before `at` that writes var, -1 when no op of the block does
static inline int peephole_def_before(slice_t *ops, int at, lir_var_t *var) {
    for (int j = at - 1; j >= 0; --j) {
        lir_op_t *op = ops->take[j];
        if (op && op->output && op->output->assert_type == LIR_OPERAND_VAR &&
            str_equal(((lir_var_t *) op->output->value)->ident, var->ident)) {
            return j;
        }
    }
    return -1;
}

// no op of ops in (from, to) writes the var of operand
static inline bool peephole_unwritten_between(slice_t *ops, int from, int to, lir_operand_t *operand) {
    lir_var_t *var = operand->value;
    for (int j = from + 1; j < to; ++j) {
        lir_op_t *op = ops->take[j];
        if (op && op->output && op->output->assert_type == LIR_OPERAND_VAR &&
            str_equal(((lir_var_t *) op->output->value)->ident, var->ident)) {
            return false;
        }
    }
    return true;
}

// an integer or pointer var of 8 bytes, what an address is summed from
static inline bool peephole_address_var(lir_operand_t *operand) {
    if (!operand || operand->assert_type != LIR_OPERAND_VAR) {
        return false;
    }
    type_t t = lir_operand_type(operand);
    return (is_integer(t.map_imm_kind) || t.map_imm_kind == TYPE_ANYPTR) && type_kind_sizeof(t.map_imm_kind) == 8;
}

// the target encodes [base + index * scale + offset] of an access of size bytes, scale 0 without an index
typedef bool (*peephole_address_fits_t)(int64_t offset, int64_t size, int64_t scale);

// the imm an operand holds: an imm, or a var a MOVE of an imm before `at` defines that only one op reads
static inline bool peephole_imm_of(basic_block_t *block, slice_t *ops, int at, lir_operand_t *operand, int64_t *imm,
                                   int *def_at) {
    *def_at = -1;
    if (operand->assert_type == LIR_OPERAND_IMM) {
        lir_imm_t *v = operand->value;
        *imm = v->int_value;
        return is_integer(v->kind);
    }
    if (operand->assert_type != LIR_OPERAND_VAR || !peephole_can_remove_var(block, operand->value)) {
        return false;
    }
    int j = peephole_def_before(ops, at, operand->value);
    if (j < 0) {
        return false;
    }
    lir_op_t *def = ops->take[j];
    if (def->code != LIR_OPCODE_MOVE || def->first->assert_type != LIR_OPERAND_IMM ||
        !is_integer(((lir_imm_t *) def->first->value)->kind)) {
        return false;
    }
    *imm = ((lir_imm_t *) def->first->value)->int_value;
    *def_at = j;
    return true;
}

/**
 * The op before `at` that writes var, which only the op at use_at reads, with x its first operand. A two-address op
 * (amd64), op var, y -> var, takes x from the MOVE x -> var before it, in *move_at (-1 otherwise), and var is read
 * by both of them. -1 where there is no such op
 */
static inline int peephole_def_of(basic_block_t *block, slice_t *ops, int at, lir_var_t *var, lir_operand_t **x,
                                  int *move_at) {
    *move_at = -1;
    int j = peephole_def_before(ops, at, var);
    if (j < 0) {
        return -1;
    }
    lir_op_t *def = ops->take[j];
    *x = def->first;
    if (def->code != LIR_OPCODE_MOVE && def->first && def->first->assert_type == LIR_OPERAND_VAR &&
        str_equal(((lir_var_t *) def->first->value)->ident, var->ident)) {
        int m = peephole_def_before(ops, j, var);
        if (m < 0 || ((lir_op_t *) ops->take[m])->code != LIR_OPCODE_MOVE || !peephole_reads_at_most(block, var, 2)) {
            return -1;
        }
        *x = ((lir_op_t *) ops->take[m])->first;
        *move_at = m;
        return j;
    }
    return peephole_reads_at_most(block, var, 1) ? j : -1;
}

/**
 * index, defined before `at` by USHL v, k or MUL v, s that only it reads, is v scaled by 2^k or s (2, 4 or 8):
 * returns the scale and v, the defs in defs (-1 for none), 1 with index itself where it is no such product
 */
static inline int64_t peephole_index_scale(basic_block_t *block, slice_t *ops, int at, int use_at,
                                           lir_operand_t *index, lir_operand_t **v, int defs[3]) {
    *v = index;
    defs[0] = defs[1] = defs[2] = -1;
    lir_operand_t *x;
    int move_at;
    int j = peephole_def_of(block, ops, at, index->value, &x, &move_at);
    if (j < 0) {
        return 1;
    }
    lir_op_t *def = ops->take[j];
    int from = move_at >= 0 ? move_at : j;
    if ((def->code != LIR_OPCODE_USHL && def->code != LIR_OPCODE_MUL) || !peephole_address_var(x) ||
        !peephole_unwritten_between(ops, from, use_at, x)) {
        return 1;
    }
    int64_t imm;
    int imm_at;
    if (!peephole_imm_of(block, ops, j, def->second, &imm, &imm_at)) {
        return 1;
    }
    int64_t scale = def->code == LIR_OPCODE_USHL ? (imm >= 1 && imm <= 3 ? (int64_t) 1 << imm : 0) : imm;
    if (scale != 2 && scale != 4 && scale != 8) {
        return 1;
    }
    *v = x;
    defs[0] = j;
    defs[1] = imm_at;
    defs[2] = move_at;
    return scale;
}

/**
 * A load or store takes the sum its address is into the memory operand: the def of its base that only it reads folds
 * in where the target encodes the result, a copy of a var becomes the base, ADD var, imm the offset and ADD var, var
 * the index. A def that folds in leaves ops
 */
static inline void peephole_fold_address(basic_block_t *block, slice_t *ops, peephole_address_fits_t fits) {
    for (int i = 0; i < ops->count; ++i) {
        lir_op_t *op = ops->take[i];
        if (!op || op->code != LIR_OPCODE_MOVE) {
            continue;
        }
        lir_operand_t **slot = NULL;
        if (op->first && op->first->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
            slot = &op->first;
        } else if (op->output && op->output->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
            slot = &op->output;
        } else {
            continue;
        }

        lir_indirect_addr_t *addr = (*slot)->value;
        int64_t size = type_kind_sizeof(addr->type.map_imm_kind);
        if (size != 1 && size != 2 && size != 4 && size != 8) {
            continue;
        }

        lir_operand_t *base = addr->base;
        lir_operand_t *index = addr->index;
        int64_t scale = addr->scale;
        int64_t offset = addr->offset;
        bool folded = false;
        while (peephole_address_var(base)) {
            lir_operand_t *x;
            int move_at;
            int j = peephole_def_of(block, ops, i, base->value, &x, &move_at);
            if (j < 0) {
                break;
            }
            lir_op_t *def = ops->take[j];
            if (!peephole_address_var(x) || !peephole_unwritten_between(ops, move_at >= 0 ? move_at : j, i, x)) {
                break;
            }

            if (def->code == LIR_OPCODE_MOVE) {
                base = x;
            } else if (def->code == LIR_OPCODE_ADD && def->second->assert_type == LIR_OPERAND_IMM &&
                       is_integer(((lir_imm_t *) def->second->value)->kind) &&
                       fits(offset + ((lir_imm_t *) def->second->value)->int_value, size, index ? scale : 0)) {
                base = x;
                offset += ((lir_imm_t *) def->second->value)->int_value;
            } else if (def->code == LIR_OPCODE_ADD && !index && peephole_address_var(def->second) &&
                       peephole_unwritten_between(ops, j, i, def->second)) {
                // the scaled side is the index, the other the base
                lir_operand_t *v;
                int defs[3];
                lir_operand_t *b = x;
                int64_t s = peephole_index_scale(block, ops, j, i, def->second, &v, defs);
                if (s == 1) {
                    s = peephole_index_scale(block, ops, j, i, x, &v, defs);
                    b = s == 1 ? x : def->second;
                    if (s == 1) {
                        v = def->second;
                    }
                }
                if (!fits(offset, size, s) && s != 1) {
                    // the product stays, the sum takes it scaled by 1
                    s = 1;
                    v = b == x ? def->second : x;
                    defs[0] = defs[1] = defs[2] = -1;
                }
                if (!fits(offset, size, s)) {
                    break;
                }
                base = b;
                index = v;
                scale = s;
                for (int k = 0; k < 3; ++k) {
                    if (defs[k] >= 0) {
                        ops->take[defs[k]] = NULL;
                    }
                }
            } else {
                break;
            }
            ops->take[j] = NULL;
            if (move_at >= 0) {
                ops->take[move_at] = NULL;
            }
            folded = true;
        }
        if (!folded) {
            continue;
        }

        lir_indirect_addr_t *new_addr = NEW(lir_indirect_addr_t);
        *new_addr = *addr;
        new_addr->base = lir_operand_copy(base);
        new_addr->offset = offset;
        if (index != addr->index) {
            new_addr->index = lir_operand_copy(index);
            new_addr->scale = (uint8_t) scale;
        }
        lir_operand_t *operand = operand_new(LIR_OPERAND_INDIRECT_ADDR, new_addr);
        operand->pos = (*slot)->pos;
        set_operand_flag(operand);
        *slot = operand;
    }

    int k = 0;
    for (int i = 0; i < ops->count; ++i) {
        if (ops->take[i]) {
            ops->take[k++] = ops->take[i];
        }
    }
    ops->count = k;
}

#endif //NAX_SRC_PEEPHOLE_PEEPHOLE_H_
