#include "linearscan.h"
#include "allocate.h"
#include "interval.h"
#include "src/debug/debug.h"
#include "stack_merge.h"


// the label a block jumps to when it holds nothing but its label and that jump, NULL otherwise
static char *block_jump_only(basic_block_t *block) {
    linked_node *jump = linked_first(block->operations)->succ;
    if (!jump->value || OP(jump)->code != LIR_OPCODE_BAL || jump->succ->value) {
        return NULL;
    }
    return ((lir_symbol_label_t *) OP(jump)->output->value)->ident;
}

/**
 * The bottom-tested loops and shared labels of an asm body leave blocks that broke a critical edge and
 * got no moves. A branch to such a block goes straight to where it jumps, and the block is dropped
 */
static void asm_thread_jumps(closure_t *c) {
    table_t *forward = table_new(); // label of a jump-only block -> the label it jumps to
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        char *target = block_jump_only(block);
        if (target && !str_equal(target, block->name)) {
            table_set(forward, block->name, target);
        }
    }

    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (!lir_op_branch(op)) {
                continue;
            }

            // a chain of jump-only blocks ends at the first block that does something
            lir_symbol_label_t *label = op->output->value;
            for (int n = 0; n < c->blocks->count && table_exist(forward, label->ident); ++n) {
                label->ident = table_get(forward, label->ident);
            }
        }
    }

    slice_t *blocks = slice_new();
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        if (!table_exist(forward, block->name)) {
            slice_push(blocks, block);
        }
    }
    c->blocks = blocks;
}

// the block calls the throw of a failed index check, as the cold panic_bounds_check of Rust, and jumps away
static bool block_cold(basic_block_t *block) {
    if (OP(block->last_op)->code != LIR_OPCODE_BAL) {
        return false;
    }
    LINKED_FOR(block->operations) {
        lir_op_t *op = LINKED_VALUE();
        if ((op->code == LIR_OPCODE_CALL || op->code == LIR_OPCODE_RT_CALL) &&
            op->first->assert_type == LIR_OPERAND_SYMBOL_LABEL &&
            str_equal(((lir_symbol_label_t *) op->first->value)->ident, RT_CALL_THROW_INDEX_OUT_ERROR)) {
            return true;
        }
    }
    return false;
}

/**
 * The cold blocks go after all the others, as LLVM's block placement puts the successor of a cold call out of the
 * way: the check falls through to the code after it, which the error path does not spread
 */
static void cold_blocks_last(closure_t *c) {
    slice_t *hot = slice_capacity_new(c->blocks->count);
    slice_t *cold = slice_new();
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        slice_push(i > 0 && block_cold(block) ? cold : hot, block);
    }
    slice_concat(hot, cold);
    c->blocks = hot;
}

/**
 * @param c
 */
static void linear_posthandle(closure_t *c, slice_t *origin_blocks) {
    c->blocks = origin_blocks;
    if (c->fndef->is_asm) {
        asm_thread_jumps(c);
    } else if (!c->fndef->is_naked) {
        cold_blocks_last(c);
    }

    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        if (OP(block->last_op)->code != LIR_OPCODE_BAL) {
            continue; // fn_end
        }

        if (i == c->blocks->count - 1) {
            continue;
        }

        lir_op_t *op = OP(block->last_op);
        lir_operand_t *operand_label = op->output;
        lir_symbol_label_t *symbol_label = operand_label->value;
        char *label_ident = symbol_label->ident;

        basic_block_t *next_block = c->blocks->take[i + 1];

        if (!str_equal(label_ident, next_block->name)) {
            continue;
        }

        // 消除冗余 bal 指令
        linked_remove(block->operations, block->last_op);

        //                linked_node *current = linked_first(block->operations);
        //        lir_op_t *label_op = current->value;
        //        assert(label_op->code == LIR_OPCODE_LABEL);
        //
        //        while (current->value != NULL) {
        //            lir_op_t *op = current->value;
        //        }
    }

    // 收集函数中使用的 callee-saved 寄存器, by hardware register: a narrow view such as w19 or r14d saves its whole
    // register, and so does a register the allocator never hands out, such as the coroutine register an asm body names
    bool seen_hw[2][UINT8_MAX];
    memset(seen_hw, 0, sizeof(seen_hw));
    slice_t *regs = slice_new();

    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        linked_node *current = linked_first(block->operations);
        while (current->value != NULL) {
            lir_op_t *op = current->value;
            // 提取所有 REG 操作数（包含 use 和 def）。reg_t 由所有函数共享，它的 def/use flag 不能说明本函数是否写了它
            lir_op_operands(op, FLAG(LIR_OPERAND_REG), regs);
            for (int j = 0; j < regs->count; ++j) {
                reg_t *reg = ((lir_operand_t *) regs->take[j])->value;
                reg_t *whole = covert_alloc_reg(reg);
                if (!whole || !(whole->flag & FLAG(LIR_FLAG_CALLEE_SAVED))) {
                    continue;
                }

                bool is_float = (whole->flag & FLAG(LIR_FLAG_ALLOC_FLOAT)) != 0;
                if (seen_hw[is_float][whole->index]) {
                    continue;
                }
                seen_hw[is_float][whole->index] = true;

                // arm64 keeps only the low 64 bits of v8..v15 for the caller, d8..d15 are saved
                if (is_float && BUILD_ARCH == ARCH_ARM64) {
                    whole = reg_find(LIR_FLAG_ALLOC_FLOAT, whole->index, QWORD);
                }
                slice_push(c->callee_saved, whole);
            }
            current = current->succ;
        }
    }
}

