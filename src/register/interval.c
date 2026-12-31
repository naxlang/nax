#include "interval.h"
#include "assert.h"
#include "src/debug/debug.h"
#include "src/error.h"
#include "src/lir.h"
#include "src/ssa.h"
#include "utils/stack.h"


static void interval_set(closure_t *c, lir_var_t *var, interval_t *interval) {
    uint32_t id = lir_var_id(c, var);
    if (id >= c->intervals_cap) {
        uint32_t cap = max(id, c->var_count) * 2;
        c->intervals = realloc(c->intervals, cap * sizeof(interval_t *));
        memset(c->intervals + c->intervals_cap, 0, (cap - c->intervals_cap) * sizeof(interval_t *));
        c->intervals_cap = cap;
    }
    c->intervals[id] = interval;
}

static bool interval_has_use_pos(interval_t *i, int op_id) {
    LINKED_FOR(i->use_pos_list) {
        use_pos_t *pos = LINKED_VALUE();
        if (pos->value == op_id) {
            return true;
        }
    }
    return false;
}

static interval_t *_interval_child_at(interval_t *i, int op_id, bool is_input);

/**
 * The part of a split var an op writes. A split at an op moves the value after that op and keeps the
 * op's use positions in the first part, so an op that reads and writes the var, such as a two address
 * add, writes the part it reads
 */
static interval_t *interval_def_child_at(interval_t *i, int op_id) {
    interval_t *reader = _interval_child_at(i, op_id, true);
    if (reader && !interval_covered(reader, op_id, false) && interval_has_use_pos(reader, op_id)) {
        return reader;
    }
    return _interval_child_at(i, op_id, false);
}

static interval_t *_interval_child_at(interval_t *i, int op_id, bool is_input) {
    assert(op_id >= 0 && "invalid op_id (method can not be called for spill moves)");

    if (linked_empty(i->children)) {
        return i;
    }

    if (interval_covered(i, op_id, is_input)) {
        return i;
    }


    //    assertf(i->children->count > 0, "interval=%s not contains op_id=%d", i->var->ident, op_id);

    // i->var 在不同的指令处可能作为 input 也可能作为 output
    // 甚至在同一条指令处即作为 input，又作为 output， 比如 20: v1 + 1 -> v2
    LINKED_FOR(i->children) {
        interval_t *child_i = LINKED_VALUE();
        if (interval_covered(child_i, op_id, is_input)) {
            return child_i;
        }
    }

    return NULL;
}


/**
 * output 没有特殊情况就必须分一个寄存器，主要是 的指令基本都是需要寄存器参与的
 * @param c
 * @param op
 * @param i
 * @return
 */
static alloc_kind_e alloc_kind_of_def(closure_t *c, lir_op_t *op, lir_var_t *var) {
    // #naked asm has no frame, every value the compiler adds lives in a register, a constant is made again at its uses
    if (c->fndef->is_naked && !(var->flag & FLAG(LIR_FLAG_CONST))) {
        return ALLOC_KIND_MUST;
    }

    if (lir_op_contain_cmp(op)) {
        if ((BUILD_ARCH == ARCH_ARM64 || BUILD_ARCH == ARCH_RISCV64) && lir_op_scc(op)) {
            return ALLOC_KIND_MUST;
        }

        if (var->flag & FLAG(LIR_FLAG_OUTPUT)) {
            return ALLOC_KIND_SHOULD;
        }
    }

    if (op->code == LIR_OPCODE_MOVE) {
        assertf(var->flag & FLAG(LIR_FLAG_OUTPUT), "move def must in output");

        if (var->flag & FLAG(LIR_FLAG_CONST)) {
            return ALLOC_KIND_FLOAT;
        }

        lir_operand_t *first = op->first;
        if (first->assert_type == LIR_OPERAND_REG) {
            return ALLOC_KIND_SHOULD;
        }

        if (first->assert_type == LIR_OPERAND_IMM) {
            lir_imm_t *imm = first->value;
            if (BUILD_ARCH == ARCH_ARM64 || BUILD_ARCH == ARCH_RISCV64) {
                return ALLOC_KIND_MUST;
            }

            if (!is_qword_int(imm->kind)) {
                return ALLOC_KIND_SHOULD;
            }
        }
    }
    // the address of a frame aggregate is computed again at its uses, its LEA needs no register
    if (op->code == LIR_OPCODE_LEA && (var->flag & FLAG(LIR_FLAG_CONST))) {
        return ALLOC_KIND_FLOAT;
    }

    if (op->code == LIR_OPCODE_CLV) {
        return ALLOC_KIND_SHOULD;
    }

    if (op->code == LIR_OPCODE_NOP) {
        return ALLOC_KIND_SHOULD;
    }

    // phi 也属于 def, 所以必须分配寄存器
    return ALLOC_KIND_MUST;
}


/**
 * 如果 op type is var, 且是 indirect addr, 则必须分配一个寄存器，用于地址 indirect addr
 * output 已经必须要有寄存器了, input 就无所谓了
 *
 * use = first or second
 * @param c
 * @param op
 * @param i
 * @return
 */
static alloc_kind_e alloc_kind_of_use(closure_t *c, lir_op_t *op, lir_var_t *var) {
    if (c->fndef->is_naked) {
        return ALLOC_KIND_MUST;
    }

    // var 是 indirect addr 的 base 部分， native indirect addr 则必须借助寄存器
    if (var->flag & FLAG(LIR_FLAG_INDIRECT_ADDR_BASE)) {
        return ALLOC_KIND_MUST;
    }

    // an inst, a vector op and a select are given registers only
    if (op->code == LIR_OPCODE_RAW_ASM || lir_op_vector(op) || op->code == LIR_OPCODE_BITCAST ||
        op->code == LIR_OPCODE_VLOAD || op->code == LIR_OPCODE_VSTORE || op->code == LIR_OPCODE_MEMCPY ||
        op->code == LIR_OPCODE_SELECT) {
        return ALLOC_KIND_MUST;
    }

    // lea 指令的 use 一定是 first, 所以不需要重复判断
    if (op->code == LIR_OPCODE_LEA) {
        return ALLOC_KIND_STACK;
    }

    if (var->flag & FLAG(LIR_FLAG_CONST)) {
        return ALLOC_KIND_MUST;
    }

    // arm64 和 amd64 都适用
    if (op->code == LIR_OPCODE_MOVE) {
        // 如果 output 不是寄存器，则 input 必须分配寄存器
        if (op->output->assert_type == LIR_OPERAND_SYMBOL_VAR ||
            op->output->assert_type == LIR_OPERAND_STACK ||
            op->output->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
            return ALLOC_KIND_MUST;
        }
    }

    if (lir_op_term(op)) {
        // a register an asm body names is already in a register
        assertf(lir_operand_in_reg(op->first), "arithmetic op first operand must var for assign reg");
        if (var->flag & FLAG(LIR_FLAG_FIRST)) {
            return ALLOC_KIND_MUST;
        }
    }

    if ((BUILD_ARCH == ARCH_ARM64 || BUILD_ARCH == ARCH_RISCV64) &&
                (lir_op_ternary(op) || op->code == LIR_OPCODE_NOT || op->code == LIR_OPCODE_NEG ||
                 op->code == LIR_OPCODE_FMIN || op->code == LIR_OPCODE_FMAX) ||
        lir_op_call(op) || lir_op_fma(op) || lir_op_fmath(op) || lir_op_convert(op)) {
        return ALLOC_KIND_MUST;
    }

    // a riscv64 branch compares two registers in one instruction, no scratch register can be lent around it
    if (BUILD_ARCH == ARCH_RISCV64 && lir_op_branch_cmp(op)) {
        return ALLOC_KIND_MUST;
    }

    // 如果优先分配给 first, 如果 first 不是寄存器，则分配给 second
    if (lir_op_contain_cmp(op)) {
        // cmp indirect addr
        assert((op->first->assert_type == LIR_OPERAND_VAR || op->second->assert_type == LIR_OPERAND_VAR) &&
               "cmp must have var, var can allocate registers");

        if (var->flag & FLAG(LIR_FLAG_FIRST)) {
            return ALLOC_KIND_MUST;
        }

        if (var->flag & FLAG(LIR_FLAG_SECOND) && op->first->assert_type != LIR_OPERAND_VAR) {
            // 优先将寄存器分配给 first, 仅当 first 不是 var 时才分配给 second
            return ALLOC_KIND_MUST;
        }
    }
    return ALLOC_KIND_SHOULD;
}


static bool block_covered(closure_t *c, int position) {
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *b = c->blocks->take[i];
        lir_op_t *first = linked_first(b->operations)->value;
        lir_op_t *last = OP(b->last_op);
        if (first->id <= position && position < last->id) {
            return true;
        }
    }

    return false;
}

static bool interval_need_move(interval_t *from, interval_t *to) {
    if (from->assigned && to->assigned && from->assigned == to->assigned) {
        return false;
    }

    if (from->spilled && to->spilled && from->stack_slot == to->stack_slot) {
        return false;
    }

    return true;
}

/**
 * 深度优先(右侧优先) 遍历，并标记 loop index/header
 * 深度优先有前序和后续遍历，此时采取后续遍历的方式来为 loop header 标号，
 * 这样可以保证所有的子循环都标号完毕后才标号当前 block
 */
static void loop_header_detect(closure_t *c, basic_block_t *current, basic_block_t *parent) {
    // 探测到循环，current is loop header,parent is loop end
    // current 可能被多个 loop ends 进入,所以这里不能收集 loop headers
    if (current->loop.active) {
        assert(current->loop.visited);
        assert(parent);

        current->loop.header = true;
        parent->loop.end = true;

        parent->backward_succ = current;

        assert(parent->succs->count == 1 && parent->succs->take[0] == current && "critical edge must broken");

        slice_push(current->loop_ends, parent);
        slice_push(c->loop_ends, parent); // 一个 header 可能对应多个 end
        return;
    }

    // increment count of incoming forward branches parent -> current is forward
    current->incoming_forward_count += 1;
    if (parent) {
        slice_push(parent->forward_succs, current);
    }

    if (current->loop.visited) {
        return;
    }

    // num block++
    current->loop.visited = true;
    current->loop.active = true;

    for (int i = current->succs->count - 1; i >= 0; --i) {
        basic_block_t *succ = current->succs->take[i];
        loop_header_detect(c, succ, current);
    }

    current->loop.active = false;

    // 后序操作(此时 current 可能在某次 backward succ 中作为 loop header 打上了标记)
    // 深度优先遍历加上 visited 机制，保证一个节点只会被 iteration
    if (current->loop.header) {
        assert(current->loop.index == -1);
        // 所有的内循环已经处理完毕了，所以外循环的编号总是大于内循环
        current->loop.index = c->loop_count++;
        slice_push(c->loop_headers, current);
    }
}

/**
 * 遍历所有 loop ends，找到这个 loop 下的所有 block 即可。
 * 如果一个 block 被多个 loop 经过，则 block index_list 的 key 就是 loop_index, value 就是是否被改 loop 穿过
 */
static void loop_mark(closure_t *c) {
    linked_t *work_list = linked_new();

    for (int i = 0; i < c->loop_ends->count; ++i) {
        basic_block_t *end = c->loop_ends->take[i];

        assert(end->succs->count == 1 && "critical edge must broken");

        basic_block_t *header = end->succs->take[0];
        assert(header->loop.header);
        assert(header->loop.index >= 0);
        int loop_index = header->loop.index;

        linked_push(work_list, end);
        end->loop.index_map[loop_index] = true;

        bool loop_has_call = false;

        do {
            basic_block_t *current = linked_pop(work_list);

            assert(current->loop.index_map[loop_index]);

            // 检测当前 block 中是否存在 call 指令
            if (!loop_has_call) {
                linked_node *op_node = linked_first(current->operations);
                while (op_node->value != NULL) {
                    lir_op_t *op = op_node->value;
                    if (lir_op_call(op)) {
                        loop_has_call = true;
                        break;
                    }
                    op_node = op_node->succ;
                }
            }

            if (current == header) {
                continue;
            }

            // end -> preds -> preds -> header 之间的所有 block 都属于当前 index
            for (int j = 0; j < current->preds->count; ++j) {
                basic_block_t *pred = current->preds->take[j];
                if (pred->loop.index_map[loop_index]) {
                    // 已经配置过了，直接跳过
                    continue;
                }

                linked_push(work_list, pred);
                pred->loop.index_map[loop_index] = true;
            }
        } while (!linked_empty(work_list));

        // 设置 loop header 的 has_call 标志
        header->loop.has_call = loop_has_call;
    }
}

