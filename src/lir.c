#include "lir.h"
#include "utils/stack.h"


closure_t *lir_closure_new(ast_fndef_t *fndef) {
    closure_t *c = NEW(closure_t);

    if (fndef->linkid) {
        c->linkident = fndef->linkid;
    } else {
        c->linkident = fndef->symbol_name;
    }

    c->operations = linked_new();
    c->text_count = 0;
    c->asm_operations = slice_new();
    c->asm_build_temps = slice_new();
    c->asm_symbols = slice_new();
    c->local_imm_table = table_new();
    c->entry = NULL;
    c->var_defs = slice_new();
    c->blocks = slice_new(); // basic_block_t

    c->ret_targets = stack_new();
    c->ret_labels = stack_new();
    c->continue_labels = stack_new();
    c->break_labels = stack_new();
    c->defer_scopes = stack_new();

    c->ssa_globals = slice_new();
    c->ssa_globals_table = table_new();
    c->ssa_var_blocks = table_new();
    c->ssa_var_block_exists = table_new();

    c->match_has_ret = table_new();

    c->interval_table = table_new();

    // 在需要使用的时候再初始化
    //    c->closure_vars = slice_new();
    //    c->closure_var_table = table_new();

    c->stack_offset = 0;
    c->stack_vars = slice_new();
    c->loop_count = 0;
    c->loop_ends = slice_new();
    c->loop_headers = slice_new();

    c->interval_count = alloc_reg_count() + 1;

    fndef->closure = c;
    c->fndef = fndef;

    c->stack_gc_bits = bitmap_new(1024);
    c->stack_aggs = slice_new();
    c->stack_pins = table_new();
    c->callee_saved = slice_new();
    return c;
}

lir_operand_t *lir_reg_operand(uint8_t index, type_t t) {
    reg_t *reg = reg_select(index, t.map_imm_kind);
    assert(reg);
    return operand_new(LIR_OPERAND_REG, reg);
}

// a copy larger than this becomes one LIR_OPCODE_MEMCPY that the native stage expands, a smaller one stays a move per word
#define LIR_MEMCPY_INLINE_LIMIT 64

linked_t *lir_memory_mov(module_t *m, uint64_t size, lir_operand_t *dst, lir_operand_t *src) {
    linked_t *result = linked_new();

    // 1. 提前进行提取(indirect_addr -> var)，避免后续进行 indirect_addr_operand 时产生垃圾重复指令
    // 2. lower 阶段，env values 产生的 indirect_addr 导致更严重的问题，indirect_addr_operand 中使用的 OP_PUSH 指令异常
    //    lower 阶段 OP_PUSH 宏不生效。
    if (dst->assert_type == LIR_OPERAND_INDIRECT_ADDR || dst->assert_type == LIR_OPERAND_STACK) {
        lir_operand_t *temp = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
        linked_push(result, lir_op_move(temp, dst));
        dst = temp;
    }

    if (src->assert_type == LIR_OPERAND_INDIRECT_ADDR || src->assert_type == LIR_OPERAND_STACK) {
        lir_operand_t *temp = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
        linked_push(result, lir_op_move(temp, src));
        src = temp;
    }

    if (size > LIR_MEMCPY_INLINE_LIMIT) {
        // MEMCPY takes both addresses in registers
        if (dst->assert_type != LIR_OPERAND_VAR && dst->assert_type != LIR_OPERAND_REG) {
            lir_operand_t *temp = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
            linked_push(result, lir_op_move(temp, dst));
            dst = temp;
        }
        if (src->assert_type != LIR_OPERAND_VAR && src->assert_type != LIR_OPERAND_REG) {
            lir_operand_t *temp = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
            linked_push(result, lir_op_move(temp, src));
            src = temp;
        }
        slice_t *inputs = slice_new();
        slice_push(inputs, dst);
        slice_push(inputs, src);
        if (size > LIR_MEMCPY_UNROLL_MAX) {
            lir_operand_t *count = temp_var_operand(m, type_kind_new(TYPE_UINT64));
            linked_push(result, lir_op_move(count, int_operand(size / lir_memcpy_step())));
            slice_push(inputs, count);
        }
        lir_operand_t *data = temp_var_operand(m, type_kind_new(BUILD_ARCH == ARCH_RISCV64 ? TYPE_FLOAT64 : TYPE_V128));
        linked_push(result, lir_op_memcpy(inputs, data, size));
        return result;
    }

    uint64_t remind = size;
    uint64_t offset = 0;
    while (remind > 0) {
        uint64_t count = 0;
        uint64_t item_size = 0; // unit byte
        type_kind kind;
        if (remind >= QWORD) {
            kind = TYPE_UINT64;
            item_size = QWORD;
        } else if (remind >= DWORD) {
            kind = TYPE_UINT32;
            item_size = DWORD;
        } else if (remind >= WORD) {
            kind = TYPE_UINT16;
            item_size = WORD;
        } else {
            kind = TYPE_UINT8;
            item_size = BYTE;
        }

        count = remind / item_size;
        for (int i = 0; i < count; ++i) {
            lir_operand_t *temp_var = temp_var_operand(m, type_kind_new(kind));
            lir_operand_t *temp_src = indirect_addr_operand(m, type_kind_new(kind), src, offset);
            lir_operand_t *temp_dst = indirect_addr_operand(m, type_kind_new(kind), dst, offset);
            linked_push(result, lir_op_move(temp_var, temp_src));
            linked_push(result, lir_op_move(temp_dst, temp_var));
            offset += item_size;
        }

        remind -= count * item_size;
    }

    return result;
}

lir_op_t **lir_op_array(linked_t *operations, int *n) {
    lir_op_t **ops = calloc(operations->count + 1, sizeof(lir_op_t *));
    int i = 0;
    LINKED_FOR(operations) {
        ops[i++] = LINKED_VALUE();
    }
    *n = i;
    return ops;
}

bool *lir_loop_spans(lir_op_t **ops, int n) {
    bool *marks = calloc(n + 1, sizeof(bool));
    table_t *pos = table_new();
    for (int i = 0; i < n; ++i) {
        if (ops[i]->code == LIR_OPCODE_LABEL) {
            table_set(pos, ((lir_symbol_label_t *) ops[i]->output->value)->ident, (void *) (intptr_t) (i + 1));
        }
    }
    for (int i = 0; i < n; ++i) {
        lir_op_t *op = ops[i];
        if (op->code == LIR_OPCODE_LABEL || !op->output || op->output->assert_type != LIR_OPERAND_SYMBOL_LABEL) {
            continue;
        }
        char *ident = ((lir_symbol_label_t *) op->output->value)->ident;
        for (int k = (int) (intptr_t) table_get(pos, ident) - 1; k >= 0 && k <= i; ++k) {
            marks[k] = true;
        }
    }
    table_free(pos);
    return marks;
}
