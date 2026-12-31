#include "allocate.h"
#include "src/error.h"
#include <assert.h>

// the order allocate_walk takes the intervals in: by where they start, of two at one place the one made later first
static bool unhandled_before(interval_t *a, interval_t *b) {
    return a->first_range->from < b->first_range->from ||
           (a->first_range->from == b->first_range->from && a->index > b->index);
}

static int unhandled_compare(const void *a, const void *b) {
    interval_t *x = *(interval_t **) a;
    interval_t *y = *(interval_t **) b;
    return x == y ? 0 : unhandled_before(x, y) ? -1
                                               : 1;
}

/**
 * 根据 interval 列表 初始化 unhandled 列表
 * 采用链表结构是因为跟方便排序插入，有序遍历
 * @return
 */
static linked_t *unhandled_new(closure_t *c) {
    // 遍历所有变量,根据 interval from 进行排序
    interval_t **items = malloc(sizeof(interval_t *) * (c->var_defs->count + 1));
    for (int i = 0; i < c->var_defs->count; ++i) {
        items[i] = interval_of(c, c->var_defs->take[i]);
        assert(items[i]);
    }
    qsort(items, c->var_defs->count, sizeof(interval_t *), unhandled_compare);

    linked_t *unhandled = linked_new();
    for (int i = 0; i < c->var_defs->count; ++i) {
        linked_push(unhandled, items[i]);
    }
    free(items);
    return unhandled;
}

// i as it is now, next is looked for again at the next step
static live_t live_of(interval_t *i) {
    return (live_t) {.interval = i, .next = 0, .assigned = i->assigned, .alloc_type = i->alloc_type};
}

static void live_push(live_list_t *list, live_t item) {
    if (list->count == list->cap) {
        list->cap = list->cap ? list->cap * 2 : 64;
        list->items = realloc(list->items, sizeof(live_t) * list->cap);
    }
    list->items[list->count++] = item;
}

/**
 * 所有的 fixed interval 在初始化时加入到 inactive 中,后续计算相交时都是使用 inactive 计算的
 */
static void inactive_init(closure_t *c, live_list_t *inactive) {
    // 遍历所有固定寄存器生成 fixed_interval
    for (int i = 1; i < alloc_reg_count(); ++i) {
        interval_t *interval = c->reg_intervals[i];
        assert(interval && "physic reg interval not found");

        // 如果一个物理寄存器从未被使用过,就没有 ranges
        // 所以也不需要写入到 inactive 中进行处理
        if (interval->first_range == NULL) {
            continue;
        }

        // free_pos = int_max
        live_push(inactive, live_of(interval));
    }
}

/**
 * @param operand
 * @param i
 */
void var_replace(lir_operand_t *operand, interval_t *i) {
    lir_var_t *var = operand->value;
    if (i->spilled) {
        lir_stack_t *stack = NEW(lir_stack_t);
        stack->slot = *i->stack_slot;
        stack->size = type_value_size(var->type);
        stack->kind = var->type.map_imm_kind;
        operand->assert_type = LIR_OPERAND_STACK;
        operand->value = stack;
        operand->size = stack->size;
        operand->ref_var = var;
    } else {
        // 如果 var 有 must_hint，直接使用目标寄存器而非分配的寄存器
        // 这样 mov x0 -> x0(v1) 会被自动消除
        reg_t *reg;
        if (var->must_hint != NULL) {
            reg = var->must_hint;
        } else {
            reg = alloc_regs[i->assigned];
        }
        assert(reg);

        uint8_t index = reg->index;
        reg = reg_select(index, var->type.map_imm_kind);

        assert(reg);

        operand->assert_type = LIR_OPERAND_REG;
        operand->value = reg;
        operand->size = type_value_size(var->type); // 实际 size
        operand->ref_var = var;
    }
}

/**
 * 智能查找 hint 寄存器: 查找 reg_hint 及其 children，以及 phi_hints
 * 类似 C1 Linear Scan 的 Interval::register_hint(bool search_split_child) 策略
 * @param current 当前需要分配寄存器的 interval
 * @return hint 对应的 reg_id，如果没有找到返回 0
 */