/**
 * 遍历所有 block 分配 index 和 depth
 * @param c
 */
static void loop_assign_depth(closure_t *c) {
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        assert(block->loop.depth == 0);
        int max_depth = 0;
        int min_index = -1;
        for (int j = c->loop_count - 1; j >= 0; --j) {
            if (!block->loop.index_map[j]) {
                continue;
            }

            // block 在 loop j 中
            max_depth++;
            min_index = j;
        }

        block->loop.index = min_index;
        block->loop.depth = max_depth;
    }
}

static void loop_detect(closure_t *c) {
    loop_header_detect(c, c->entry, NULL);
    if (c->loop_count == 0) {
        return;
    }

    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        block->loop.index_map = mallocz(sizeof(bool) * c->loop_count);
    }
    loop_mark(c);
    loop_assign_depth(c);
}

static interval_t *interval_new_child(closure_t *c, interval_t *i) {
    interval_t *child = interval_new(c);
    interval_t *parent = i;
    if (parent->parent) {
        parent = parent->parent;
    }

    if (i->var) {
        lir_var_t *var = lir_var_typed(ident_with_count(i->var->ident, "c", c->child_count++), i->var->type);
        var->flag = i->var->flag;
        var->imm_value = i->var->imm_value;
        var->remat_ops = i->var->remat_ops; // 继承 remat_ops

        slice_push(c->var_defs, var);

        child->var = var;
        child->remat_ops = i->remat_ops; // 继承 remat_ops
        interval_set(c, var, child);
    } else {
        assert(parent->fixed);
        child->fixed = parent->fixed;
        child->assigned = parent->assigned;
        c->reg_intervals[child->assigned] = child;
    }

    child->parent = parent;
    child->reg_hint = parent;
    // TODO arg 特殊情况处理。

    child->alloc_type = parent->alloc_type;
    child->stack_slot = parent->stack_slot;

    return child;
}

// the value of i is computed again where it is read, its parts are never stored or loaded
static bool remat_value(interval_t *i) {
    interval_t *root = i->parent ? i->parent : i;
    return root->is_const_float && root->remat_ops;
}

// another of the moves still reads what move i writes
static bool resolve_blocked(resolver_t *r, int8_t *block_regs, int i) {
    interval_t *from = r->from_list->take[i];
    interval_t *to = r->to_list->take[i];
    if (to->spilled) {
        for (int j = 0; j < r->from_list->count; ++j) {
            interval_t *other = r->from_list->take[j];
            if (j != i && other->spilled && other->stack_slot == to->stack_slot && !remat_value(other)) {
                return true;
            }
        }
        return false;
    }

    if (block_regs[to->assigned] == 0) {
        return false;
    }

    if (block_regs[to->assigned] == 1 && to->assigned == from->assigned) {
        return false;
    }

    return true;
}

/**
 * The first op of block whose id is greater than id, NULL for none. The ids of a block only grow, so it is the first
 * op numbered after id or one the allocator inserted before that one
 */
static linked_node *op_node_after(closure_t *c, basic_block_t *block, int id) {
    if (!c->op_nodes) {
        int count = OP(((basic_block_t *) c->blocks->take[c->blocks->count - 1])->last_op)->id + 1;
        c->op_nodes = mallocz(sizeof(linked_node *) * count);
        c->op_nodes_count = count;
        for (int i = 0; i < c->blocks->count; ++i) {
            basic_block_t *b = c->blocks->take[i];
            int next = OP(linked_first(b->operations))->id; // the ids up to it have their op
            LINKED_FOR(b->operations) {
                for (; next < OP(LINKED_NODE())->id; ++next) {
                    c->op_nodes[next] = LINKED_NODE();
                }
            }
        }
    }
    if (id < OP(linked_first(block->operations))->id) {
        return linked_first(block->operations);
    }
    linked_node *node = id < c->op_nodes_count ? c->op_nodes[id] : NULL;
    while (node && node->prev && OP(node->prev)->id > id) {
        node = node->prev;
    }
    return node;
}

/**
 * 为 is_const_float 的 interval 插入重物化指令，插在 at 之后
 * @param block 目标基本块
 * @param at 重物化指令插在其后的节点
 * @param insert_id 重物化指令的 id
 * @param interval 带有 remat_ops 的 interval
 * @param output 目标操作数 (REG 类型)，为 stack 时不需要写入
 */
static void insert_remat_ops_after(basic_block_t *block, linked_node *at, int insert_id, interval_t *interval,
                                   lir_operand_t *output) {
    interval_t *parent = interval;
    if (parent->parent) {
        parent = parent->parent;
    }
    assert(parent->is_const_float && parent->remat_ops && parent->remat_ops->count > 0);

    if (output->assert_type == LIR_OPERAND_STACK) {
        return;
    }

    assert(output->assert_type == LIR_OPERAND_REG);

    linked_node *last_remat = linked_last(interval->remat_ops);
    LINKED_FOR(interval->remat_ops) {
        lir_op_t *template_op = LINKED_VALUE();
        lir_op_t *new_op = lir_op_new(template_op->code, template_op->first, template_op->second,
                                      (LINKED_NODE() == last_remat) ? output : template_op->output);
        new_op->id = insert_id;
        at = linked_insert_after(block->operations, at, new_op);
    }
}

/**
 * 为 is_const_float 的 interval 插入重物化指令，插在 id 为 insert_id 的指令的最后方
 */
static void insert_remat_ops(closure_t *c, basic_block_t *block, int insert_id, interval_t *interval,
                             lir_operand_t *output) {
    linked_node *node = op_node_after(c, block, insert_id);
    assertf(node, "id=%d notfound in block=%s", insert_id, block->name);
    insert_remat_ops_after(block, node->prev, insert_id, interval, output);
}

/**
 * 同一个 id 可能需要插入多个值，此时按先后顺序插入
 * @param block
 * @param insert_id
 * @param src_i
 * @param dst_i
 */
static void block_insert_mov(closure_t *c, basic_block_t *block, int insert_id, interval_t *src_i, interval_t *dst_i,
                             bool imm_replace, uint8_t resolve_char) {
    // 此时 op->id 大于目标 id, 只要 insert 到 op->id 的前面就行，op->id 的前面也是相同 insert id 的最后方。
    linked_node *node = op_node_after(c, block, insert_id);
    assertf(node, "id=%d notfound in block=%s", insert_id, block->name);
    assert(OP(node)->code != LIR_OPCODE_LABEL);

    // last->id < id < op->id
    lir_operand_t *dst = operand_new(LIR_OPERAND_VAR, dst_i->var);
    lir_operand_t *src = operand_new(LIR_OPERAND_VAR, src_i->var);
    if (imm_replace) {
        var_replace(dst, dst_i);
        var_replace(src, src_i);
    }

    lir_op_t *mov_op = lir_op_move(dst, src);
    mov_op->id = insert_id;
    mov_op->resolve_char = resolve_char;
    mov_op->move_from = src_i->parent ? src_i->parent : src_i;
    mov_op->move_to = dst_i->parent ? dst_i->parent : dst_i;

    bool is_first = block->first_op == node;
    linked_insert_before(block->operations, node, mov_op);
    if (is_first) {
        block->first_op = node->prev;
    }
}

// the index of the last block whose label is not after position: label ids grow with the block order
static int block_at_position(closure_t *c, int position) {
    int low = 0;
    int high = c->blocks->count - 1;
    while (low < high) {
        int mid = low + (high - low + 1) / 2;
        basic_block_t *b = c->blocks->take[mid];
        if (OP(linked_first(b->operations))->id <= position) {
            low = mid;
        } else {
            high = mid - 1;
        }
    }
    return low;
}

static void closure_insert_mov(closure_t *c, int insert_id, interval_t *src_i, interval_t *dst_i) {
    // 这里存在一个边界，应该插在前面，还是插在后面的问题
    basic_block_t *block = c->blocks->take[block_at_position(c, insert_id)];
    assertf(insert_id < OP(block->last_op)->id, "closure=%s cannot find insert id=%d position", c->fndef->symbol_name,
            insert_id);
    assert(OP(linked_first(block->operations))->id != insert_id);
    block_insert_mov(c, block, insert_id, src_i, dst_i, false, '~');
}

static interval_t *operand_interval(closure_t *c, lir_operand_t *operand) {
    if (operand->assert_type == LIR_OPERAND_VAR) {
        lir_var_t *var = operand->value;
        interval_t *interval = interval_of(c, var);
        assertf(interval, "closure=%s var=%s has no interval", c->linkident, var->ident);
        return interval;
    }
    if (operand->assert_type == LIR_OPERAND_REG) {
        // fp and sp are never allocated, some of them are not even in the register table
        reg_t *reg = covert_alloc_reg(operand->value);
        if (!reg || !reg->alloc_id) {
            return NULL;
        }

        interval_t *interval = c->reg_intervals[reg->alloc_id];
        assert(interval);
        return interval;
    }

    return NULL;
}

// 大值在栈顶被优先处理 block_to_stack
static void block_to_depth_stack(ct_stack_t *work_list, basic_block_t *block) {
    // next->next->next
    stack_node *p = work_list->top; // top 指向栈中的下一个可用元素，总是为 NULL
    while (p->next != NULL && ((basic_block_t *) p->next->value)->loop.depth > block->loop.depth) {
        p = p->next;
    }

    // p->next == NULL 或者 p->next 小于等于 当前 block
    // block 插入到 p = 3 -> new = 2 ->  p->next = 2
    stack_node *next_node = p->next;
    // 初始化一个 node
    stack_node *new_node = stack_new_node(block);
    p->next = new_node;
    work_list->count++;

    if (next_node != NULL) {
        new_node->next = next_node;
    }
}

// 优秀的排序从而构造更短更好的 lifetime interval
// 权重越大排序越靠前
// 权重的本质是？或者说权重越大一个基本块？
slice_t *interval_block_order(closure_t *c) {
    loop_detect(c);

    slice_t *order_blocks = slice_new();
    ct_stack_t *work_list = stack_new();
    stack_push(work_list, c->entry);

    while (!stack_empty(work_list)) {
        basic_block_t *block = stack_pop(work_list);
        assertf(block && block->first_op, "block or block->first_op is null");

        slice_push(order_blocks, block);
        block->id = order_blocks->count - 1;

        // 需要计算每一个块的正向前驱的数量
        for (int i = 0; i < block->forward_succs->count; ++i) {
            basic_block_t *succ = block->forward_succs->take[i];
            succ->incoming_forward_count--;
            // 如果一个块的正向进入的节点已经处理完毕了，则将当前块压入到栈中
            if (succ->incoming_forward_count == 0) {
                // sort into work_list by loop.depth, 权重越大越靠前，越先出栈
                block_to_depth_stack(work_list, succ);
            }
        }
    }

    slice_t *old_blocks = c->blocks;
    c->blocks = order_blocks;

    return old_blocks;
}

// the vars live at a point of interval_build, in the order they got there
typedef struct {
    slice_t *vars; // NULL in place of one that is gone, until lives_end
    var_map_t *at; // the index in vars + 1
} lives_t;

static void lives_add(lives_t *lives, lir_var_t *var) {
    void **at = var_map_at(lives->at, var);
    if (!*at) {
        slice_push(lives->vars, var);
        *at = (void *) (intptr_t) lives->vars->count;
    }
}

static void lives_remove(lives_t *lives, lir_var_t *var) {
    void **at = var_map_at(lives->at, var);
    if (*at) {
        lives->vars->take[(intptr_t) *at - 1] = NULL;
        *at = NULL;
    }
}

// vars holds the live vars alone, and at is empty for the next block
static void lives_end(lives_t *lives) {
    int count = 0;
    for (int i = 0; i < lives->vars->count; ++i) {
        lir_var_t *var = lives->vars->take[i];
        if (var) {
            var_map_set(lives->at, var, NULL);
            lives->vars->take[count++] = var;
        }
    }
    lives->vars->count = count;
}

/**
 * 此处的 live 是 live in 的简化形态，只是临时使用，后续的 resolve_data_flow 虽然使用了，但是可能会有问题
 */