/**
 * 1. mark number
 * 2. collect var defs
 * 3. collect capture vars
 * @param c
 */
static void linear_prehandle(closure_t *c) {
    // collect var defs
    var_map_t *seen = var_map_new(c);
    slice_t *vars = slice_new();
    c->var_defs = slice_new();

    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        linked_node *current = linked_first(block->operations);
        lir_op_t *label_op = current->value;
        assert(label_op->code == LIR_OPCODE_LABEL);

        while (current->value != NULL) {
            lir_op_t *op = current->value;
            // var defs
            lir_op_vars(op, FLAG(LIR_FLAG_DEF), vars);
            for (int j = 0; j < vars->count; ++j) {
                lir_var_t *var = vars->take[j];
                if (var_map_get(seen, var)) {
                    continue;
                }

                slice_push(c->var_defs, var);
                var_map_set(seen, var, var);
            }

            current = current->succ;
        }
    }
}


/**
 * The address of an aggregate in the frame (LEA STACK -> v, as lir_stack_alloc makes it) is one add of the frame
 * register: like a float constant it is computed again (rematerialized) at its first use and wherever a spilled part
 * of it is read, it is never stored to a slot. The LEA stays for stack_merge and goes once the value is allocated.
 * Only a var defined once by such a LEA and not read by a phi qualifies: a phi wants the value in its own place
 */
static void mark_stack_remat(closure_t *c) {
    if (c->fndef->is_naked || c->fndef->is_asm || c->stack_aggs->count == 0) {
        return;
    }
    slice_t *vars = slice_new();
    var_map_t *leas = var_map_new(c); // the LEA that defines the var
    var_map_t *bad = var_map_new(c); // 1, not rematerialized
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        for (linked_node *n = linked_first(block->operations); n->value; n = n->succ) {
            lir_op_t *op = n->value;
            bool addr = op->code == LIR_OPCODE_LEA && op->first && op->first->assert_type == LIR_OPERAND_STACK &&
                        ((lir_stack_t *) op->first->value)->agg && op->output &&
                        op->output->assert_type == LIR_OPERAND_VAR;
            lir_op_vars(op, FLAG(LIR_FLAG_DEF), vars);
            for (int j = 0; j < vars->count; ++j) {
                lir_var_t *var = vars->take[j];
                if (addr && var == op->output->value && !var->must_hint && !var_map_get(leas, var)) {
                    var_map_set(leas, var, op);
                } else {
                    var_map_set(bad, var, (void *) 1);
                }
            }
            if (op->code == LIR_OPCODE_PHI || op->code == LIR_OPCODE_RAW_ASM ||
                (op->code == LIR_OPCODE_LEA && op->first && op->first->assert_type == LIR_OPERAND_VAR)) {
                lir_op_vars(op, FLAG(LIR_FLAG_USE), vars);
                for (int j = 0; j < vars->count; ++j) {
                    var_map_set(bad, vars->take[j], (void *) 1);
                }
            }
        }
    }
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        for (linked_node *n = linked_first(block->operations); n->value; n = n->succ) {
            lir_op_t *op = n->value;
            lir_op_vars(op, FLAG(LIR_FLAG_DEF) | FLAG(LIR_FLAG_USE), vars);
            for (int j = 0; j < vars->count; ++j) {
                lir_var_t *var = vars->take[j];
                lir_op_t *lea = var_map_get(leas, var);
                if (!lea || var_map_get(bad, var)) {
                    continue;
                }
                var->flag |= FLAG(LIR_FLAG_CONST);
                if (lea == op && var == op->output->value) {
                    var->remat_ops = linked_new();
                    linked_push(var->remat_ops, lir_op_lea(operand_new(LIR_OPERAND_VAR, var), op->first));
                }
            }
        }
    }
}