static uint8_t find_hint_reg(interval_t *current) {
    uint8_t hint_reg_id = 0;

    // 策略 1: 检查 reg_hint
    interval_t *hint = current->reg_hint;
    if (hint != NULL) {
        // 如果 hint 本身已经分配了寄存器
        if (hint->assigned > 0) {
            return hint->assigned;
        }

        // 如果 hint 没有分配，但是它的 children 中有已分配的
        // 这对应 hint 被 split 后，child 获得了寄存器的情况
        if (hint->children != NULL && hint->children->count > 0) {
            linked_node *child_node = linked_first(hint->children);
            while (child_node->value != NULL) {
                interval_t *child = (interval_t *) child_node->value;
                if (child->assigned > 0) {
                    return child->assigned;
                }
                child_node = child_node->succ;
            }
        }
    }

    // 策略 2: 从 phi_hints 中查找
    // phi_hints 是 phi def interval 对应的多个 body interval
    if (current->phi_hints != NULL && current->phi_hints->count > 0) {
        for (int i = 0; i < current->phi_hints->count; ++i) {
            interval_t *phi_hint = current->phi_hints->take[i];
            if (phi_hint->assigned > 0) {
                return phi_hint->assigned;
            }
            // 也检查 phi_hint 的 children
            if (phi_hint->children != NULL && phi_hint->children->count > 0) {
                linked_node *child_node = linked_first(phi_hint->children);
                while (child_node->value != NULL) {
                    interval_t *child = (interval_t *) child_node->value;
                    if (child->assigned > 0) {
                        return child->assigned;
                    }
                    child_node = child_node->succ;
                }
            }
        }
    }

    // 策略 3: the phi this var feeds, a loop header phi has its register before the loop body is allocated
    interval_t *phi_def = current->phi_def;
    if (phi_def != NULL && phi_def->assigned > 0) {
        return phi_def->assigned;
    }

    return hint_reg_id;
}

/**
 * 在 free 中找到一个尽量空闲的寄存器分配给 current, 优先考虑 register hint 分配的寄存器
 * 如果相应的寄存器不能使用到 current 结束
 * @param current
 * @param free_pos
 * @return
 */
// the first call id that lies in one of the ranges of the interval, INT32_MAX for none
static int first_call_in(allocate_t *a, interval_t *current) {
    if (a->call_ids->count == 0) {
        return INT32_MAX;
    }
    LINKED_FOR(current->ranges) {
        interval_range_t *range = LINKED_VALUE();
        // the first call at or after range->from
        int lo = 0, hi = a->call_ids->count;
        while (lo < hi) {
            int mid = (lo + hi) / 2;
            if ((int) (intptr_t) a->call_ids->take[mid] < range->from) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        if (lo < a->call_ids->count && (int) (intptr_t) a->call_ids->take[lo] < range->to) {
            return (int) (intptr_t) a->call_ids->take[lo];
        }
    }
    return INT32_MAX;
}

// the call current starts at, split at the call or the position before it; 0 for none
static int call_starting(allocate_t *a, interval_t *current) {
    int from = current->first_range->from;
    int lo = 0, hi = a->call_ids->count;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if ((int) (intptr_t) a->call_ids->take[mid] < from) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo < a->call_ids->count) {
        int call = (int) (intptr_t) a->call_ids->take[lo];
        if (call == from || call == from + 1) {
            return call;
        }
    }
    return 0;
}

// the part of the same value that ends where current starts, NULL for none
static interval_t *part_before(interval_t *current) {
    interval_t *root = current->parent ? current->parent : current;
    int from = current->first_range->from;
    if (root != current && root->last_range->to == from) {
        return root;
    }
    if (!root->children) {
        return NULL;
    }
    LINKED_FOR(root->children) {
        interval_t *child = LINKED_VALUE();
        if (child != current && child->last_range->to == from) {
            return child;
        }
    }
    return NULL;
}

// the interval is live at a call
static bool crosses_call(allocate_t *a, interval_t *current) {
    return first_call_in(a, current) != INT32_MAX;
}

// a call keeps only the low 64 bits of a callee-saved float register (d8-d15 on arm64): a vector takes one up to the
// first call it lives across, as if the call clobbered it
static int vector_call_pos(allocate_t *a, interval_t *current) {
    if (!current->var || !is_vector(current->var->type.kind)) {
        return INT32_MAX;
    }
    return first_call_in(a, current);
}

static bool is_float_callee_saved(int reg_id) {
    uint64_t flag = alloc_regs[reg_id]->flag;
    return (flag & FLAG(LIR_FLAG_CALLEE_SAVED)) && (flag & FLAG(LIR_FLAG_ALLOC_FLOAT));
}

static bool is_callee_saved(int reg_id) {
    return alloc_regs[reg_id]->flag & FLAG(LIR_FLAG_CALLEE_SAVED);
}

// #naked asm has no prologue to save a callee-saved register in, the values the compiler adds take none of them
static bool takes_reg(closure_t *c, interval_t *current, int reg_id) {
    return (FLAG(current->alloc_type) & alloc_regs[reg_id]->flag) && !(c->fndef->is_naked && is_callee_saved(reg_id));
}