void interval_build(closure_t *c) {
    // new_interval for all physical registers
    for (int reg_id = 1; reg_id < alloc_reg_count(); ++reg_id) {
        reg_t *reg = alloc_regs[reg_id];
        interval_t *interval = interval_new(c);
        interval->index = reg_id;
        interval->fixed = true;
        interval->assigned = reg_id;
        assertf(reg->flag & (FLAG(LIR_FLAG_ALLOC_FLOAT) | FLAG(LIR_FLAG_ALLOC_INT)), "reg must be alloc float or int");
        interval->alloc_type = reg->flag & FLAG(LIR_FLAG_ALLOC_FLOAT) ? LIR_FLAG_ALLOC_FLOAT : LIR_FLAG_ALLOC_INT;
        // a register lives from where it is written to where it is read, across blocks like a var
        interval->var = NEW(lir_var_t);
        interval->var->ident = reg->name;
        interval_set(c, interval->var, interval);
        c->reg_intervals[reg_id] = interval;
    }

    // new interval for all virtual registers in closure
    for (int i = 0; i < c->var_defs->count; ++i) {
        lir_var_t *var = c->var_defs->take[i];
        interval_t *interval = interval_new(c);
        interval->var = var;
        interval->alloc_type = type_kind_trans_alloc(var->type.map_imm_kind);
        if (var->flag & FLAG(LIR_FLAG_CONST)) {
            interval->is_const_float = true;
            assert(var->remat_ops);
            interval->remat_ops = var->remat_ops; // 复制 remat_ops
        }

        if (var->must_hint != NULL) {
            reg_t *reg = covert_alloc_reg(var->must_hint);
            //            interval_t *hint_interval = c->reg_intervals[reg->alloc_id];
            //            assert(hint_interval && hint_interval->fixed);
            //            interval->reg_hint = hint_interval;
            // The special type var can directly allocate the register id.
            interval->assigned = reg->alloc_id;
        }

        interval_set(c, var, interval);
    }

    lives_t lives_at = {.at = var_map_new(c)};
    slice_t *operands = slice_new(); // of the op at hand
    var_map_t *has = var_map_new(c); // the last has_mark whose block had the var live in
    int has_mark = 0;
    // 倒序遍历顺序基本块基本块
    for (int i = c->blocks->count - 1; i >= 0; --i) {
        basic_block_t *block = c->blocks->take[i];
        // 计算当前 block 的 lives
        slice_t *lives = slice_new();
        lives_at.vars = lives;

        // 1. calc lives in = union of successor.liveIn for each successor of b
        for (int j = 0; j < block->succs->count; ++j) {
            basic_block_t *succ = block->succs->take[j];
            for (int k = 0; k < succ->alloc_live_in->count; ++k) {
                lir_var_t *var = succ->alloc_live_in->take[k];
                // 同时添加到 table 和 lives 中
                lives_add(&lives_at, var);
            }
        }

        // 2. phi function phi of successors of b do
        for (int j = 0; j < block->succs->count; ++j) {
            basic_block_t *succ_block = block->succs->take[j];
            // first is label
            linked_node *current = linked_first(succ_block->operations)->succ;
            while (current->value != NULL && OP(current)->code == LIR_OPCODE_PHI) {
                lir_op_t *phi_op = OP(current);
                lir_var_t *var = ssa_phi_body_of(phi_op->first->value, succ_block->preds, block);

                lives_add(&lives_at, var);

                current = current->succ;
            }
        }


        int block_from = OP(linked_first(block->operations))->id; // 虽然是 label, 但是同样是为了连续性, 从而可以 merge range
        int block_to = OP(block->last_op)->id + 2; // +2 是为了让 interval lifetime 具有连续性，从而在 add range 时能够进行 merge

        // lives(out) in add full range 遍历所有的 lives(union all succ, so it similar live_out),直接添加跨越整个块到间隔
        // 后续遇到 def 时会缩减长度， add_range 会对 range 进行合并,上面的 +2 是合并的基础
        for (int k = 0; k < lives->count; ++k) {
            lir_var_t *var = lives->take[k];
            interval_t *interval = interval_of(c, var);
            interval_add_range(c, interval, block_from, block_to);
            //            debug_interval_var(interval, "lives_add_all_block_range");
        }

        // 倒序遍历所有块指令添加 use and pos
        linked_node *current = linked_last(block->operations);
        while (current != NULL && current->value != NULL) {
            // 判断是否是 call op,是的话就截断所有物理寄存器
            lir_op_t *op = current->value;

            // phi hint
            if (op->code == LIR_OPCODE_PHI) {
                interval_t *def_interval = operand_interval(c, op->output);
                slice_t *phi_body = op->first->value;
                for (int j = 0; j < phi_body->count; ++j) {
                    lir_var_t *var = phi_body->take[j];
                    interval_t *hint_interval = interval_of(c, var);
                    assertf(hint_interval, "phi body var=%s not build interval", var->ident);
                    // 新定义的 phi interval 优先使用 phi body 中已经分配的寄存器，避免产生冗余的 mov
                    slice_push(def_interval->phi_hints, hint_interval);
                    // and a body var the loop makes for the next round takes the register of the phi, which the
                    // loop header has by then, so the back edge needs no move
                    if (!hint_interval->phi_def && !hint_interval->fixed && hint_interval != def_interval) {
                        hint_interval->phi_def = def_interval;
                    }
                    hint_interval->moved_to = def_interval->moved_to;
                }
            }

            // a call clobbers the caller-saved registers, and every register where values across it stay in memory
            if (lir_op_call(op)) {
                bool keep_callee_saved = interval_keep_callee_saved(c);
                for (int j = 1; j < alloc_reg_count(); ++j) {
                    reg_t *reg = alloc_regs[j];
                    if (keep_callee_saved && (reg->flag & FLAG(LIR_FLAG_CALLEE_SAVED))) {
                        continue;
                    }
                    interval_t *fixed_interval = c->reg_intervals[j];
                    assert(fixed_interval);

                    interval_add_range(c, fixed_interval, op->id, op->id + 1);
                }
            }

            // add reg hint for move
            if (lir_op_mov_hint_like(op)) {
                // amd64 中可能存在破坏 ssa 唯一定值的策略，还不确定是否有其他的影响
                // 72 MOVE 	REG[main.pi_2.s2:xmm4s64] -> REG[main.t_34:xmm6s64]
                // 74 ADD  	REG[main.t_34:xmm6s64], REG[main.t_9.s0:xmm7s64] -> REG[main.t_34:xmm6s64]
                interval_t *first_interval = operand_interval(c, op->first);
                interval_t *output_interval = operand_interval(c, op->output);
                if (first_interval != NULL && output_interval != NULL && first_interval != output_interval) {
                    if (!output_interval->reg_hint && !output_interval->fixed) {
                        output_interval->reg_hint = first_interval;
                    }
                    if (op->code == LIR_OPCODE_MOVE) {
                        first_interval->moved_to = output_interval->fixed ? output_interval : output_interval->moved_to;
                    }
                }
            }

            // interval by output params, so it contain opcode phi
            // 可能存在变量定义却未使用的情况, 此时直接加 op->id, op->id_1 即可
            // ssa 完成后会拿一个 pass 进行不活跃的变量进行清除
            if (op->code == LIR_OPCODE_PHI) {
                operands->count = 0;
                slice_push(operands, op->output);
            } else {
                lir_op_operands(op, FLAG(LIR_OPERAND_VAR) | FLAG(LIR_OPERAND_REG), operands);
            }
            for (int j = 0; j < operands->count; ++j) {
                lir_operand_t *operand = operands->take[j];
                if (!lir_operand_flagged(operand, FLAG(LIR_FLAG_DEF))) {
                    continue;
                }
                interval_t *interval = operand_interval(c, operand);
                if (!interval) {
                    continue;
                }

                // first range 为 null,表示仅定义，后续并未使用(倒叙遍历，所以应该先遇到使用)
                if (interval->first_range == NULL) {
                    interval_add_range(c, interval, op->id, op->id + 1);
                } else {
                    // 范围缩写
                    if (interval->first_range->from < op->id) {
                        interval->first_range->from = op->id;
                    } else {
                        // 同样是仅定义未使用，或者重复定义(reg 情况)
                        interval_add_range(c, interval, op->id, op->id + 1); // 进
                    }
                }

                lives_remove(&lives_at, interval->var);
                if (!interval->fixed) {
                    // coalesce_def_moves makes an op write the register its value is moved to, but it changes no line of
                    // an asm: what a line of one inlined in a fn gives is hinted there
                    if (block->is_asm && !c->fndef->is_asm && interval->moved_to) {
                        interval->reg_hint = interval->moved_to;
                    }
                    assertf(operand->assert_type == LIR_OPERAND_VAR, "only var has use positions");
                    interval_add_use_pos(c, interval, op->id, alloc_kind_of_def(c, op, operand->value));
                }
            }

            // phi body 中到 var 已经在上面通过 live 到形式补充了 range, 这里不需要重复操作了
            if (op->code == LIR_OPCODE_PHI) {
                current = current->prev;
                continue;
            }

            for (int j = 0; j < operands->count; ++j) {
                lir_operand_t *operand = operands->take[j];
                if (!lir_operand_flagged(operand, FLAG(LIR_FLAG_USE))) {
                    continue;
                }
                interval_t *interval = operand_interval(c, operand);
                if (!interval) { // 某些 fixed interval 无法构建 interval, 比如 ah 寄存器
                    continue;
                }
                // 添加基于 block from 的 range
                interval_add_range(c, interval, block_from, op->id);

                // phi body 一定是在当前 block 的起始位置,上面已经进行了特殊处理 merge live，所以这里不需要添加 live
                // 在当前块中使用，但是没有在当前块中定义，则必定是入口活跃的
                lives_add(&lives_at, interval->var);
                if (!interval->fixed) {
                    assertf(operand->assert_type == LIR_OPERAND_VAR, "only var has use positions");
                    interval_add_use_pos(c, interval, op->id, alloc_kind_of_use(c, op, operand->value));
                }
            }

            current = current->prev;
        }

        // lives in 中不能包含 phi output
        current = linked_first(block->operations)->succ;
        while (current->value != NULL && OP(current)->code == LIR_OPCODE_PHI) {
            lir_op_t *op = OP(current);

            lir_var_t *var = op->output->value;
            lives_remove(&lives_at, var);
            current = current->succ;
        }
        lives_end(&lives_at);

        /**
         * 由于采取了倒序遍历的方式，loop end 已经被遍历过了，但是 header 却还没有被处理。
         * 为 for 循环中的变量添加跨越整个声明周期的环境变量
         */
        if (block->loop.header) {
            for (int j = 0; j < block->loop_ends->count; ++j) {
                basic_block_t *end = block->loop_ends->take[j];
                for (int k = 0; k < lives->count; ++k) {
                    // 在循环头中定义的变量添加跨越整个循环的生命周期
                    lir_var_t *var = lives->take[k];
                    interval_t *interval = interval_of(c, var);
                    interval_add_range(c, interval, block_from, OP(end->last_op)->id + 2);
                    //                    debug_interval_var(interval, "loop header add");
                }
            }
        }
        block->alloc_live_in = lives;

        // a var live in at a loop header lives through the whole loop (above it only got the ranges), but the blocks of
        // the loop body were handled before the header and their alloc_live_in lacks it. resolve_data_flow reads
        // alloc_live_in for the spills and loads on the edges: without it (ssa_live_in only has the vars from before
        // ssa, not those lower adds) a var spilled on some paths of the loop gets no store on the edges of the others,
        // and the load on the back edge reads a slot nothing wrote.
        if (block->loop.header) {
            int loop_index = block->loop.index;
            for (int j = 0; j < c->blocks->count; ++j) {
                basic_block_t *inner = c->blocks->take[j];
                if (inner == block || !inner->alloc_live_in || !inner->loop.index_map[loop_index]) {
                    continue;
                }
                has_mark++;
                for (int k = 0; k < inner->alloc_live_in->count; ++k) {
                    var_map_set(has, inner->alloc_live_in->take[k], (void *) (intptr_t) has_mark);
                }
                for (int k = 0; k < lives->count; ++k) {
                    lir_var_t *var = lives->take[k];
                    if (var_map_count(has, var) != has_mark) {
                        var_map_set(has, var, (void *) (intptr_t) has_mark);
                        slice_push(inner->alloc_live_in, var);
                    }
                }
            }
        }
    }
}

interval_t *interval_new(closure_t *c) {
    interval_t *i = malloc(sizeof(interval_t));
    memset(i, 0, sizeof(interval_t));
    i->ranges = linked_new();
    i->use_pos_list = linked_new();
    i->children = linked_new();
    i->phi_hints = slice_new();
    i->stack_slot = NEW(int64_t);
    *i->stack_slot = 0;
    i->spilled = false;
    i->fixed = false;
    i->parent = NULL;
    i->index = c->interval_count++; // 基于 closure_t 做自增 id 即可
    return i;
}

static inline bool range_covered(interval_range_t *range, int position, bool is_input) {
    if (is_input) {
        position -= 1;
    }

    // range to 不包含在 range 里面
    return range->from <= position && position < range->to;
}