/**
 * Reorder non-resolve instructions (like LEA) that appear between MOVE ~ instructions 
 * before R_CALL to be placed before the first MOVE ~ in the sequence.
 * 
 * Example transformation:
 * Before:
 *   MOVE ~  REG[a] -> REG[x0]
 *   LEA     SYMBOL[foo] -> REG[x2]
 *   MOVE ~  I_ADDR[REG[x2]+0] -> REG[x1]
 *   R_CALL  ...
 * 
 * After:
 *   LEA     SYMBOL[foo] -> REG[x2]
 *   MOVE ~  REG[a] -> REG[x0]
 *   MOVE ~  I_ADDR[REG[x2]+0] -> REG[x1]
 *   R_CALL  ...
 */
static void reorder_operations(closure_t *c) {
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        linked_t *new_ops = linked_new();
        linked_node *current = linked_first(block->operations);

        while (current->value != NULL) {
            lir_op_t *op = current->value;

            // Check if we're at the start of a MOVE ~ sequence
            if (op->resolve_char == '~') {
                // Collect all operations up to and including the call
                slice_t *resolve_moves = slice_new(); // MOVE ~ ops
                slice_t *non_resolve_ops = slice_new(); // Other ops (like LEA)
                linked_node *call_node = NULL;

                // Scan forward to find R_CALL and collect all ops
                linked_node *scan = current;
                while (scan->value != NULL) {
                    lir_op_t *scan_op = scan->value;

                    if (lir_op_call(scan_op)) {
                        // Found the call - stop scanning
                        call_node = scan;
                        break;
                    }

                    if (scan_op->resolve_char == '~') {
                        slice_push(resolve_moves, scan_op);
                    } else {
                        // Non-resolve op (like LEA) that needs to be moved before resolve_moves
                        slice_push(non_resolve_ops, scan_op);
                    }

                    scan = scan->succ;
                }

                assert(call_node);
                // First push all non-resolve ops (like LEA)
                for (int j = 0; j < non_resolve_ops->count; ++j) {
                    linked_push(new_ops, non_resolve_ops->take[j]);
                }

                // Then push all resolve moves
                for (int j = 0; j < resolve_moves->count; ++j) {
                    linked_push(new_ops, resolve_moves->take[j]);
                }

                // Then push the call
                linked_push(new_ops, call_node->value);

                // Move current past the call
                current = call_node->succ;

                slice_free(resolve_moves);
                slice_free(non_resolve_ops);
                continue;
            }

            // Normal case: just push the op and move to next
            linked_push(new_ops, op);
            current = current->succ;
        }

        linked_free(block->operations);
        block->operations = new_ops;
        lir_set_quick_op(block);
    }
}


void mark_number(closure_t *c) {
    int next_id = 0;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        linked_node *current = linked_first(block->operations);
        lir_op_t *label_op = current->value;
        assert(label_op->code == LIR_OPCODE_LABEL);

        while (current->value != NULL) {
            lir_op_t *op = current->value;

            // check have stack operand
            if (lir_op_call(op)) {
                c->exists_call = true;
            }

            if (op->first && op->first->assert_type == LIR_OPERAND_STACK ||
                op->second && op->second->assert_type == LIR_OPERAND_STACK ||
                op->output && op->output->assert_type == LIR_OPERAND_STACK) {
                c->exists_sp = true;
            }

            // mark
            if (op->code == LIR_OPCODE_PHI) {
                op->id = label_op->id;
                current = current->succ;
                continue;
            }

            // call args 标记为 '~', 将其编号为 call_op_id - 1
            // 这样所有 call args 与 call break regs 处于同一个 id 点
            if (op->resolve_char == '~') {
                op->id = next_id + 1;

                if (current->succ && lir_op_call(current->succ->value)) {
                    next_id += 2;
                }

                // resolve_char 的下一个 op 必须是 mov 或者 call
                if (current->succ) {
                    lir_op_t *succ = current->succ->value;
                    assert(lir_op_call(succ) || lir_can_call_arg_op(succ->code));
                    if (!lir_op_call(succ)) {
                        assert(succ->resolve_char == '~');
                    }
                }

                current = current->succ;
                continue;
            }

            // If label is followed by branch, then next_id is added
            op->id = next_id;
            if (op->code == LIR_OPCODE_LABEL) {
                next_id += 4;
            } else {
                next_id += 2;
            }

            current = current->succ;
        }
    }
}