static uint8_t find_free_reg(allocate_t *a, interval_t *current, int *free_pos) {
    uint8_t full_reg_id = 0; // 能够用于整个 current lifetime 的寄存器中空闲时间最长的
    uint8_t max_part_reg_id = 0; // 需要 split current to unhandled

    // 使用智能查找策略获取 hint 寄存器
    uint8_t hint_reg_id = find_hint_reg(current);

    // where a value lives across a call in a callee-saved register, one that lives across a call takes a callee-saved
    // register and one that does not a caller-saved register, so the function saves no register it does not need
    bool by_class = a->call_ids->count > 0;
    bool want_callee = by_class && crosses_call(a, current);

    for (int i = 1; i < alloc_reg_count(); ++i) {
        if (free_pos[i] >= current->last_range->to) {
            // 寄存器在整个 interval 生命周期内都空闲
            // 优先选择 hint 寄存器，其次选择所需类别的，再其次选择空闲时间最长的
            if (full_reg_id == 0 || i == hint_reg_id) {
                full_reg_id = i;
                continue;
            }
            if (full_reg_id == hint_reg_id) {
                continue;
            }
            if (by_class) {
                bool in_class = is_callee_saved(i) == want_callee;
                bool full_in_class = is_callee_saved(full_reg_id) == want_callee;
                if (in_class != full_in_class) {
                    if (in_class) {
                        full_reg_id = i;
                    }
                    continue;
                }
            }
            if (free_pos[i] > free_pos[full_reg_id]) {
                full_reg_id = i;
            }
        } else if (free_pos[i] > current->first_range->from + 1 ||
                   (free_pos[i] == current->first_range->from + 1 && (free_pos[i] & 1))) {
            // 寄存器部分时间空闲，需要后续 split
            // not one that the instruction after the gap current starts in writes: current would move away in that
            // same gap, and a move behind the instruction reads what it wrote
            // 优先选择 hint 寄存器，其次选择空闲时间最长的
            if (max_part_reg_id == 0 || i == hint_reg_id ||
                (max_part_reg_id != hint_reg_id && free_pos[i] > free_pos[max_part_reg_id])) {
                max_part_reg_id = i;
            }
        }
    }

    if (full_reg_id > 0) {
        return full_reg_id;
    }

    if (max_part_reg_id > 0) {
        return max_part_reg_id;
    }

    return 0;
}

/**
 * 只要找到一个在 current 第一次使用时空闲的寄存器即可
 * @param current
 * @param free_pos
 * @return
 */
static uint8_t find_block_reg(interval_t *current, int *use_pos, int *block_pos) {
    uint8_t max_reg_id = 0; // 直接分配不用 split

    // 使用智能查找策略获取 hint 寄存器
    uint8_t hint_reg_id = find_hint_reg(current);

    for (int i = 1; i < alloc_reg_count(); ++i) {
        if (use_pos[i] <= current->first_range->from + 1) {
            continue;
        }

        if (max_reg_id == 0 || i == hint_reg_id ||
            (max_reg_id != hint_reg_id && use_pos[i] > use_pos[max_reg_id])) {
            max_reg_id = i;
        }
    }

    return max_reg_id;
}


// the intervals of from that do not cover position go to `to`, or with covers the ones that do; the ones that ended
// before position are gone
static void live_step(live_list_t *from, live_list_t *to, int position, bool covers) {
    int kept = 0;
    for (int i = 0; i < from->count; ++i) {
        live_t item = from->items[i];
        if (position >= item.next) {
            bool covered = interval_covered_walk(item.interval, position, &item.next);
            if (item.next == 0) {
                continue;
            }
            if (covered == covers) {
                live_push(to, item);
                continue;
            }
        }
        from->items[kept++] = item;
    }
    from->count = kept;
}

static void set_pos(int *list, uint8_t index, int position) {
    if (list[index] != -1 && position > list[index]) {
        return;
    }

    list[index] = position;
}


// a phi is the only op that shares the position of its block's label
static bool is_label_position(closure_t *c, int position) {
    SLICE_FOR(c->blocks) {
        basic_block_t *block = SLICE_VALUE(c->blocks);
        if (OP(linked_first(block->operations))->id == position) {
            return true;
        }
    }
    return false;
}

// the lines of an asm that pin most of the registers can leave a value no register to live in
static void allocate_out_of_registers(closure_t *c) {
    SLICE_FOR(c->blocks) {
        if (((basic_block_t *) SLICE_VALUE(c->blocks))->is_asm) {
            dump_errorf(c->module, CT_STAGE_REG_ALLOC, c->fndef->line, c->fndef->column,
                        "%s is out of registers, too many are pinned", c->fndef->fn_name);
        }
    }
}

/**
 * 在 before_pos 之前需要将 i 在一个合适的位置 split 一个 child，并将 child spilt spill 到内存中
 * 由于 spill 的部分后续不会在 handle，所以如果包含 use_position kind 则需要再次 spilt 丢出去
 * @param c
 * @param i
 * @param before_pos
 * @return
 */