bool interval_expired(interval_t *i, int position, bool is_input) {
    if (is_input) {
        position -= 1;
    }

    int last_to = i->last_range->to; // interval < last_to
    // 由于 interval < last_to, 所以 position == last_to 时，interval 已经开始 expired 了
    return position >= last_to;
}

// the first range of i that ends after position. allocate_walk asks at positions that only grow, so a search goes on
// from where the last one stopped and the walk passes each range once; an earlier position starts from the first range
static linked_node *walk_range_at(interval_t *i, int position) {
    linked_node *node = i->walk_range;
    if (!node || position < i->walk_pos) {
        node = linked_first(i->ranges);
    }
    while (node->value && ((interval_range_t *) node->value)->to <= position) {
        node = node->succ;
    }
    i->walk_range = node;
    i->walk_pos = position;
    return node;
}

/**
 * Whether i covers position, for allocate_walk, whose positions only grow. next is the first position where that is
 * not so any more: the end of the range that covers it, or the start of the next one, 0 when i ends before position
 */
bool interval_covered_walk(interval_t *i, int position, int *next) {
    linked_node *node = walk_range_at(i, position);
    interval_range_t *range = node->value;
    if (!range) {
        *next = 0;
        return false;
    }
    bool covered = range->from <= position;
    *next = covered ? range->to : range->from;
    return covered;
}

/**
 * How far a register is free that is taken at position again. The label of a block is no place for a move: free up to
 * the moves before the branch of the block before it
 */
int interval_free_until(closure_t *c, int position) {
    assert(position > 0);
    if (!c->label_blocks) {
        int blocks = c->blocks->count;
        c->label_blocks_count = OP(linked_first(((basic_block_t *) c->blocks->take[blocks - 1])->operations))->id + 1;
        c->label_blocks = mallocz(sizeof(int) * c->label_blocks_count);
        for (int i = 0; i < blocks; ++i) {
            basic_block_t *b = c->blocks->take[i];
            c->label_blocks[OP(linked_first(b->operations))->id] = i;
        }
    }
    int label_block = position < c->label_blocks_count ? c->label_blocks[position] : 0;
    if (label_block == 0) {
        return position;
    }
    basic_block_t *b = c->blocks->take[label_block - 1];
    if (b->succs->count == 1) {
        return OP(b->last_op)->id - 1; // 插入在 branch 之前即可
    }
    assert(b->succs->count == 2); // 存在两个 branch 语句，所以需要 - 3
    return OP(b->last_op)->id - 3;
}

bool interval_covered(interval_t *i, int position, bool is_input) {
    if (i->ranges->count == 0) {
        return false;
    }

    // 提前调整 position，避免在每次 range_covered 调用中重复计算
    //    int adjust_position = is_input ? position - 1 : position;
    // to_offset 增加 input 的覆盖率
    int to_offset = is_input ? 1 : 0;

    if (position > (i->last_range->to + to_offset) || position < i->first_range->from) {
        return false;
    }

    // 对于单个range的常见情况进行优化
    if (i->ranges->count == 1) {
        return i->first_range->from <= position && position < (i->first_range->to + to_offset);
    }

    // 计算 position 与区间范围的相对位置
    int range_span = i->last_range->to - i->first_range->from;
    int pos_offset = position - i->first_range->from;

    // 如果 position 更靠近区间结尾，则从尾部开始查找
    if (pos_offset > range_span / 2) {
        linked_node *current = linked_last(i->ranges);
        while (current->value != NULL) {
            interval_range_t *range = current->value;

            if (range->from <= position && position < (range->to + to_offset)) {
                return true;
            }

            // 如果当前 range 的 to 已经小于 position，可以提前结束搜索
            if ((range->to + to_offset) <= position) {
                return false;
            }

            current = current->prev;
        }
    } else {
        // 从头部开始查找
        linked_node *current = linked_first(i->ranges);
        while (current->value != NULL) {
            interval_range_t *range = current->value;

            if (range->from <= position && position < (range->to + to_offset)) {
                return true;
            }

            // 如果当前 range 的 from 已经大于 position，可以提前结束搜索
            if (range->from > position) {
                return false;
            }

            current = current->succ;
        }
    }
    return false;
}


bool interval_is_intersect(interval_t *current, interval_t *select) {
    assertf(select->ranges->count > 0, "select interval=%d not ranges, cannot calc intersection", select->index);
    assertf(select->last_range->to > current->first_range->from, "select interval=%d is expired", select->index);

    int position = current->first_range->from;
    while (position < current->last_range->to) {
        if (interval_covered(select, position, false)) {
            return true;
        }
        position++;
    }

    return false;
}

/**
 *
 * 计算两个 interval 在 current first_range from 之后的首个重合点
 * 1. 如果重合则返回第一个重合的点(需要在 current->first_range.from 之后)
 * 2. 如果遍历到 current->last_to 都不重合则继续像后遍历，直到遇到第一被 select interface cover 位置(这个位置需要在 current->first_range_from 之后)
 * 3. 仅处于 active 或者 inactive 中到 interval 才会调用该函数
 * @param current
 * @param select
 * @return
 */
int interval_next_intersect(closure_t *c, interval_t *current, interval_t *select) {
    assert(select->ranges->count > 0);
    assert(select->last_range->to > current->first_range->from);

    int current_first_from = current->first_range->from; // first_from 指向 range 的开头
    int current_last_to = current->last_range->to; // first_from 指向 range 的开头

    int result = -1;
    int select_first_cover = -1;

    linked_node *current_node = linked_first(current->ranges);
    // the ranges of select that end before current starts can neither meet current nor be its first cover
    linked_node *select_node = walk_range_at(select, current_first_from);

    while (current_node && current_node->value && select_node && select_node->value) {
        interval_range_t *current_range = current_node->value;
        interval_range_t *select_range = select_node->value;

        // 记录 select range 在 current 之后的首个位置
        // 情况 1: ok
        // select               ---
        // current ---
        // 情况 2: no, 但是不应该会出现这种情况，这种情况 select 不会在 active/inactive 中
        // select ---
        // current        ---
        if (select_first_cover == -1 && select_range->from > current_first_from) {
            select_first_cover = select_range->from;
        }

        // 检查是否有交集
        if (current_range->from < select_range->to && select_range->from < current_range->to) {
            // 有交集，取交集的起始点
            result = max(current_range->from, select_range->from);
            goto END;
        }

        if (select_range->from > current_last_to) {
            result = select_range->from;
            goto END;
        } else if (select_range->from == current_last_to) {
            if (select_range->to > select_range->from + 1) {
                result = select_range->from + 1;
                goto END;
            }

            linked_node *next_select_node = select_node->succ;
            if (next_select_node->value) {
                interval_range_t *next_select_range = next_select_node->value;
                assert(next_select_range->from > current_last_to);
                return next_select_range->from;
            }
        }

        // 移动指针
        if (current_range->to <= select_range->from) {
            // current_range 在 select_range 之前，移动 current 指针
            current_node = current_node->succ;
        } else {
            select_node = select_node->succ;
        }
    }

    assert(select_first_cover != -1);

    // 没有交集，返回 select_first_cover
    result = select_first_cover;
END:

    // 此时应该返回 select 大于 current->first_range->from 的首个 cover select 的节点
    // 因为即使没有交集，该寄存器的最大空闲时间也是到这个节点
    // current ---              ----
    // select         ---
    assert(result > 0);

    // result 位于 label 时，这是一个不可用位置，所以增加其覆盖范围。便于更加正确的计算 reg 的生命周期
    // 计算交集的时候刻意避免了 before = label 的位置
    // 在 before 之前找到一个合适的位置进行溢出。这里直接向前推断到
    return interval_free_until(c, result);
}

/**
 * - 不能在边界进行切分，会导致 resolve_data_flow 检测边界异常插入重复的 mov
 * - 不要在 for 循环内部的 block 中进行切分, 循环中的 live_in 计算是完整的, 如果循环中存在 call 指令导致 break 所有寄存器，则没有必要进行循环提取操作
 * @param c
 * @param interval
 * @param before
 * @return
 */
int interval_find_optimal_split_pos(closure_t *c, interval_t *current, int before) {
    // 如果 before 是对应的 op_id 是 label，则直接选择 before, before - 1 是一个无法使用的中间地带
    // 计算交集的时候刻意避免了 before = label 的位置
    // 在 before 之前找到一个合适的位置进行溢出。这里直接向前推断到, 假如 label = 10, before = 11, 此时只能插入到更加前面。
    int before_block = block_at_position(c, before);
    int before_label = OP(linked_first(((basic_block_t *) c->blocks->take[before_block])->operations))->id;
    if (before_label == before || before_label == before - 1) {
        assert(before_block > 0);
        basic_block_t *b = c->blocks->take[before_block - 1];
        if (b->succs->count == 1) {
            return OP(b->last_op)->id - 1; // 插入在 branch 之前即可
        } else {
            assert(b->succs->count == 2); // 存在两个 branch 语句，所以需要 - 3
            return OP(b->last_op)->id - 3;
        }
    }

    int id = before - 1;

    // 检查默认切分点是否在循环中，如果是则尝试找到循环外的切分点
    use_pos_t *first = first_use_pos(current, 0);
    if (!first || first->value >= before) {
        return id;
    }
    int first_use = first->value;

    // the split goes after every use before `before`, a use left behind it falls into the spilled child and is
    // loaded again at a position the allocator has already passed
    int last_use = first_use;
    LINKED_FOR(current->use_pos_list) {
        use_pos_t *u = LINKED_VALUE();
        if (u->value < before && u->value > last_use) {
            last_use = u->value;
        }
    }

    // 找到 id 所在的 block
    int i = block_at_position(c, id);
    basic_block_t *b = c->blocks->take[i];
    assert(id <= OP(b->last_op)->id);

    // 如果该 block 不在循环中，直接使用默认 id
    if (b->loop.depth == 0) {
        return id;
    }

    // 如果循环中存在 call 指令导致 break 所有寄存器，则没有必要进行循环提取操作
    int loop_index = b->loop.index;
    if (loop_index >= 0 && !current->is_const_float) { // const_float 依旧提取到循环的外部
        basic_block_t *header = c->loop_headers->take[loop_index];
        if (header->loop.has_call) {
            return id;
        }
    }

    // 默认切分点在循环中，尝试在 last_use 之后、before 之前找到一个循环外的位置
    // else the block of the least loop depth there, so that the move runs once an iteration of an outer loop
    // and not once an iteration of the inner one
    int best = id;
    uint8_t best_depth = b->loop.depth;
    for (int j = i; j >= 0; --j) {
        basic_block_t *candidate = c->blocks->take[j];
        // 跳过循环内的 block
        if (candidate->loop.depth >= best_depth) {
            continue;
        }

        int candidate_end = OP(candidate->last_op)->id;
        lir_op_t *candidate_label = linked_first(candidate->operations)->value;

        // 检查候选 block 是否在有效范围内 [last_use, before)
        if (candidate_end <= last_use) {
            // 候选 block 在 last_use 之前，无效, and so are those before it
            break;
        }
        if (candidate_label->id >= before) {
            // 候选 block 在 before 之后，无效
            continue;
        }

        // 找到一个循环外的有效 block，计算切分位置
        int split_pos;
        if (candidate->succs->count == 1) {
            split_pos = candidate_end - 1; // 插入在 branch 之前
        } else if (candidate->succs->count == 2) {
            split_pos = candidate_end - 3; // 存在两个 branch 语句
        } else {
            continue; // a block that returns
        }

        // 确保切分位置在有效范围内
        if (split_pos > last_use && split_pos < before) {
            if (candidate->loop.depth == 0) {
                return split_pos;
            }
            best = split_pos;
            best_depth = candidate->loop.depth;
        }
    }

    // 没有找到循环外的有效位置，使用默认 id
    return best;
}

/**
 * add range 总是基于 block_from ~ input.id,
 * 且从后往前遍历，所以只需要根据 to 和 first_from 比较，就能判断出是否重叠
 * @param c
 * @param i
 * @param from
 * @param to
 */