// the operand names the hardware register reg
static bool operand_names_reg(lir_operand_t *o, reg_t *reg) {
    if (!o) {
        return false;
    }
    switch (o->assert_type) {
        case LIR_OPERAND_REG:
            return reg_equals(o->value, reg);
        case LIR_OPERAND_INDIRECT_ADDR: {
            lir_indirect_addr_t *addr = o->value;
            return operand_names_reg(addr->base, reg) || operand_names_reg(addr->index, reg);
        }
        case LIR_OPERAND_ARGS:
        case LIR_OPERAND_REGS: {
            slice_t *list = o->value;
            for (int i = 0; i < list->count; ++i) {
                if (o->assert_type == LIR_OPERAND_ARGS ? operand_names_reg(list->take[i], reg)
                                                       : reg_equals(list->take[i], reg)) {
                    return true;
                }
            }
            return false;
        }
        default:
            return false;
    }
}

// the op reads or writes the hardware register reg
static bool op_touches_reg(lir_op_t *op, reg_t *reg) {
    return operand_names_reg(op->output, reg) || operand_names_reg(op->first, reg) ||
           operand_names_reg(op->second, reg) || operand_names_reg(op->addend, reg);
}

// the op reads the hardware register reg: an operand other than a register output names it
static bool op_reads_reg(lir_op_t *op, reg_t *reg) {
    return operand_names_reg(op->first, reg) || operand_names_reg(op->second, reg) ||
           operand_names_reg(op->addend, reg) ||
           (op->output && op->output->assert_type != LIR_OPERAND_REG && operand_names_reg(op->output, reg));
}

// each var the operand names, or names the register or the slot of
static void count_var_uses(var_map_t *uses, lir_operand_t *o) {
    if (!o) {
        return;
    }
    switch (o->assert_type) {
        case LIR_OPERAND_VAR:
            var_map_add(uses, o->value, 1);
            return;
        case LIR_OPERAND_REG:
        case LIR_OPERAND_STACK:
            if (o->ref_var) {
                var_map_add(uses, o->ref_var, 1);
            }
            return;
        case LIR_OPERAND_INDIRECT_ADDR: {
            lir_indirect_addr_t *addr = o->value;
            count_var_uses(uses, addr->base);
            count_var_uses(uses, addr->index);
            return;
        }
        case LIR_OPERAND_ARGS: {
            slice_t *args = o->value;
            for (int i = 0; i < args->count; ++i) {
                count_var_uses(uses, args->take[i]);
            }
            return;
        }
        case LIR_OPERAND_PHI_BODY:
        case LIR_OPERAND_VARS:
        case LIR_OPERAND_PARAMS: {
            slice_t *vars = o->value;
            for (int i = 0; i < vars->count; ++i) {
                var_map_add(uses, vars->take[i], 1);
            }
            return;
        }
        default:
            return;
    }
}

/**
 * def r1 ... move r1 -> r2, the move the only read of the value: the def writes r2 and the move goes, when nothing
 * between reads or writes r2 and no call clobbers it. The value an edge hands to a phi in another register is loaded
 * right where the phi wants it
 */