static void spill_interval(closure_t *c, allocate_t *a, interval_t *i, int before_pos) {
    int split_pos;
    interval_t *child = i;
    if (before_pos > i->first_range->from) {
        // spill current before current first use position
        split_pos = interval_find_optimal_split_pos(c, i, before_pos);
        // i may itself start at that position (it was split there before), then all of it spills
        if (split_pos > i->first_range->from) {
            child = interval_split_at(c, i, split_pos);
        }
    }

    /**
        TODO 必须要使用寄存器的部分是一个 output 值，会被覆盖，那这里溢出回去也没有意义呀！
        8		NOP    	STACK[-8|8]
        16		ADD  	REG[rcx], REG[rax] -> REG[rcx]
        17		MOVE 	STACK[-8|8] -> REG[rax] // 分配了寄存器，但是会被立刻覆盖
        18		MOVE 	REG[rcx] -> REG[rax]
     */
    // 必须要使用寄存器的部分被后分到 unhandled 中了
    use_pos_t *must_pos = interval_must_reg_pos(child);
    if (must_pos) {
        split_pos = interval_find_optimal_split_pos(c, child, must_pos->value);
        assert(split_pos < must_pos->value);
        if (split_pos <= child->first_range->from) {
            allocate_out_of_registers(c);
        }
        interval_t *unhandled = interval_split_at(c, child, split_pos);
        sort_to_unhandled(a->unhandled, unhandled);
    }

    // child to slot
    interval_spill_slot(c, child);
}

/**
 * @param c
 * @param a
 * @param i
 * @param assigned_reg
 */
static void assign_interval(closure_t *c, allocate_t *a, interval_t *i, uint8_t assigned) {
    assertf(assigned > 0, "assign reg id must > 0");
    i->assigned = assigned; // interval 已经成果分配到了寄存器 assigned id,

    use_pos_t *stack_pos = interval_must_stack_pos(i); // 但是部分 pos 中，var 必须保持在 stack 中！
    if (!stack_pos) {
        return;
    }

    // spill current before current first use position
    spill_interval(c, a, i, stack_pos->value);
}

/**
 * Where current ends when its register is taken again at limit. An odd limit is a gap between instructions and the
 * transfer uses the gap itself: were current to end at the instruction before it, the output of that instruction could
 * take the register and overwrite it before the transfer reads it
 */
static int split_pos_before(closure_t *c, interval_t *current, int limit) {
    int pos = interval_find_optimal_split_pos(c, current, limit);
    return (limit & 1) && pos == limit - 1 ? limit : pos;
}

static bool allocate_whole_free_reg(closure_t *c, allocate_t *a);

void allocate_walk(closure_t *c) {
    allocate_t *a = malloc(sizeof(allocate_t));
    a->unhandled = unhandled_new(c);
    a->active = (live_list_t) {0};
    a->inactive = (live_list_t) {0};
    inactive_init(c, &a->inactive);
    a->call_ids = slice_new();
    if (interval_keep_callee_saved(c)) {
        // ids grow with the block order
        SLICE_FOR(c->blocks) {
            basic_block_t *block = SLICE_VALUE(c->blocks);
            LINKED_FOR(block->operations) {
                lir_op_t *op = LINKED_VALUE();
                if (lir_op_call(op)) {
                    slice_push(a->call_ids, (void *) (intptr_t) op->id);
                }
            }
        }
    }

    while (a->unhandled->count != 0) {
        a->current = (interval_t *) linked_pop(a->unhandled);
        //        assertf(a->current->assigned == 0, "interval must not assigned");
        if (a->current->assigned) {
            continue;
        }

        // the ones of active that are in a hole now, then the ones of inactive, fixed intervals too, that are not
        int position = a->current->first_range->from;
        live_step(&a->active, &a->inactive, position, false);
        live_step(&a->inactive, &a->active, position, true);

        // a child that starts at a call, split there for the registers the call clobbers: it waits in its slot across
        // the call only and comes back right after it, so the paths that do not make the call keep it in a register
        int call = a->current->is_const_float || interval_must_stack_pos(a->current) ? 0 :
                   call_starting(a, a->current);
        if (call > 0 && a->current->last_range->to > call + 1) {
            interval_t *rest = interval_split_at(c, a->current, call + 1);
            rest->after_call = true;
            interval_t *before = part_before(a->current);
            if (before) {
                rest->reg_hint = before;
            }
            sort_to_unhandled(a->unhandled, rest);
            spill_interval(c, a, a->current, 0);
            continue;
        }

        // back after a call: a register free from here on, used or not, else as any other part
        if (a->current->after_call && !interval_must_stack_pos(a->current) && allocate_whole_free_reg(c, a)) {
            continue;
        }

        use_pos_t *first_use = first_use_pos(a->current, 0);
        if (!first_use || first_use->kind == ALLOC_KIND_STACK) {
            spill_interval(c, a, a->current, 0);
            continue;
        }
        // interval 使用时间过短，无法分配寄存器
        use_pos_t *first_not = first_use_pos(a->current, ALLOC_KIND_STACK);
        if (first_use->kind != ALLOC_KIND_MUST && first_not &&
            first_not->value - first_use->value < ALLOC_USE_MIN) {
            spill_interval(c, a, a->current, 0);
            continue;
        }

        if (a->current->is_const_float) {
            spill_interval(c, a, a->current, 0);
            continue;
        }

        // current is phi def, set reg_hint
        if (a->current->phi_hints->count > 0) {
            for (int i = 0; i < a->current->phi_hints->count; ++i) {
                interval_t *hint_interval = a->current->phi_hints->take[i];
                if (hint_interval->assigned) {
                    a->current->reg_hint = hint_interval;
                    continue;
                }
            }
        }

        // 尝试为 current 分配寄存器
        bool processed = allocate_free_reg(c, a);
        if (processed) {
            continue;
        }

        // 如果当前的 var 的使用时间长,则可以考虑从正在使用的寄存器中抢一个过来
        bool allocated = allocate_block_reg(c, a);
        if (allocated) {
            live_push(&a->active, live_of(a->current));
        }
        // 分不到寄存器，只能 spill 了
    }
}