void interval_add_range(closure_t *c, interval_t *i, int from, int to) {
    assert(from <= to);
    i->walk_range = NULL;

    if (linked_empty(i->ranges)) {
        interval_range_t *range = NEW(interval_range_t);
        range->from = from;
        range->to = to;
        linked_push(i->ranges, range);
        i->first_range = range;
        i->last_range = range;
        return;
    }

    if (i->first_range->from <= to) {
        // form 选小的， to 选大的
        if (from < i->first_range->from) {
            i->first_range->from = from;
        }
        if (to > i->first_range->to) {
            i->first_range->to = to;

            // to 可能跨越了多个 range
            linked_node *current = linked_first(i->ranges)->succ;
            while (current->value && ((interval_range_t *) current->value)->from <= to) {
                interval_range_t *current_interval = current->value;
                // current_interval->to 可能也小于 to, 所以这里不能随意覆盖
                if (current_interval->to > i->first_range->to) {
                    i->first_range->to = current_interval->to;
                }

                linked_remove(i->ranges, current);

                current = current->succ;
            }
            // 重新计算 last range
            i->last_range = linked_last(i->ranges)->value;
        }
    } else {
        // 新的 range 和 旧的 range 无交集
        // 不重叠,则 range 插入到 ranges 的最前面
        interval_range_t *range = NEW(interval_range_t);
        range->from = from;
        range->to = to;

        linked_insert_before(i->ranges, NULL, range);
        i->first_range = range;
        if (i->ranges->count == 1) {
            i->last_range = range;
        }
    }
}

/**
 * 按从小到大排序
 * @param c
 * @param i
 * @param position
 * @param kind
 */
void interval_add_use_pos(closure_t *c, interval_t *i, int position, alloc_kind_e kind) {
    linked_t *pos_list = i->use_pos_list;

    use_pos_t *new_pos = NEW(use_pos_t);
    new_pos->kind = kind;
    new_pos->value = position;
    if (linked_empty(pos_list)) {
        linked_push(pos_list, new_pos);
        return;
    }

    // an op that reads a var twice (`SNE y, y`) gives it two uses at one position: a must use goes first among them, so
    // the first use at a position is the strongest one (first_use_pos sees that the register is needed there)
    linked_node *current = linked_first(pos_list);
    while (current->value != NULL && (((use_pos_t *) current->value)->value < position ||
                                      (((use_pos_t *) current->value)->value == position && kind != ALLOC_KIND_MUST))) {
        current = current->succ;
    }

    linked_insert_before(pos_list, current, new_pos);
}


static int interval_segment_next_use_position(interval_t *i, int after_position) {
    linked_t *pos_list = i->use_pos_list;

    LINKED_FOR(pos_list) {
        use_pos_t *current_pos = LINKED_VALUE();
        if (current_pos->value > after_position) {
            return current_pos->value;
        }
    }
    return 0;
}

/**
 * Return the earliest use position after `after_position` across an interval
 * and all of its split children. Split segments may use different registers,
 * but they still represent the same logical value. Blocked register
 * allocation needs the complete next-use information to choose a victim.
 */
int interval_next_use_position(interval_t *i, int after_position) {
    interval_t *parent = i->parent ? i->parent : i;
    int result = interval_segment_next_use_position(parent, after_position);

    LINKED_FOR(parent->children) {
        interval_t *child = LINKED_VALUE();
        int position = interval_segment_next_use_position(child, after_position);
        if (position > 0 && (result == 0 || position < result)) {
            result = position;
        }
    }

    return result;
}

/**
 * 从 position 将 interval 分成两端，多个 child interval 在一个 list 中，而不是多级 list
 * 如果 position 被 range cover, 则对 range 进行切分
 * child 的 register_hint 指向 parent
 *
 * 需要判断 position 是否在 hole 位置，例如下面这种情况，产生了 hole (传统非 ssa 形式)
 * 10 x -> a
 * 12 a -> x
 * 14 a -> x
 * ...
 * 60 x -> a
 * 62 a -> x
 *
 * 所以如果 position 在 interval 的 hole(包含 to) 中, 那就不需要进行任何额外的 mov 操作。
 * ssa 中面临的则是 if 条件产生的 hole, 同样也不需要处理 mov, resolve_data_flow 会处理这种情况
 * @param c
 * @param i
 * @param position
 */
interval_t *interval_split_at(closure_t *c, interval_t *i, int position) {
    assert(position < i->last_range->to);
    assert(position > i->first_range->from);
    assert(i->var);

    interval_t *child = interval_new_child(c, i);

    // 将 child 加入 parent 的 children 中,
    interval_t *parent = i;
    if (parent->parent) {
        parent = parent->parent;
        // i 此时存在 parent,因为是从 i 中分割出来的，所以需要插入到 i 对应到 node 的后方
        if (linked_empty(parent->children)) {
            linked_push(parent->children, child);
        } else {
            LINKED_FOR(parent->children) {
                interval_t *current = LINKED_VALUE();
                if (current->index == i->index) {
                    linked_insert_after(parent->children, LINKED_NODE(), child);
                    break;
                }
            }
        }
    } else {
        // 如果 i 就是 parent?
        // child 从 i 中刚刚分割出来都，那么其 last->rang->to 一定会大于 exists children 中都任意值
        // 所以这里只需要将 child 插入到 parent->children 都最前面即可 都最前面
        linked_insert_before(parent->children, NULL, child);
    }


    bool need_mov = false;
    linked_t *left_ranges = linked_new();
    linked_t *right_ranges = linked_new();
    LINKED_FOR(i->ranges) {
        interval_range_t *range = LINKED_VALUE();

        // covered
        if (range_covered(range, position, false)) {
            need_mov = true;
        }

        if (range->to <= position) {
            linked_push(left_ranges, range);
        } else if (range->from >= position) {
            // 必定在右边
            linked_push(right_ranges, range);
        } else {
            // 新建的丢到右边
            interval_range_t *new_range = NEW(interval_range_t);
            new_range->from = position;
            new_range->to = range->to;
            linked_push(right_ranges, new_range);

            // from < position < to
            range->to = position; // 截短丢到左边
            linked_push(left_ranges, range);
        }
    }
    i->ranges = left_ranges;
    i->walk_range = NULL;
    i->first_range = linked_first(i->ranges)->value;
    i->last_range = linked_last(i->ranges)->value;

    child->ranges = right_ranges;
    child->walk_range = NULL;
    child->first_range = linked_first(child->ranges)->value;
    child->last_range = linked_last(child->ranges)->value;

    // 划分 position
    LINKED_FOR(i->use_pos_list) {
        use_pos_t *pos = LINKED_VALUE();
        if (pos->value <= position) {
            continue;
        }

        // pos->value >= position, pos 和其之后的 pos 都需要加入到 new child 中
        child->use_pos_list = linked_split(i->use_pos_list, LINKED_NODE());
        break;
    }

    if (need_mov) {
        // mov id = position - 1
        // 此时 child 还没有确定是分配寄存器还是溢出, 后续 replace 的时候如果识别到是相同的寄存器，进行移除操作即可
        closure_insert_mov(c, position, i, child);
    }

    return child;
}

/**
 * A slot of size bytes in the frame, its offset from the frame top
 */
static int64_t frame_slot_new(closure_t *c, uint64_t size, bool is_ptr) {
    // a slot of #naked asm would be addressed through the frame of its caller
    if (c->fndef->is_naked) {
        c->module->rel_path = c->fndef->rel_path;
        dump_errorf(c->module, CT_STAGE_REG_ALLOC, c->fndef->line, c->fndef->column,
                    "#naked asm '%s' runs out of registers", c->fndef->fn_name);
    }

    // 由于栈是从高向低增长的，所以需要先预留 size, a ymm or zmm slot is read and written unaligned, 16 bytes is enough
    uint64_t align = size > OWORD ? OWORD : size;
    c->stack_offset += size;
    c->stack_offset = align_up(c->stack_offset, align);

    // bitmap size
    uint64_t bit_index = (c->stack_offset - 1) / POINTER_SIZE;
    bitmap_grow_set(c->stack_gc_bits, bit_index, is_ptr);

    return -c->stack_offset; // 取负数，一般栈都是高往低向下增长
}

static lir_operand_t *frame_slot_operand(int64_t slot, int64_t offset, uint8_t size, type_kind kind) {
    lir_stack_t *stack = NEW(lir_stack_t);
    stack->slot = slot + offset;
    stack->size = size;
    stack->kind = kind;
    lir_operand_t *operand = operand_new(LIR_OPERAND_STACK, stack);
    operand->size = size;
    return operand;
}

static type_kind uint_kind_of_size(uint8_t size) {
    return size == BYTE ? TYPE_UINT8 : size == WORD ? TYPE_UINT16 : size == DWORD ? TYPE_UINT32 : TYPE_UINT64;
}

static void taken_mark(closure_t *c, interval_t *i, uint8_t alloc_id) {
    LINKED_FOR(i->ranges) {
        interval_range_t *range = LINKED_VALUE();
        for (int id = range->from; id <= range->to && id < c->reg_taken_count; ++id) {
            c->reg_taken[id] |= (uint64_t) 1 << alloc_id;
        }
    }
}

/**
 * The allocation ids an interval holds at id, the intervals do not change after the allocation, so they are marked
 * once for every id
 */
static uint64_t interval_taken_at(closure_t *c, int id) {
    if (!c->reg_taken) {
        assert(alloc_reg_count() <= 64);
        int count = 0;
        for (int i = 0; i < c->blocks->count; ++i) {
            basic_block_t *block = c->blocks->take[i];
            LINKED_FOR(block->operations) {
                lir_op_t *op = LINKED_VALUE();
                count = op->id >= count ? op->id + 1 : count;
            }
        }
        c->reg_taken_count = count;
        c->reg_taken = mallocz(sizeof(uint64_t) * count);

        for (int reg_id = 1; reg_id < alloc_reg_count(); ++reg_id) {
            taken_mark(c, c->reg_intervals[reg_id], reg_id);
        }

        for (int j = 0; j < c->var_defs->count; ++j) {
            lir_var_t *var = c->var_defs->take[j];
            interval_t *parent = interval_of(c, var);
            interval_t *i = parent;
            linked_node *child = linked_first(parent->children);
            while (i) {
                if (i->assigned) {
                    taken_mark(c, i, i->assigned);
                }
                i = child->value;
                child = child->succ;
            }
        }
    }

    assert(id < c->reg_taken_count);
    return c->reg_taken[id];
}

static uint64_t op_regs_taken(lir_op_t *op) {
    uint64_t taken = op->held_regs;
    slice_t *regs = extract_all_operands(op, FLAG(LIR_OPERAND_REG));
    for (int j = 0; j < regs->count; ++j) {
        reg_t *whole = covert_alloc_reg(((lir_operand_t *) regs->take[j])->value);
        if (whole) {
            taken |= (uint64_t) 1 << whole->alloc_id;
        }
    }
    return taken;
}

// an interval holds a value in reg at id
bool reg_held_at(closure_t *c, reg_t *reg, int id) {
    reg_t *whole = covert_alloc_reg(reg);
    return whole && (interval_taken_at(c, id) >> whole->alloc_id & 1);
}

/**
 * The allocation ids that hold something at id: an interval covers id in them or an op at id reads or writes them
 */
static uint64_t reg_taken_at(closure_t *c, basic_block_t *block, int id) {
    uint64_t taken = interval_taken_at(c, id);
    LINKED_FOR(block->operations) {
        lir_op_t *op = LINKED_VALUE();
        if (op->id == id) {
            taken |= op_regs_taken(op);
        }
    }
    return taken;
}

/**
 * A register of alloc_type that holds nothing at id. NULL when every one is taken
 */
static reg_t *free_reg_at(closure_t *c, basic_block_t *block, int id, lir_flag_t alloc_type) {
    uint64_t taken = reg_taken_at(c, block, id);
    for (int reg_id = 1; reg_id < alloc_reg_count(); ++reg_id) {
        reg_t *reg = alloc_regs[reg_id];
        if (!(taken >> reg_id & 1) && reg->flag & FLAG(alloc_type)) {
            return reg;
        }
    }
    return NULL;
}

// a scratch is free to write: a caller-saved register, or a callee-saved one the function saves anyway
static bool scratch_candidate(closure_t *c, reg_t *reg, lir_flag_t alloc_type) {
    if (!(reg->flag & FLAG(alloc_type))) {
        return false;
    }
    if (!(reg->flag & FLAG(LIR_FLAG_CALLEE_SAVED))) {
        return true;
    }
    for (int i = 0; i < c->callee_saved->count; ++i) {
        reg_t *saved = c->callee_saved->take[i];
        if (saved->index == reg->index && saved->flag & FLAG(alloc_type)) {
            return true;
        }
    }
    return false;
}

void scratch_begin(closure_t *c, basic_block_t *block, lir_op_t *op) {
    c->scratch_block = block;
    c->scratch_op = op;
    c->scratch_taken_known = false;
    memset(c->scratch, 0, sizeof(c->scratch));
    memset(c->scratch_lent, 0, sizeof(c->scratch_lent));
}