static void coalesce_def_moves(closure_t *c) {
    var_map_t *uses = var_map_new(c);
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        for (linked_node *n = linked_first(block->operations); n->value; n = n->succ) {
            lir_op_t *op = n->value;
            if (op->code == LIR_OPCODE_RAW_ASM) {
                return;
            }
            count_var_uses(uses, op->first);
            count_var_uses(uses, op->second);
            count_var_uses(uses, op->addend);
            if (op->output && op->output->assert_type != LIR_OPERAND_REG && op->output->assert_type != LIR_OPERAND_VAR &&
                op->output->assert_type != LIR_OPERAND_STACK) {
                count_var_uses(uses, op->output);
            }
        }
    }
    bool three_address = BUILD_ARCH == ARCH_ARM64 || BUILD_ARCH == ARCH_RISCV64;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        for (linked_node *n = linked_first(block->operations); n->value; n = n->succ) {
            lir_op_t *move = n->value;
            if (move->code != LIR_OPCODE_MOVE || !move->output || !move->first ||
                move->output->assert_type != LIR_OPERAND_REG || move->first->assert_type != LIR_OPERAND_REG ||
                !move->first->ref_var) {
                continue;
            }
            reg_t *from = move->first->value;
            reg_t *to = move->output->value;
            if (reg_equals(from, to) || from->size != to->size ||
                var_map_count(uses, move->first->ref_var) != 1) {
                continue;
            }
            // back to the def, through ops that leave the target alone and do not read the source either: a read of a
            // part of a split var goes by the name of the whole one, which uses does not count
            linked_node *d = n->prev;
            while (d && d->value) {
                lir_op_t *op = d->value;
                if (op->output && op->output->assert_type == LIR_OPERAND_REG &&
                    op->output->ref_var == move->first->ref_var) {
                    break;
                }
                if (op->code == LIR_OPCODE_LABEL || lir_op_call(op) || op->code == LIR_OPCODE_SAFEPOINT ||
                    op->code == LIR_OPCODE_CALL || op_touches_reg(op, to) || op_touches_reg(op, from)) {
                    d = NULL;
                    break;
                }
                d = d->prev;
            }
            if (!d || !d->value) {
                continue;
            }
            // the move the last read of the source register: a phi of a successor that took the same register reads it
            // with no move at all
            bool read_after = false;
            linked_node *k = n->succ;
            for (; k->value; k = k->succ) {
                lir_op_t *op = k->value;
                if (op->output && op->output->assert_type == LIR_OPERAND_REG && reg_equals(op->output->value, from) &&
                    !op_reads_reg(op, from)) {
                    break;
                }
                if (op_touches_reg(op, from)) {
                    read_after = true;
                    break;
                }
            }
            if (!k->value) {
                for (int s = 0; s < block->succs->count && !read_after; ++s) {
                    basic_block_t *succ = block->succs->take[s];
                    read_after = reg_held_at(c, from, OP(linked_first(succ->operations))->id);
                }
            }
            if (read_after) {
                continue;
            }
            lir_op_t *def = d->value;
            if (!(def->code == LIR_OPCODE_MOVE || (three_address && (lir_op_mov_hint_like(def) || lir_op_scc(def)))) ||
                ((reg_t *) def->output->value)->size != from->size || !reg_equals(def->output->value, from) ||
                op_touches_reg(def, to)) {
                continue;
            }
            // the intervals still say the target is free up to the move: the ops between take no scratch in it
            reg_t *whole = covert_alloc_reg(to);
            if (!whole) {
                continue;
            }
            for (linked_node *k = d->succ; k != n; k = k->succ) {
                ((lir_op_t *) k->value)->held_regs |= (uint64_t) 1 << whole->alloc_id;
            }
            // the moves after it at its id, the rest of the moves an edge makes into the successor's registers, saw the
            // target taken by the move itself (reg_taken_at reads every op at an id): it stays taken for them
            for (linked_node *k = n->succ; k->value && ((lir_op_t *) k->value)->id == move->id; k = k->succ) {
                ((lir_op_t *) k->value)->held_regs |= (uint64_t) 1 << whole->alloc_id;
            }
            lir_operand_t *output = NEW(lir_operand_t);
            *output = *def->output;
            output->value = to;
            def->output = output;
            linked_node *next = n->prev;
            linked_remove(block->operations, n);
            n = next;
        }
    }
}

/**
 * // order blocks and asm_operations (including loop detection)
 * COMPUTE_BLOCK_ORDER
 * NUMBER_OPERATIONS
 *
 * // create intervals with live ranges
 * BUILD_INTERVALS
 *
 * // allocate registers
 * WALK_INTERVALS
 *
 * INSERT_MOV between lifetime hole or spill/reload
 *
 * // in block boundary
 * RESOLVE_DATA_FLOW
 *
 * // replace virtual registers with physical registers
 * ASSIGN_REG_NUM
 * @param c
 */
void reg_alloc(closure_t *c) {
    slice_t *origin_blocks = interval_block_order(c);

    reorder_operations(c);

    debug_block_lir(c, "reorder_operations");

    mark_number(c);

    debug_block_lir(c, "mark_number");

    linear_prehandle(c);

    mark_stack_remat(c);

    interval_build(c);

    debug_closure_interval(c, "interval_build");

    // aggregates whose lives do not overlap share a slot, the spill slots allocate_walk adds go behind them
    stack_merge(c);

    allocate_walk(c);

    debug_closure_interval(c, "allocate_walk");

    resolve_data_flow(c);

    remove_redundant_spill_stores(c);

    replace_virtual_register(c);

    debug_block_lir(c, "replace_reg");

    handle_parallel_moves(c);

    split_stack_moves(c);

    if (!c->fndef->is_asm) {
        coalesce_def_moves(c);
    }

    linear_posthandle(c, origin_blocks);
}