/**
 * 将 to 根据 interval 的 from 字段排序，值越小越靠前
 * i1 < i2 < i3 < to < i4 < i5
 * @param unhandled
 * @param to
 */
void sort_to_unhandled(linked_t *unhandled, interval_t *to) {
    if (unhandled->count == 0) {
        linked_push(unhandled, to);
        return;
    }

    linked_node *current = linked_first(unhandled);
    while (current->value != NULL) {
        if (unhandled_before(to, current->value)) {
            break;
        }
        current = current->succ;
    }
    //  to < current, 将 to 插入到 current 前面
    linked_insert_before(unhandled, current, to);
}

static uint8_t max_pos_index(const int list[UINT8_MAX]) {
    uint8_t max_index = 0;
    for (int i = 1; i < UINT8_MAX; ++i) {
        if (list[i] > list[max_index]) {
            max_index = i;
        }
    }

    return max_index;
}

// how far the register of select, which is in a hole where current starts, is free for current
static int inactive_free_until(closure_t *c, interval_t *current, live_t *select) {
    // the usual cases need no look at the ranges: select comes back after current ends, or inside its one range
    if (select->next > current->last_range->to ||
        (current->ranges->count == 1 && select->next < current->last_range->to)) {
        return interval_free_until(c, select->next);
    }
    return interval_next_intersect(c, current, select->interval);
}

// the position up to which each register is free for current
static void free_positions(closure_t *c, allocate_t *a, int *free_pos) {
    memset(free_pos, -1, sizeof(int) * alloc_reg_count());

    for (int i = 1; i < alloc_reg_count(); ++i) {
        if (!takes_reg(c, a->current, i)) {
            // already set 0
            continue;
        }
        set_pos(free_pos, i, INT32_MAX);
    }

    // active(已经分配到了 reg) interval 不予分配，所以 pos 设置为 0
    for (int i = 0; i < a->active.count; ++i) {
        live_t *select = &a->active.items[i];
        if (select->alloc_type == a->current->alloc_type) {
            set_pos(free_pos, select->assigned, 0);
        }
    }

    // ssa 表单中不会因为 redefine 产生 lifetime hole，只会由于 if-else block 产生少量的 hole
    for (int i = 0; i < a->inactive.count; ++i) {
        live_t *select = &a->inactive.items[i];
        if (select->alloc_type != a->current->alloc_type || free_pos[select->assigned] == 0) {
            continue;
        }

        int pos = inactive_free_until(c, a->current, select);
        assert(pos);
        // potions 表示两个 interval 重合，重合点之前都是可以自由分配的区域
        set_pos(free_pos, select->assigned, pos);
    }

    int vector_call = vector_call_pos(a, a->current);
    for (int i = 1; vector_call != INT32_MAX && i < alloc_reg_count(); ++i) {
        if (is_float_callee_saved(i)) {
            set_pos(free_pos, i, vector_call);
        }
    }
}

// a register free from the start of current, assigned up to where it is taken again; false when none is
static bool allocate_whole_free_reg(closure_t *c, allocate_t *a) {
    int free_pos[UINT8_MAX];
    free_positions(c, a, free_pos);
    uint8_t reg_id = find_free_reg(a, a->current, free_pos);
    // the register it had before the call, unless another stays free longer
    int from = a->current->first_range->from;
    uint8_t hint = find_hint_reg(a->current);
    if (hint && free_pos[hint] > from + 1 &&
        (free_pos[hint] >= a->current->last_range->to || !reg_id || free_pos[hint] >= free_pos[reg_id])) {
        reg_id = hint;
    } else if (reg_id) {
        // not the register another value back after the same call had before it, so that one can have it again
        bool taken[UINT8_MAX] = {0};
        LINKED_FOR(a->unhandled) {
            interval_t *next = LINKED_VALUE();
            if (next->first_range->from != from) {
                break;
            }
            if (next->after_call) {
                taken[find_hint_reg(next)] = true;
            }
        }
        if (taken[reg_id]) {
            uint8_t best = 0;
            for (int i = 1; i < alloc_reg_count(); ++i) {
                if (!taken[i] && free_pos[i] > from + 1 && (!best || free_pos[i] > free_pos[best])) {
                    best = i;
                }
            }
            if (best) {
                reg_id = best;
            }
        }
    }
    if (!reg_id || free_pos[reg_id] <= from + 1) {
        return false;
    }
    if (free_pos[reg_id] < a->current->last_range->to) {
        // taken again, such as by the next call, before it is used: it would only go back to its slot, so it waits there
        use_pos_t *first_use = first_use_pos(a->current, 0);
        if (!first_use || first_use->value >= free_pos[reg_id]) {
            return false;
        }
        // up to where the register is taken again; the rest goes on as a new part
        int split = split_pos_before(c, a->current, free_pos[reg_id]);
        if (split <= from) {
            return false;
        }
        sort_to_unhandled(a->unhandled, interval_split_at(c, a->current, split));
    }
    assign_interval(c, a, a->current, reg_id);
    live_push(&a->active, live_of(a->current));
    return true;
}