/**
 * The n-th scratch register of alloc_type for the op native generates, the same one each time it is asked: a register
 * that holds nothing at the op. When every one holds something, a register the op does not name lends itself, its
 * value waits in a cell of c->lend_slot from before the op to after it
 */
reg_t *scratch_reg(closure_t *c, lir_flag_t alloc_type, int n) {
    bool is_float = alloc_type == LIR_FLAG_ALLOC_FLOAT;
    if (c->scratch[is_float][n]) {
        return c->scratch[is_float][n];
    }

    if (!c->scratch_taken_known) {
        c->scratch_taken = reg_taken_at(c, c->scratch_block, c->scratch_op->id);
        c->scratch_taken_known = true;
    }

    uint64_t scratches = 0;
    for (int f = 0; f < 2; ++f) {
        for (int k = 0; k < 2; ++k) {
            if (c->scratch[f][k]) {
                scratches |= (uint64_t) 1 << c->scratch[f][k]->alloc_id;
            }
        }
    }

    reg_t *result = NULL;
    for (int reg_id = 1; reg_id < alloc_reg_count() && !result; ++reg_id) {
        if (!((c->scratch_taken | scratches) >> reg_id & 1) && scratch_candidate(c, alloc_regs[reg_id], alloc_type)) {
            result = alloc_regs[reg_id];
        }
    }

    if (!result) {
        uint64_t named = op_regs_taken(c->scratch_op) | scratches;
        for (int reg_id = 1; reg_id < alloc_reg_count() && !result; ++reg_id) {
            if (!(named >> reg_id & 1) && scratch_candidate(c, alloc_regs[reg_id], alloc_type)) {
                result = alloc_regs[reg_id];
            }
        }
        assert(result);
        c->scratch_lent[is_float][n] = true;
        c->lend_missing = c->lend_missing || !c->lend_slot;
    }

    c->scratch[is_float][n] = result;
    return result;
}

/**
 * The slot of the cell where the n-th scratch of its kind waits while it is lent
 */
int64_t lend_cell(closure_t *c, bool is_float, int n) {
    return c->lend_slot + OWORD * (is_float * 2 + n);
}

// the cells native lends through, the last slot of the frame, next to the callee-saved registers above sp
void lend_slot_new(closure_t *c) {
    c->lend_slot = frame_slot_new(c, 4 * OWORD, false);
}

/**
 * spill slot，清空 assign
 * 所有 slit_child 本质上是一个 var, 所以都溢出到同一个 stack_slot（存储在_canonical_spill_slot中）
 * @param i
 */
void interval_spill_slot(closure_t *c, interval_t *i) {
    assert(i->stack_slot);

    i->assigned = 0;
    i->spilled = true;

    // 可重物化的常量不需要分配栈空间, nor does any part of one: a spilled part is computed again where it is read
    if (remat_value(i)) {
        return;
    }

    if (*i->stack_slot != 0) {
        // 已经分配了 slot 了
        return;
    }

    // struct 和 array 在 var 栈只真用 8byte 指针
    uint64_t size = type_value_size(i->var->type);
    assertf(size <= ZWORD && size > 0, "type %s size %d exception", type_format(i->var->type), size);
    *i->stack_slot = frame_slot_new(c, size, type_is_pointer_heap(i->var->type));
}

/**
 * use_positions 是否包含 kind > 0 的position, 有则返回 use_position，否则返回 NULL
 * @param i
 * @return
 */
use_pos_t *interval_must_reg_pos(interval_t *i) {
    LINKED_FOR(i->use_pos_list) {
        use_pos_t *pos = LINKED_VALUE();
        if (pos->kind == ALLOC_KIND_MUST) {
            return pos;
        }
    }
    return NULL;
}

/**
 * @param i
 * @return
 */
use_pos_t *interval_must_stack_pos(interval_t *i) {
    LINKED_FOR(i->use_pos_list) {
        use_pos_t *pos = LINKED_VALUE();
        if (pos->kind == ALLOC_KIND_STACK) {
            return pos;
        }
    }
    return NULL;
}


/**
 * linear scan 中将 block 当成是线性块处理，但是实际上 block 是个图，resolve_data_flow 的作用就是以图的角度将缺失的 edge 进行关联
 * @param c
 */
void resolve_data_flow(closure_t *c) {
    var_map_t *seen = var_map_new(c); // the last edge that had the var in live_in
    var_map_t *used = var_map_new(c); // the last edge whose first op reads the var
    var_map_t *moves = var_map_new(c); // the interval of a var that is not in one place all its life
    for (int i = 0; i < c->var_defs->count; ++i) {
        lir_var_t *var = c->var_defs->take[i];
        interval_t *interval = interval_of(c, var);
        if (!linked_empty(interval->children) || (!interval->assigned && !interval->spilled)) {
            var_map_set(moves, var, interval);
        }
    }
    intptr_t edge = 0;
    slice_t *live_in = slice_new();
    slice_t *vars = slice_new();
    SLICE_FOR(c->blocks) {
        basic_block_t *from = SLICE_VALUE(c->blocks);
        for (int i = 0; i < from->succs->count; ++i) {
            basic_block_t *to = from->succs->take[i];

            resolver_t r = {
                    .from_list = slice_new(),
                    .to_list = slice_new(),
                    .insert_block = NULL,
                    .insert_id = 0,
            };

            edge++;
            live_in->count = 0;
            slice_t *lists[2] = {to->ssa_live_in, to->alloc_live_in};
            for (int k = 0; k < 2; ++k) {
                for (int j = 0; j < lists[k]->count; ++j) {
                    lir_var_t *var = lists[k]->take[j];
                    // phi 导致原始 live_in 存在未命名的 interval, 直接跳过就行
                    if (var_map_get(moves, var) && var_map_count(seen, var) != edge) {
                        var_map_set(seen, var, (void *) edge);
                        slice_push(live_in, var);
                    }
                }
            }

            lir_op_vars(to->first_op->value, LIR_FLAG_USE | LIR_FLAG_DEF, vars);
            for (int k = 0; k < vars->count; ++k) {
                lir_var_t *var = vars->take[k];
                if (var->flag & FLAG(LIR_FLAG_USE)) {
                    var_map_set(used, var, (void *) edge);
                }
            }

            // to 入口活跃则可能存在对同一个变量在进入到当前块之前就已经存在了，所以可能会进行 spill/reload
            // for each interval it live at begin of successor do ? 怎么拿这样的 interval? 最简单办法是通过 live
            // live not contain phi def interval, 这里使用的 live in 是 ssa 计算的 live in, 相较于 interval build 中的 live in 更加的完整
            // 所以这里的 var 对应的 interval 可以无法找到和 form 对应的 interval, 只是直接跳过即可
            for (int j = 0; j < live_in->count; ++j) {
                lir_var_t *var = live_in->take[j];
                interval_t *parent_interval = var_map_get(moves, var);

                // 判断是否在 form->to edge 最终的 interval, from->last_op 总是 BAL 指令  TODO 是否需要 last_op + 1?
                interval_t *from_interval = _interval_child_at(parent_interval, OP(from->last_op)->id + 1, false);
                if (!from_interval) { // interval 在当前 edge 中并不活跃
                    continue;
                }

                //  如果 live var interval 刚好是在 to->first_op 中到 use 作为声明周期到则需要特殊处理
                // from->last_op 不需要担心这个问题，其总是 branch op
                bool is_use = var_map_count(used, var) == edge;

                lir_op_t *first_op = OP(linked_first(to->operations));
                interval_t *to_interval = _interval_child_at(parent_interval, first_op->id, is_use);
                if (!to_interval) {
                    continue;
                }

                // 因为 from 和 interval 是相连接的 edge,
                // 如果from_interval != to_interval(指针对比即可)
                // 则说明在其他 edge 上对 interval 进行了 spilt/reload
                // 因此需要 link from and to interval
                if (interval_need_move(from_interval, to_interval)) {
                    slice_push(r.from_list, from_interval);
                    slice_push(r.to_list, to_interval);
                }
            }

            // phi def interval(label op -> phi op -> ... -> phi op -> other op)
            linked_node *current = linked_first(to->operations)->succ;
            while (current->value != NULL && OP(current)->code == LIR_OPCODE_PHI) {
                lir_op_t *to_op = OP(current);
                //  to phi.inputOf(pred def) will is from interval
                // TODO ssa body constant handle
                lir_var_t *var = ssa_phi_body_of(to_op->first->value, to->preds, from);
                interval_t *form_parent_interval = interval_of(c, var);
                assert(form_parent_interval);
                interval_t *from_interval = _interval_child_at(form_parent_interval, OP(from->last_op)->id, false);
                assert(from_interval);

                lir_var_t *def = to_op->output->value; // result must assign reg
                interval_t *to_parent_interval = interval_of(c, def);
                assert(to_parent_interval);
                interval_t *to_interval = _interval_child_at(to_parent_interval, to_op->id, false);
                assert(to_interval);

                if (interval_need_move(from_interval, to_interval)) {
                    slice_push(r.from_list, from_interval);
                    slice_push(r.to_list, to_interval);
                }

                current = current->succ;
            }

            // 对一条边的处理完毕，可能涉及多个寄存器，stack, 也有可能一个寄存器被多次操作,所以需要处理覆盖问题
            // 同一条边上的所有 resolve 操作只插入在同一块中，要么是在 from、要么是在 to。 tips: 所有的 critical edge 都已经被处理了
            resolve_find_insert_pos(c, &r, from, to);

            // 按顺序插入 move
            resolve_mappings(c, &r);
        }
    }
}

/**
 * 由于 ssa resolve 的存在，所以存在从 interval A(stack A) 移动到 interval B(stackB)
 * 但是大多数寄存器不支持从 stack 移动到 stack，所以必须给 phi def 添加一个寄存器，也就是 use_pos kind = MUST
 *
 * 可能存在类似下面这样的冲突，此时无论先操作哪个移动指令都会造成 overwrite
 * mov rax -> rcx
 * mov rcx -> rax
 * 修改为
 * mov rax -> stack
 * mov stack -> rcx
 * mov rcx -> rax
 * @param c
 * @param r
 */
void resolve_mappings(closure_t *c, resolver_t *r) {
    if (r->from_list->count == 0) {
        return;
    }

    // block all from interval, value 表示被 input 引用的次数, 0 表示为被引用
    // 避免出现同一个寄存器的 output 覆盖 input
    int8_t block_regs[UINT8_MAX] = {0};
    // from 如果使用了寄存器，则需要 block 这些寄存器，避免被其他人覆盖
    // A rematerialized value is computed again into its target and never reads its own register, so it blocks nothing
    // and never takes part in a cycle.
    SLICE_FOR(r->from_list) {
        interval_t *i = SLICE_VALUE(r->from_list);
        if (i->assigned && !remat_value(i)) {
            block_regs[i->assigned] += 1;
        }
    }

    while (r->from_list->count > 0) {
        bool processed = false;
        int spill_candidate = -1;
        for (int i = 0; i < r->from_list->count; ++i) {
            interval_t *from = r->from_list->take[i];
            interval_t *to = r->to_list->take[i];

            if (resolve_blocked(r, block_regs, i)) {
                // this interval cannot be processed now because target is not free
                if (!remat_value(from)) {
                    spill_candidate = i;
                }
                continue;
            }

            interval_t *parent = from;
            if (from->parent) {
                parent = from->parent;
            }

            if (parent->is_const_float) {
                if (to->spilled) {
                    // to is spill 就不需要插入
                } else {
                    // 执行重物化逻辑
                    lir_operand_t *output = operand_new(LIR_OPERAND_VAR, to->var);
                    var_replace(output, to);
                    insert_remat_ops(c, r->insert_block, r->insert_id, from, output);
                }
            } else {
                // imm replace 是必须的，否则在 insert_id 部分存在识别空洞无法在 replace_virtual_register 正确进行识别。
                block_insert_mov(c, r->insert_block, r->insert_id, from, to, true, '!');
            }

            if (from->assigned && !remat_value(from)) {
                block_regs[from->assigned] -= 1;
            }

            slice_remove(r->from_list, i);
            slice_remove(r->to_list, i);

            processed = true;
        }

        // 已经卡死了，那进行再多次尝试也是没有意义的
        if (!processed) {
            assert(spill_candidate != -1 && "cannot resolve mappings");
            interval_t *from = r->from_list->take[spill_candidate];
            interval_t *spill_child = interval_new_child(c, from);
            interval_add_range(c, spill_child, 1, 2);
            if (from->spilled) { // the slot it is in is the one another move waits for
                spill_child->stack_slot = NEW(int64_t);
                *spill_child->stack_slot = 0;
            }
            interval_spill_slot(c, spill_child);

            // insert mov
            block_insert_mov(c, r->insert_block, r->insert_id, from, spill_child, true, '!');

            // from update
            r->from_list->take[spill_candidate] = spill_child;

            // unlock interval reg
            if (from->assigned) {
                block_regs[from->assigned] -= 1;
            }
        }
    }
}