/**
 * 由于不需要 spill 任何寄存器，所以不需要考虑 fixed interval
 * @param c
 * @param a
 * @return
 */
bool allocate_free_reg(closure_t *c, allocate_t *a) {
    int free_pos[UINT8_MAX];
    free_positions(c, a, free_pos);

    // 找到空闲时间最长的寄存器,返回空闲直接最长的寄存器的 id
    uint8_t reg_id = find_free_reg(a, a->current, free_pos);
    if (!reg_id || free_pos[reg_id] == 0) {
        // 最长空闲的寄存器也不空闲
        return false;
    }

    // free_pos[reg_id] 和 a->current->first_range->start 如果只有 N 个空间空闲，
    // 且不是 must kind 需求,可以不分配寄存器
    // 虽然有可用的空闲寄存器，但是空闲时间过短，此时直接进行溢出
    // a register free for the whole of current is taken however short current is
    use_pos_t *first_use = first_use_pos(a->current, 0);
    if (first_use->kind != ALLOC_KIND_MUST && free_pos[reg_id] < a->current->last_range->to &&
        free_pos[reg_id] - a->current->first_range->from < ALLOC_USE_MIN) {
        spill_interval(c, a, a->current, 0);
        return true;
    }

    // current 是拆分过的寄存器范围，first_use 可能在找到的寄存器可用声明周期之后，此时分配寄存器是没有意义的
    // first_use 是否需要 must
    if (free_pos[reg_id] < first_use->value) {
        if (first_use->kind == ALLOC_KIND_MUST) { // first use 必须分配寄存器，所以需要 split 后再进行 spill
            int optimal_position = interval_find_optimal_split_pos(c, a->current, first_use->value);
            interval_t *child = interval_split_at(c, a->current, optimal_position);
            sort_to_unhandled(a->unhandled, child);
        }

        spill_interval(c, a, a->current, 0);
        return true;
    }

    // TODO last_range 之前可能存在 stack pos, find optimal split post 应该找到这之前
    // 有空闲的寄存器，但是空闲时间小于当前 current 的生命周期,需要 split current
    if (free_pos[reg_id] < a->current->last_range->to) {
        int limit = free_pos[reg_id];
        int optimal_position = split_pos_before(c, a->current, limit);
        if (optimal_position == a->current->first_range->from) {
            // 使用点进行切割, in the gap before an instruction that takes the register: a move at it goes behind it and
            // reads what it wrote
            optimal_position = limit & 1 ? limit : limit - 1;
        }

        // 从最佳位置切割 interval 得到 child, child 并不是一定会溢出，而是可能会再次被分配到寄存器(加入到 unhandled 中)
        interval_t *child = interval_split_at(c, a->current, optimal_position);
        sort_to_unhandled(a->unhandled, child);
    }

    assign_interval(c, a, a->current, reg_id);
    live_push(&a->active, live_of(a->current));
    return true;
}

/**

 * @param c
 * @param a
 * @return
 */
bool allocate_block_reg(closure_t *c, allocate_t *a) {
    // 用于判断寄存器的空闲时间
    // key is physical register index, value is position
    int use_pos[UINT8_MAX] = {0}; // use_pos 一定小于等于 block_pos
    int block_pos[UINT8_MAX] = {0}; // 设置 block pos 的同时需要隐式设置 use pos
    memset(use_pos, -1, sizeof(use_pos));
    memset(block_pos, -1, sizeof(block_pos)); // 用于记录寄存器从什么时候开始 block

    for (int reg_id = 1; reg_id < alloc_reg_count(); ++reg_id) {
        if (!takes_reg(c, a->current, reg_id)) {
            continue;
        }
        // 这里包含了 use_pos 的设置
        SET_BLOCK_POS(reg_id, INT32_MAX);
    }

    int vector_call = vector_call_pos(a, a->current);
    for (int reg_id = 1; vector_call != INT32_MAX && reg_id < alloc_reg_count(); ++reg_id) {
        if (is_float_callee_saved(reg_id)) {
            SET_BLOCK_POS(reg_id, vector_call);
        }
    }

    int first_from = a->current->first_range->from;
    // registers of the intervals that have no use left behind current, they live around a loop and are used again
    // by the next iteration
    bool carried[UINT8_MAX] = {false};
    // 遍历固定寄存器(active) TODO 固定间隔也进不来呀？
    for (int i = 0; i < a->active.count; ++i) {
        interval_t *select = a->active.items[i].interval;
        if (select->alloc_type != a->current->alloc_type) {
            continue;
        }

        assert(a->current->index != select->index);

        // 固定间隔本身就是 short range 了，但如果还在 current pos is active,so will set that block and use to 0
        if (select->fixed) {
            // 正在使用中的 fixed register,所有使用了该寄存器的 interval 都要让路
            SET_BLOCK_POS(select->assigned, 0);
        } else {
            // 找一个大于 current first use_position 的位置(可以为0，0 表示没找到)
            // 查找 active interval 的下一个使用位置,用来判断其空闲时长
            // two children split at the same position start together, such as the operands of one instruction that
            // were both spilled, the one assigned first is still active when the other is allocated
            assert(a->current->first_range->from >= select->first_range->from);

            int pos = 0;
            // 如果 select->first_from 和 first from 的差值 < 1, 则后续 split 分配会异常, 无法在 first_from 之前讲 select 进行 split
            // select interval  42 ~ 48 (must alloc in 42)
            // current interval 43 ~ 46 (should alloc in 46)
            // 如果将 select 的寄存器分配给 current, 则 select 需要在 43 之前(可选位置只有 42) 进行 split, 这是无法切割的

            if (a->current->first_range->from - select->first_range->from <= 1) {
                pos = 0;
            } else {
                // a use at first_from counts: the op that defines current reads select there, and select
                // is still active, so it lives on past the op and cannot give its register to current
                pos = interval_next_use_position(select, first_from - 1);
                carried[select->assigned] = pos == 0;
            }


            SET_USE_POS(select->assigned, pos);
        }
    }

    // 遍历非固定寄存器(active intersect current)
    // 如果 lifetime hole 没有和 current intersect 在 allocate free 的时候已经用完了
    int pos;
    for (int i = 0; i < a->inactive.count; ++i) {
        interval_t *select = a->inactive.items[i].interval;
        if (select->alloc_type != a->current->alloc_type) {
            continue;
        }
        assert(a->current->index != select->index);

        pos = inactive_free_until(c, a->current, &a->inactive.items[i]);
        assert(pos);

        if (select->fixed) {
            // 该 interval 虽然是固定 interval(short range), 但是当前正处于 hole 中
            // 所以在 pos 之前的位置都是可以使用该 assigned 对应都寄存器
            // 但是一旦到了 pos 位置，current 必须 split at and spill child
            SET_BLOCK_POS(select->assigned, pos);
        } else {
            // one that current never meets leaves its register to all of current, whatever it is used for later
            if (pos >= a->current->last_range->to) {
                continue;
            }
            pos = interval_next_use_position(select, first_from);
            SET_USE_POS(select->assigned, pos);
        }
    }

    // max use pos 表示空闲时间最长的寄存器(必定会有一个大于 0 的值, 因为寄存器从 1 开始算的)
    uint8_t reg_id = find_block_reg(a->current, use_pos, block_pos);

    // 经过多次 split，如果 first_use 是 must，其一定会小于所有 use_pos 和 block_pos, 从而分配到可用寄存器,然后在瞬间溢出
    use_pos_t *first_use = first_use_pos(a->current, 0);
    assert(first_use);

    // every register is held by a value that is used right away or by one that lives around a loop with no use
    // left in this pass, such as the constants of a vector kernel with more vectors than registers. A must use
    // cannot give up its register, so one of the loop values is spilled and the resolver loads it again at the
    // back edge
    if (!reg_id && first_use->kind == ALLOC_KIND_MUST) {
        for (int i = 1; i < alloc_reg_count(); ++i) {
            if (carried[i]) {
                reg_id = i;
                use_pos[i] = INT32_MAX;
                break;
            }
        }
    }

    // the values a call clobbered come back together right after it, those an inst clobbers move away together right before
    // it, and can take every register: the one used last of those the next instruction does not use gives its register up
    if (!reg_id && first_use->kind == ALLOC_KIND_MUST && first_use->value <= first_from + 1) {
        live_t *back = NULL;
        int back_use = 0;
        for (int i = 0; i < a->active.count; ++i) {
            interval_t *select = a->active.items[i].interval;
            // one the last instruction gives needs its register too
            use_pos_t *must = interval_must_reg_pos(select);
            if (select->alloc_type != a->current->alloc_type || (must && must->value <= first_use->value) ||
                first_from - select->first_range->from > 1 || block_pos[select->assigned] <= first_from + 1) {
                continue;
            }
            int use = interval_next_use_position(select, first_from - 1);
            use = use ? use : INT32_MAX;
            if (use > first_use->value && use > back_use) {
                back = &a->active.items[i];
                back_use = use;
            }
        }
        if (back) {
            reg_id = back->interval->assigned;
            use_pos[reg_id] = back_use;
            spill_interval(c, a, back->interval, 0);
            *back = live_of(back->interval);
        }
    }

    if (!reg_id || use_pos[reg_id] < first_use->value) {
        // 此处最典型的应用就是 current 被 call fixed interval 阻塞，需要溢出自身

        //  a->current,range 为 4 ~ 18, 且 4 是 mov output first use pos, 所以必须占用一个寄存器, 此时是否会进入到 use_pos[reg_id] < first_use ？
        //  假设所有的寄存器都被 active interval 占用， use_pos 记录的是 first_use + 1(指令之间的间隔是 2) 之后的使用位置(还在 active 就表示至少还有一个使用位置)
        //  则不可能出现，所有的 use_pos min <  first_use + 1, 必定是 use pos min(下一条指令) > first_use + 1, 即使 id = 6 指令是 call, 同样如此
        //  并不影响 id = 4 的位置拿一个寄存器来用。 call 指令并不会添加 use_pos, 只是添加了 range, 此时所有的物理寄存器被 block，
        if (first_use->kind == ALLOC_KIND_MUST && first_use->value == first_from) {
            // a phi result is written at the label of its block and only read later, when no register is free there
            // it starts on the stack and the resolver moves each predecessor's value to its slot
            if (!is_label_position(c, first_from)) {
                allocate_out_of_registers(c);
                assert(false && "cannot spill and spilt current, use_pos collect exception");
            }
            first_use->kind = ALLOC_KIND_SHOULD;
        }

        //  active/inactive interval 的下一个 pos 都早于 current first use pos, 所以最好直接 spill 整个 current
        // assign spill slot to current
        spill_interval(c, a, a->current, 0);
    } else if (block_pos[reg_id] >= a->current->last_range->to) { // TODO 测试
        // block_pos 是由于 fixed 强制使用而产生的 pos, 此时寄存器必须要溢出
        // 一般都会进入到这一条件中
        // reg_id 对应的寄存器的空闲时间 大于 current.first_use 但是小于 current->last_range->to
        // 不过 block_use[reg_id] 则是大于 current->last_range->to，所以可以将整个寄存器直接分配给 current， 不用考虑 block 的问题
        // 所有和 current intersecting 的 interval 都需要在 current start 之前 split 并且 spill 到内存中
        // 当然，如果 spilt child interval 存在 use pos 必须要加载 reg, 则需要二次 spilt into unhandled
        for (int k = 0; k < a->active.count; ++k) {
            interval_t *i = a->active.items[k].interval;
            if (i->assigned != reg_id) {
                continue;
            }

            // 检查 i 与 current 是否存在交集，如果存在交集 i 才需要进行在 first_from 之前进行 spill
            if (!interval_is_intersect(a->current, i)) {
                continue;
            }

            // 寄存器分配给了 current, 所以需要将 i 在 first_form 之前的部分 spill 到内存中
            // first_use 表示必须在 first_use 之前 spill, 否则会影响 current 使用 reg_id
            spill_interval(c, a, i, first_from);
            a->active.items[k] = live_of(i);
        }

        for (int k = 0; k < a->inactive.count; ++k) {
            interval_t *i = a->inactive.items[k].interval;
            if (i->assigned != reg_id) {
                continue;
            }
            if (!interval_is_intersect(a->current, i)) {
                continue;
            }

            if (!i->fixed) {
                spill_interval(c, a, i, first_from);
                a->inactive.items[k] = live_of(i);
            }
        }

        // assign register reg to interval current
        assign_interval(c, a, a->current, reg_id);
        return true;
    } else {
        // 1. current.first_use < use_pos < current.last_use
        // 2. block_pos < current.last_use
        // 虽然 first use pos < reg_index 对应的 interval 的使用位置，但是
        // current start ~ end 之间被 block_pos 所截断，所以必须 split  current in block pos 之前, child in to unhandled list
        // split and spill interval active/inactive intervals for reg
        for (int k = 0; k < a->active.count; ++k) {
            interval_t *i = a->active.items[k].interval;
            if (i->assigned != reg_id) {
                continue;
            }
            spill_interval(c, a, i, first_from);
            a->active.items[k] = live_of(i);
        }
        for (int k = 0; k < a->inactive.count; ++k) {
            interval_t *i = a->inactive.items[k].interval;
            if (i->assigned != reg_id) {
                continue;
            }

            // fixed interval 无法 spill
            if (i->fixed) {
                continue;
            }

            spill_interval(c, a, i, first_from);
            a->inactive.items[k] = live_of(i);
        }

        // split current at block_pos(block pos 必须强制溢出)
        int split_current_pos = split_pos_before(c, a->current, block_pos[reg_id]);
        interval_t *child = interval_split_at(c, a->current, split_current_pos);
        sort_to_unhandled(a->unhandled, child);

        // assign register reg to interval current
        assign_interval(c, a, a->current, reg_id);
        return true;
    }

    return false;
}