void resolve_find_insert_pos(closure_t *c, resolver_t *r, basic_block_t *from, basic_block_t *to) {
    if (from->succs->count <= 1) {
        // from only one succ
        // insert before branch
        r->insert_block = from;

        lir_op_t *last_op = from->last_op->value;
        if (lir_op_branch(last_op)) {
            // 只有一个 succ, 说明只有一个 branch op, 直接插入到 branch op 之前即可
            // insert before last op
            r->insert_id = last_op->id - 1;
            assert(r->insert_id >= OP(linked_first(from->operations))->id);
        } else {
            assert(false);
            r->insert_id = last_op->id + 1; // ? 好像没有这种情况
        }
    } else {
        r->insert_block = to;
        r->insert_id = OP(linked_first(to->operations))->id + 1; // 插入到 label 之后，首个指令之前? 那应该 label op + 1 才对
        //        r->insert_id = OP(to->first_op)->id - 1; // 插入到 label 之后，首个指令之前
        assert(r->insert_id >= OP(linked_first(to->operations))->id);
    }
}

use_pos_t *first_use_pos(interval_t *i, alloc_kind_e kind) {
    if (i->use_pos_list->count == 0) {
        return NULL;
    }
    //    assert(i->use_pos_list->count > 0);

    if (!kind) {
        return linked_first(i->use_pos_list)->value;
    }

    LINKED_FOR(i->use_pos_list) {
        use_pos_t *pos = LINKED_VALUE();
        if (pos->kind == kind) {
            return pos;
        }
    }

    //    assert(false && "no use pos found");
    return NULL;
}


/**
 * 对同一 id 位置的 spill MOVE 操作进行冲突检测和重新排序
 * 参考 resolve_mappings 实现，避免出现类似:
 * 29  MOVE STACK[x] -> REG[x3]  (先执行，覆盖了 x3)
 * 29  MOVE REG[y:x3] -> STACK[y] (后执行，但 x3 已被污染)
 * 的问题
 * @param block
 */
typedef enum {
    MOVE_STATUS_TO_MOVE = 0,
    MOVE_STATUS_BEING_MOVED = 1,
    MOVE_STATUS_MOVED = 2,
} move_status_e;

/**
 * Extract the register from an operand if it exists.
 * For REG type, returns the reg directly.
 * For INDIRECT_ADDR type, returns the base register if base is REG.
 * Returns NULL otherwise.
 */
static slice_t *extract_operand_regs(lir_operand_t *operand) {
    if (operand == NULL) {
        return NULL;
    }

    slice_t *result = slice_new();
    if (operand->assert_type == LIR_OPERAND_REG) {
        slice_push(result, operand->value);
        return result;
    }

    if (operand->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
        lir_indirect_addr_t *addr = operand->value;
        if (addr->base && addr->base->assert_type == LIR_OPERAND_REG) {
            slice_push(result, addr->base->value);
        }

        if (addr->index && addr->index->assert_type == LIR_OPERAND_REG) {
            slice_push(result, addr->index->value);
        }

        return result;
    }

    return NULL;
}

/**
 * Check if src operand uses the same register that dst operand writes to.
 * This handles the case where src is an indirect address using a register
 * that dst is writing to.
 */
static bool operand_conflicts_with_dst(lir_operand_t *src_opd, lir_operand_t *dst_opd) {
    // First check direct equality (same type and same location)
    if (lir_operand_equal(src_opd, dst_opd)) {
        return true;
    }

    // dst should only be REG or STACK in parallel moves (not indirect)
    assert(dst_opd->assert_type == LIR_OPERAND_REG || dst_opd->assert_type == LIR_OPERAND_STACK);

    // Only need to check for indirect addr conflict if dst is REG
    if (dst_opd->assert_type != LIR_OPERAND_REG) {
        return false;
    }

    // Check if src uses dst's register as a base in indirect address
    reg_t *dst_reg = dst_opd->value;
    slice_t *src_base_reg_list = extract_operand_regs(src_opd); // src operand 存在两种情况 reg， reg 和 [reg]
    if (src_base_reg_list == NULL) {
        return false;
    }

    // 检测是否存在 reg 冲突
    SLICE_FOR(src_base_reg_list) {
        reg_t *src_reg = src_base_reg_list->take[_i];
        if (reg_equals(src_reg, dst_reg)) {
            return true;
        }
    }

    return false;
}

/**
 * Where a move cycle keeps one value: a register free at id, or a frame slot when every register is taken
 */
static lir_operand_t *cycle_tmp_operand(closure_t *c, basic_block_t *block, int id, lir_operand_t *orig_src) {
    lir_flag_t alloc_type;
    uint8_t size;
    type_kind kind;
    if (orig_src->assert_type == LIR_OPERAND_REG && !orig_src->ref_var) {
        reg_t *reg = orig_src->value;
        alloc_type = reg->flag & FLAG(LIR_FLAG_ALLOC_FLOAT) ? LIR_FLAG_ALLOC_FLOAT : LIR_FLAG_ALLOC_INT;
        size = reg->size;
        kind = alloc_type == LIR_FLAG_ALLOC_INT ? uint_kind_of_size(size) : size == DWORD ? TYPE_FLOAT32 : TYPE_FLOAT64;
    } else {
        type_t src_type = lir_operand_type(orig_src);
        alloc_type = type_kind_trans_alloc(src_type.map_imm_kind);
        size = type_value_size(src_type);
        kind = src_type.map_imm_kind;
    }

    reg_t *free = free_reg_at(c, block, id, alloc_type);
    if (free) {
        reg_t *tmp_reg = reg_select2(free->index, alloc_type, size);
        assert(tmp_reg);
        return operand_new(LIR_OPERAND_REG, tmp_reg);
    }
    return frame_slot_operand(frame_slot_new(c, size, false), 0, size, kind);
}

// src read as an integer of its size
static lir_operand_t *indirect_as_uint(lir_operand_t *src, uint8_t size) {
    lir_indirect_addr_t *addr = NEW(lir_indirect_addr_t);
    *addr = *(lir_indirect_addr_t *) src->value;
    addr->type = type_kind_new(uint_kind_of_size(size));
    return operand_new(LIR_OPERAND_INDIRECT_ADDR, addr);
}

static void move_one(closure_t *c, basic_block_t *block, int i, slice_t *src, slice_t *src2, slice_t *dst,
                     slice_t *status, slice_t *moves, linked_t *new_ops) {
    lir_op_t *current_op = moves->take[i];

    // For MOVE: skip if src == dst; For ternary: always process
    if (current_op->code == LIR_OPCODE_MOVE && lir_operand_equal(src->take[i], dst->take[i])) {
        return;
    }

    status->take[i] = (void *) MOVE_STATUS_BEING_MOVED;

    // a value in memory that dst[i] is the address of, and the frame slot that keeps it
    lir_operand_t *loaded = NULL;
    lir_operand_t *loaded_slot = NULL;

    for (int j = 0; j < src->count; ++j) {
        if (j == i) continue;

        // Check if src[j] or src2[j] uses the same register that dst[i] writes to
        bool first_conflict = operand_conflicts_with_dst(src->take[j], dst->take[i]);
        bool second_conflict = src2->take[j] != NULL && operand_conflicts_with_dst(src2->take[j], dst->take[i]);

        if (first_conflict || second_conflict) {
            if (status->take[j] == (void *) MOVE_STATUS_TO_MOVE) {
                move_one(c, block, j, src, src2, dst, status, moves, new_ops);
            } else if (status->take[j] == (void *) MOVE_STATUS_BEING_MOVED) {
                // break cycle: save src[j] (the conflicting source operand) to tmp
                // We save the first source operand that conflicts
                lir_op_t *move_op = moves->take[j];
                lir_operand_t *src_opd = first_conflict ? src->take[j] : src2->take[j];
                // Get type from the original instruction's operand
                lir_operand_t *orig_src = first_conflict ? move_op->first : move_op->second;
                lir_operand_t *tmp_operand = cycle_tmp_operand(c, block, move_op->id, orig_src);

                if (tmp_operand->assert_type == LIR_OPERAND_STACK && orig_src->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
                    assertf(!loaded, "two values of a move cycle are at the address in one register");
                    loaded = orig_src;
                    loaded_slot = tmp_operand;
                } else {
                    // instruction: tmp <- src[j] (save the source value before dst[i] overwrites it)
                    lir_op_t *tmp_mov = lir_op_move(tmp_operand, orig_src);
                    tmp_mov->id = move_op->id;
                    linked_push(new_ops, tmp_mov);
                }

                // Update src[j] or src2[j] to use tmp
                if (first_conflict) {
                    src->take[j] = tmp_operand;
                }
                if (second_conflict) {
                    src2->take[j] = tmp_operand;
                }
            }
        }
    }

    // No machine moves memory to memory and no register is free, but every other reader of dst[i] is done by now: the
    // value goes to its slot through dst[i], over its own address
    if (loaded) {
        uint8_t size = type_value_size(lir_operand_type(loaded));
        reg_t *through = reg_select2(((reg_t *) ((lir_operand_t *) dst->take[i])->value)->index, LIR_FLAG_ALLOC_INT, size);
        assert(through);
        lir_op_t *load = lir_op_move(operand_new(LIR_OPERAND_REG, through), indirect_as_uint(loaded, size));
        lir_op_t *store = lir_op_move(loaded_slot, operand_new(LIR_OPERAND_REG, through));
        load->id = store->id = current_op->id;
        linked_push(new_ops, load);
        linked_push(new_ops, store);
    }

    // Build the final instruction with potentially updated source operands
    lir_op_t *orig_op = moves->take[i];
    lir_operand_t *new_first = src->take[i];
    lir_operand_t *new_second = src2->take[i];

    // Check if any source operand was modified
    bool first_modified = (orig_op->first != new_first);
    bool second_modified = (orig_op->second != new_second);

    if (first_modified || second_modified) {
        // Rebuild the instruction with updated operands
        lir_op_t *new_op = lir_op_new(orig_op->code, new_first, new_second, orig_op->output);
        new_op->id = orig_op->id;
        new_op->resolve_char = orig_op->resolve_char;
        linked_push(new_ops, new_op);
    } else {
        linked_push(new_ops, orig_op);
    }

    status->take[i] = (void *) MOVE_STATUS_MOVED;
}

/**
 * Leroy's Algorithm
 * @param c
 * @param moves
 * @param new_ops
 */
void parallel_moves(closure_t *c, basic_block_t *block, slice_t *moves, linked_t *new_ops) {
    if (moves->count == 0) {
        return;
    }

    slice_t *src = slice_new();
    slice_t *src2 = slice_new(); // for second operand of ternary ops
    slice_t *dst = slice_new();
    slice_t *status = slice_new();

    for (int i = 0; i < moves->count; ++i) {
        lir_op_t *op = moves->take[i];
        slice_push(src, op->first);
        slice_push(src2, op->second); // may be NULL for MOVE
        slice_push(dst, op->output);
        slice_push(status, (void *) MOVE_STATUS_TO_MOVE);
    }

    // A cycle keeps the value of the move it is entered at, in a frame slot when no register is free: those out of a
    // register first, a value in the frame cannot be moved to a slot
    for (int from_memory = 0; from_memory < 2; ++from_memory) {
        for (int i = 0; i < moves->count; ++i) {
            bool in_memory = ((lir_operand_t *) src->take[i])->assert_type != LIR_OPERAND_REG;
            if (status->take[i] == (void *) MOVE_STATUS_TO_MOVE && in_memory == from_memory) {
                move_one(c, block, i, src, src2, dst, status, moves, new_ops);
            }
        }
    }

    slice_free(src);
    slice_free(src2);
    slice_free(dst);
    slice_free(status);
}

void handle_parallel_moves(closure_t *c) {
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        linked_t *new_ops = linked_new();
        linked_node *current = linked_first(block->operations);

        while (current->value != NULL) {
            lir_op_t *op = current->value;
            // op->id maybe same, but that is fine.
            // check if is parallel move
            if (lir_can_call_arg_op(op->code) && op->resolve_char == '~') {
                slice_t *moves = slice_new();
                int id = op->id;

                // collect all parallel moves with same id
                while (current->value != NULL) {
                    lir_op_t *next_op = current->value;
                    if (!lir_can_call_arg_op(next_op->code) || next_op->resolve_char != '~' || next_op->id != id) {
                        break;
                    }

                    slice_push(moves, next_op);
                    current = current->succ;
                }

                if (moves->count == 1) {
                    linked_push(new_ops, moves->take[0]);
                } else {
                    parallel_moves(c, block, moves, new_ops);
                }
            } else {
                linked_push(new_ops, op);
                current = current->succ;
            }
        }

        linked_free(block->operations);
        block->operations = new_ops;
        lir_set_quick_op(block);
    }
}

// the part of parent a var operand of op reads or writes: a move the allocator inserted at the split position writes
// the second part
static interval_t *operand_child_at(interval_t *parent, lir_op_t *op, lir_var_t *var) {
    bool is_use = var->flag & FLAG(LIR_FLAG_USE);
    return is_use || op->resolve_char ? _interval_child_at(parent, op->id, is_use) : interval_def_child_at(parent, op->id);
}

typedef struct {
    closure_t *c;
    var_map_t *index_of; // 1 + bit of the var, for a var with a frame slot
    int words;
    slice_t *operands; // of the op at hand
} spill_vars_t;

// which slots hold the value of their var at the end of a run of ops: those of set, and those of keep that did at its
// start
typedef struct {
    uint64_t *set;
    uint64_t *keep;
} spill_state_t;

static void spill_state_put(spill_state_t s, int bit, bool holds) {
    uint64_t mask = 1ULL << (bit % 64);
    if (holds) {
        s.set[bit / 64] |= mask;
        s.keep[bit / 64] |= mask;
    } else {
        s.set[bit / 64] &= ~mask;
        s.keep[bit / 64] &= ~mask;
    }
}

static int spill_var_bit(spill_vars_t *v, interval_t *parent) {
    if (!parent || !parent->var) {
        return -1;
    }
    return (int) var_map_count(v->index_of, parent->var) - 1;
}

static bool spill_operand_on_stack(interval_t *parent, lir_op_t *op, lir_operand_t *operand) {
    if (operand->assert_type == LIR_OPERAND_VAR) {
        interval_t *child = operand_child_at(parent, op, operand->value);
        assert(child);
        return child->spilled;
    }
    return operand->assert_type == LIR_OPERAND_STACK;
}

/**
 * What op does to the frame slots: a var holds one value from its definition on, so its slot holds it from the first
 * store after the definition until it is defined again. A store of the value in a slot that holds it for sure is
 * redundant: true. stores counts the ones that may be
 */
static bool spill_slot_effect(spill_vars_t *v, lir_op_t *op, spill_state_t state, int *stores) {
    if (op->move_to) {
        int bit = spill_var_bit(v, op->move_to);
        if (bit < 0) {
            return false;
        }
        bool dst_stack = spill_operand_on_stack(op->move_to, op, op->output);
        if (op->move_from == op->move_to) {
            // a copy of one value between its parts: a store when it goes from a register to the slot
            if (dst_stack && !spill_operand_on_stack(op->move_from, op, op->first)) {
                *stores += 1;
                if (state.set[bit / 64] >> (bit % 64) & 1) {
                    return true;
                }
                spill_state_put(state, bit, true);
            }
            return false;
        }

        // a phi var gets its value
        spill_state_put(state, bit, dst_stack);
        return false;
    }

    // a new value of a var, in the slot when the var is written there
    lir_op_operands(op, FLAG(LIR_OPERAND_VAR), v->operands);
    for (int i = 0; i < v->operands->count; ++i) {
        lir_operand_t *operand = v->operands->take[i];
        lir_var_t *var = operand->value;
        if (!(var->flag & FLAG(LIR_FLAG_DEF))) {
            continue;
        }
        interval_t *parent = interval_of(v->c, var);
        if (parent && parent->parent) {
            parent = parent->parent;
        }
        int bit = spill_var_bit(v, parent);
        if (bit < 0) {
            continue;
        }
        spill_state_put(state, bit, spill_operand_on_stack(parent, op, operand));
    }
    return false;
}

/**
 * Removes the stores of a value to the slot of its var that holds it already on every path: a var spilled and
 * reloaded across a loop or around a call is stored once after its definition, not at every split
 */
void remove_redundant_spill_stores(closure_t *c) {
    spill_vars_t v = {.c = c, .index_of = var_map_new(c), .words = 0, .operands = slice_new()};
    int count = 0;
    for (int i = 0; i < c->var_defs->count; ++i) {
        lir_var_t *var = c->var_defs->take[i];
        interval_t *parent = interval_of(c, var);
        if (!parent || parent->is_const_float || !parent->stack_slot || *parent->stack_slot == 0) {
            continue;
        }
        var_map_set(v.index_of, var, (void *) (intptr_t) (++count));
    }
    if (count == 0) {
        return;
    }
    v.words = (count + 63) / 64;

    int n = c->blocks->count;
    uint64_t *in = mallocz(sizeof(uint64_t) * v.words * n);
    uint64_t *out = mallocz(sizeof(uint64_t) * v.words * n);
    uint64_t *state = mallocz(sizeof(uint64_t) * v.words);
    uint64_t *set = mallocz(sizeof(uint64_t) * v.words * n); // what each block does, see spill_state_t
    uint64_t *keep = mallocz(sizeof(uint64_t) * v.words * n);
    int *stores = mallocz(sizeof(int) * n);

    // a slot holds its value where it does on every path, so all but the entry start full and narrow
    for (int b = 0; b < n; ++b) {
        basic_block_t *block = c->blocks->take[b];
        assert(block->id == b);
        if (b > 0) {
            memset(out + b * v.words, 0xff, sizeof(uint64_t) * v.words);
        }
        spill_state_t s = {set + b * v.words, keep + b * v.words};
        memset(s.keep, 0xff, sizeof(uint64_t) * v.words);
        LINKED_FOR(block->operations) {
            spill_slot_effect(&v, LINKED_VALUE(), s, &stores[b]);
        }
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (int b = 0; b < n; ++b) {
            basic_block_t *block = c->blocks->take[b];
            uint64_t *block_in = in + b * v.words;
            if (block->preds->count == 0) {
                memset(block_in, 0, sizeof(uint64_t) * v.words);
            } else {
                memset(block_in, 0xff, sizeof(uint64_t) * v.words);
                for (int p = 0; p < block->preds->count; ++p) {
                    basic_block_t *pred = block->preds->take[p];
                    for (int w = 0; w < v.words; ++w) {
                        block_in[w] &= out[pred->id * v.words + w];
                    }
                }
            }

            uint64_t *block_out = out + b * v.words;
            for (int w = 0; w < v.words; ++w) {
                uint64_t now = set[b * v.words + w] | (block_in[w] & keep[b * v.words + w]);
                changed |= now != block_out[w];
                block_out[w] = now;
            }
        }
    }

    for (int b = 0; b < n; ++b) {
        basic_block_t *block = c->blocks->take[b];
        if (stores[b] == 0) {
            continue;
        }
        memcpy(state, in + b * v.words, sizeof(uint64_t) * v.words);
        linked_node *current = linked_first(block->operations);
        while (current->value != NULL) {
            linked_node *next = current->succ;
            if (spill_slot_effect(&v, current->value, (spill_state_t) {state, keep}, &stores[b])) {
                if (block->first_op == current) {
                    block->first_op = next;
                }
                linked_remove(block->operations, current);
            }
            current = next;
        }
    }

    free(in);
    free(out);
    free(state);
    free(set);
    free(keep);
    free(stores);
}

/**
 * 虚拟寄存器替换成 stack slot 和 physical register
 * @param c
 */
void replace_virtual_register(closure_t *c) {
    slice_t *operands = slice_new();
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        linked_node *current = block->first_op;
        while (current->value != NULL) {
            lir_op_t *op = current->value;
            lir_op_operands(op, FLAG(LIR_OPERAND_VAR), operands);
            for (int j = 0; j < operands->count; ++j) {
                lir_operand_t *operand = operands->take[j];
                lir_var_t *var = operand->value;
                if (!(var->flag & (FLAG(LIR_FLAG_DEF) | FLAG(LIR_FLAG_USE)))) {
                    continue;
                }
                interval_t *parent = interval_of(c, var);
                if (parent->parent) {
                    parent = parent->parent;
                }
                assert(parent);

                interval_t *interval = operand_child_at(parent, op, var);
                assert(interval);
                if (parent->is_const_float && (op->code == LIR_OPCODE_MOVE || op->code == LIR_OPCODE_LEA) &&
                    (var->flag & FLAG(LIR_FLAG_DEF) && interval->spilled)) {
                    linked_remove(block->operations, current); // mov f -> spill.stack, 当前指令已经删除，直接跳过即可
                    break;
                } else if (parent->is_const_float && (var->flag & FLAG(LIR_FLAG_USE)) && interval->spilled) {
                    // 使用点且已 spill：执行重物化 // mov spill.stack -> f, 进行重物化加载
                    assert(op->code == LIR_OPCODE_MOVE); // 应该是 MOVE 指令
                    assert(op->output->assert_type != LIR_OPERAND_VAR);

                    // a split move is one of the parallel moves of its id, which handle_parallel_moves orders as a
                    // whole: the remat goes behind them, and before the moves resolve_mappings puts at the same id,
                    // which may write its register
                    linked_node *at = current;
                    while (op->resolve_char == '~' && at->succ->value && OP(at->succ)->id == op->id &&
                           OP(at->succ)->resolve_char == '~') {
                        at = at->succ;
                    }
                    insert_remat_ops_after(block, at, op->id, interval, op->output);
                    linked_remove(block->operations, current);
                } else {
                    var_replace(operand, interval);
                }
            }

            if (op->code == LIR_OPCODE_MOVE) {
                if (lir_operand_equal(op->first, op->output)) {
                    linked_remove(block->operations, current);
                }
            }

            current = current->succ;
        }

        // remove phi op
        current = linked_first(block->operations)->succ;
        while (current->value != NULL && OP(current)->code == LIR_OPCODE_PHI) {
            linked_remove(block->operations, current);

            current = current->succ;
        }
    }
}

/**
 * No instruction moves stack to stack, such a move goes through a register free at it in 8 byte parts. When every
 * register is taken, the first one lends itself: its value waits in a frame slot until the move is done, one slot
 * serves every such move
 */
void split_stack_moves(closure_t *c) {
    int64_t lent_slot = 0;
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op->code != LIR_OPCODE_MOVE || op->first->assert_type != LIR_OPERAND_STACK ||
                op->output->assert_type != LIR_OPERAND_STACK) {
                continue;
            }

            lir_stack_t *from = op->first->value;
            lir_stack_t *to = op->output->value;
            reg_t *tmp = free_reg_at(c, block, op->id, LIR_FLAG_ALLOC_INT);
            bool lent = !tmp;
            if (lent) {
                tmp = alloc_regs[1];
                lent_slot = lent_slot ? lent_slot : frame_slot_new(c, QWORD, false);
            }

            slice_t *parts = slice_new();
            if (lent) {
                slice_push(parts, lir_op_move(frame_slot_operand(lent_slot, 0, QWORD, TYPE_UINT64),
                                              operand_new(LIR_OPERAND_REG, tmp)));
            }
            for (int64_t offset = 0; offset < to->size; offset += QWORD) {
                uint8_t size = to->size - offset < QWORD ? to->size - offset : QWORD;
                type_kind kind = uint_kind_of_size(size);
                lir_operand_t *part = operand_new(LIR_OPERAND_REG, reg_select(tmp->index, kind));
                slice_push(parts, lir_op_move(part, frame_slot_operand(from->slot, offset, size, kind)));
                slice_push(parts, lir_op_move(frame_slot_operand(to->slot, offset, size, kind), part));
            }
            if (lent) {
                slice_push(parts, lir_op_move(operand_new(LIR_OPERAND_REG, tmp),
                                              frame_slot_operand(lent_slot, 0, QWORD, TYPE_UINT64)));
            }

            for (int j = 0; j < parts->count; ++j) {
                lir_op_t *part_op = parts->take[j];
                part_op->id = op->id;
                part_op->resolve_char = op->resolve_char;
                linked_insert_before(block->operations, LINKED_NODE(), part_op);
            }
            if (block->first_op == LINKED_NODE()) {
                block->first_op = LINKED_NODE()->prev;
                for (int j = 1; j < parts->count; ++j) {
                    block->first_op = block->first_op->prev;
                }
            }
            linked_remove(block->operations, LINKED_NODE());
        }
    }
}
