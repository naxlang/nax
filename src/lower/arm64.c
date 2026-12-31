#include "arm64.h"
#include "arm64_abi.h"
#include "lower.h"
#include "src/binary/encoding/arm64/fmov_imm8.h"
#include "src/binary/encoding/arm64/logical_imm.h"

static lir_operand_t *arm64_convert_use_var(closure_t *c, linked_t *list, lir_operand_t *operand) {
    assert(c);
    assert(list);
    assert(operand);

    lir_operand_t *temp = temp_var_operand_with_alloc(c->module, lir_operand_type(operand));
    assert(temp);

    linked_push(list, lir_op_move(temp, operand));
    return lir_reset_operand(temp, operand->pos);
}

/**
 * 将 symbol 转换为 lea ptr + indirect 形式
 */
static lir_operand_t *arm64_convert_lea_symbol_var(closure_t *c, linked_t *list, lir_operand_t *symbol_var_operand) {
    assert(c);
    assert(list);
    assert(symbol_var_operand);
    assert(c->module);

    lir_operand_t *symbol_ptr = temp_var_operand_with_alloc(c->module, type_kind_new(TYPE_ANYPTR));
    assert(symbol_ptr);

    linked_push(list, lir_op_lea(symbol_ptr, symbol_var_operand));

    // result 集成原始的 type
    lir_operand_t *result = indirect_addr_operand(c->module, lir_operand_type(symbol_var_operand), symbol_ptr, 0);
    assert(result);

    return lir_reset_operand(result, symbol_var_operand->pos);
}

static linked_t *arm64_lower_imm(closure_t *c, lir_op_t *op, linked_t *symbol_operations) {
    assert(c);
    assert(op);

    linked_t *list = linked_new();
    assert(list);

    slice_t *imm_operands = extract_op_operands(op, FLAG(LIR_OPERAND_IMM), 0, false);
    assert(imm_operands);

    for (int i = 0; i < imm_operands->count; ++i) {
        lir_operand_t *imm_operand = imm_operands->take[i];
        assert(imm_operand);

        lir_imm_t *imm = imm_operand->value;
        assert(imm);

        if (imm->kind != TYPE_RAW_STRING && !is_float(imm->kind)) {
            continue;
        }

        // +0.0 (all bits clear) has no fmov immediate: it is `fmov d, xzr`, a CLR of the register, instead of a load
        // from a symbol
        if (is_float(imm->kind) && imm->uint_value == 0) {
            char *key = imm->kind == TYPE_FLOAT32 ? "z32" : "z64";
            lir_operand_t *local_var_operand = table_get(c->local_imm_table, key);
            if (local_var_operand == NULL) {
                local_var_operand = temp_var_operand(c->module, type_kind_new(imm->kind));
                lir_var_t *var = local_var_operand->value;
                var->flag |= FLAG(LIR_FLAG_CONST);
                var->imm_value.uint_value = 0;
                linked_t *remat_ops = linked_new();
                linked_push(remat_ops, lir_op_new(LIR_OPCODE_CLR, NULL, NULL, local_var_operand));
                var->remat_ops = remat_ops;
                linked_push(symbol_operations, lir_op_nop_def(local_var_operand));
                table_set(c->local_imm_table, key, local_var_operand);
            }
            lir_operand_t *temp_operand = lir_reset_operand(local_var_operand, imm_operand->pos);
            lir_var_t *var = temp_operand->value;
            var->flag |= FLAG(LIR_FLAG_CONST);
            imm_operand->assert_type = temp_operand->assert_type;
            imm_operand->value = temp_operand->value;
            continue;
        }

        // arm64 浮点 const 特殊优化, 不需要借助 global symbol， 直接基于 closure table 即可
        if (is_float(imm->kind) && arm64_fmov_double_to_imm8(imm->f64_value) != 0xFF) {
            char *key = itoa(imm->int_value);

            lir_operand_t *local_var_operand = table_get(c->local_imm_table, key);
            if (local_var_operand == NULL) {
                local_var_operand = temp_var_operand(c->module, type_kind_new(imm->kind));
                // an imm of its own: another op may hold this one, and wants the value
                lir_imm_t *imm8 = NEW(lir_imm_t);
                *imm8 = *imm;
                imm8->uint_value = arm64_fmov_double_to_imm8(imm->f64_value);
                lir_operand_t *new_imm_operand = lir_reset_operand(operand_new(LIR_OPERAND_IMM, imm8), LIR_FLAG_FIRST);

                lir_var_t *var = local_var_operand->value; // def
                var->flag |= FLAG(LIR_FLAG_CONST);
                var->imm_value.uint_value = imm8->uint_value;

                // 创建 remat_ops 模板 (FMOV imm8)
                linked_t *remat_ops = linked_new();
                linked_push(remat_ops, lir_op_move(local_var_operand, new_imm_operand));
                var->remat_ops = remat_ops;

                // 虚拟模板指令，后续会被直接 spill 删除
                linked_push(symbol_operations, lir_op_nop_def(local_var_operand));


                table_set(c->local_imm_table, key, local_var_operand);
            }

            // change imm to local var
            lir_operand_t *temp_operand = lir_reset_operand(local_var_operand, imm_operand->pos);
            lir_var_t *var = temp_operand->value;
            var->flag |= FLAG(LIR_FLAG_CONST);
            var->imm_value.uint_value = imm->uint_value;

            imm_operand->assert_type = temp_operand->assert_type;
            imm_operand->value = temp_operand->value;
            continue;
        }

        lower_imm_symbol(c, imm_operand, list, symbol_operations);
    }

    return list;
}

/**
 * symbol_var 需要通过 adrp 的形式寻址，所以这里进行 lea 形式改写， lea 在 native 阶段会改写成 adrp 的形式，注意此处只能基于 int 类型寄存器处理
 * 通过 lea 将符号地址加载到 int 类型寄存器, 假设是 x0 中后，后续的使用需要通过 indirect 来获取 x0 中的值
 *
 * 所有的 symbol_var 都会被改造成 lea 指令的形式
 * @param c
 * @param op
 * @return
 */
static linked_t *arm64_lower_symbol_var(closure_t *c, lir_op_t *op) {
    assert(c);
    assert(op);

    linked_t *list = linked_new();
    assert(list);

    if (op->code == LIR_OPCODE_LEA || op->code == LIR_OPCODE_LABEL) {
        return list;
    }

    if (lir_op_branch_cmp(op)) {
        if (op->first && op->first->assert_type == LIR_OPERAND_SYMBOL_VAR) {
            op->first = arm64_convert_lea_symbol_var(c, list, op->first);
        }

        if (op->second && op->second->assert_type == LIR_OPERAND_SYMBOL_VAR) {
            op->second = arm64_convert_lea_symbol_var(c, list, op->second);
        }
        return list;
    }

    if (op->first && op->first->assert_type == LIR_OPERAND_SYMBOL_VAR) {
        op->first = arm64_convert_lea_symbol_var(c, list, op->first);
    }

    if (op->second && op->second->assert_type == LIR_OPERAND_SYMBOL_VAR) {
        op->second = arm64_convert_lea_symbol_var(c, list, op->second);
    }

    if (op->output && op->output->assert_type == LIR_OPERAND_SYMBOL_VAR) {
        op->output = arm64_convert_lea_symbol_var(c, list, op->output);
    }

    return list;
}


/**
 * 按照 arm64 规定
 * first 必须是寄存器, second 必须是寄存器或者立即数
 */
static linked_t *arm64_lower_cmp(closure_t *c, lir_op_t *op) {
    linked_t *list = linked_new();

    // `cmp reg, #imm` takes the immediate as its second operand: an integer immediate on the left is swapped to the
    // right, instead of being loaded into a register first
    if (op->first->assert_type == LIR_OPERAND_IMM && op->second->assert_type != LIR_OPERAND_IMM &&
        !is_float(lir_operand_type(op->first).map_imm_kind)) {
        lir_opcode_t mirror = lir_cmp_mirror(op->code);
        if (mirror) {
            // the operand flags say which side of the op a var is on, the allocator reads them
            lir_operand_t *imm = op->first;
            op->first = lir_reset_operand(op->second, LIR_FLAG_FIRST);
            op->second = lir_reset_operand(imm, LIR_FLAG_SECOND);
            op->code = mirror;
        }
    }

    if (!lir_operand_in_reg(op->first)) {
        op->first = arm64_convert_use_var(c, list, op->first);
    }

    if (!lir_operand_in_reg(op->second) && op->second->assert_type != LIR_OPERAND_IMM) {
        op->second = arm64_convert_use_var(c, list, op->second);
    }

    linked_push(list, op);

    // 这会导致 def 消失，可为什么 def 是 indirect addr 这也很奇怪
    if (lir_op_scc(op) && !lir_operand_in_reg(op->output)) {
        lir_operand_t *temp = temp_var_operand_with_alloc(c->module, lir_operand_type(op->output));
        assert(temp);

        lir_operand_t *dst = op->output;
        op->output = lir_reset_operand(temp, op->output->pos);

        linked_push(list, lir_op_move(dst, op->output));
    }

    return list;
}

// and, orr and eor take some immediates themselves
static bool arm64_takes_logical_imm(lir_op_t *op) {
    if (!lir_code_logical(op->code) || op->second->assert_type != LIR_OPERAND_IMM) {
        return false;
    }
    lir_imm_t *imm = op->second->value;
    uint64_t value = imm->kind == TYPE_BOOL ? imm->bool_value : imm->uint_value;
    int64_t size = type_kind_sizeof(lir_operand_type(op->output).map_imm_kind);
    return arm64_logical_imm(value, size == QWORD ? QWORD : DWORD) >= 0;
}

static linked_t *arm64_lower_ternary(closure_t *c, lir_op_t *op) {
    assert(op->first && op->output);

    linked_t *list = linked_new();

    // 所有的三元运算的 output 和 first 必须是 var, 这样才能分配到寄存器
    if (!lir_operand_in_reg(op->first) && !(c->in_asm && lir_op_extend_load(op))) {
        op->first = arm64_convert_use_var(c, list, op->first);
    }

    if ((op->code == LIR_OPCODE_MUL ||
         op->code == LIR_OPCODE_UMULH ||
         op->code == LIR_OPCODE_SMULH ||
         op->code == LIR_OPCODE_UDIV ||
         op->code == LIR_OPCODE_UREM ||
         op->code == LIR_OPCODE_SDIV ||
         op->code == LIR_OPCODE_SREM ||
         lir_code_logical(op->code) ||
         op->code == LIR_OPCODE_FMIN ||
         op->code == LIR_OPCODE_FMAX) &&
        !lir_operand_in_reg(op->second) && !arm64_takes_logical_imm(op)) {
        op->second = arm64_convert_use_var(c, list, op->second);
    }

    linked_push(list, op);

    // 如果 output 不是 var 会导致 arm64 指令异常
    if (!lir_operand_in_reg(op->output)) {
        lir_operand_t *temp = temp_var_operand_with_alloc(c->module, lir_operand_type(op->output));
        assert(temp);

        lir_operand_t *dst = op->output;
        op->output = lir_reset_operand(temp, op->output->pos);

        linked_push(list, lir_op_move(dst, op->output));
    }

    return list;
}

/**
 * SELECT a, b, t, f compares a register a with b, as a compare does (an integer immediate a is swapped to b), and
 * csel takes t or f from registers
 */
static linked_t *arm64_lower_select(closure_t *c, lir_op_t *op) {
    linked_t *list = linked_new();
    slice_t *args = op->first->value;
    bool int_cmp = !is_float(lir_operand_type(args->take[0]).map_imm_kind);
    if (int_cmp && ((lir_operand_t *) args->take[0])->assert_type == LIR_OPERAND_IMM) {
        lir_operand_t *imm = args->take[0];
        args->take[0] = args->take[1];
        args->take[1] = imm;
        op->cond = lir_cmp_mirror(op->cond);
    }
    for (int i = 0; i < args->count; ++i) {
        lir_operand_t *o = args->take[i];
        if (!lir_operand_in_reg(o) && !(i == 1 && int_cmp && o->assert_type == LIR_OPERAND_IMM)) {
            args->take[i] = arm64_convert_use_var(c, list, o);
        }
    }
    linked_push(list, op);
    return list;
}

// the safepoint loads the preempt flag in x16 and branches on it, the allocator keeps x16 free there
static linked_t *arm64_lower_safepoint(closure_t *c, lir_op_t *op) {
    linked_t *list = linked_new();
    linked_push(list, lir_op_new(op->code, NULL, NULL, operand_new(LIR_OPERAND_REG, x16)));
    return list;
}

/**
 * lea sym -> [t]
 * -->
 * lea sym -> t0
 * mov t0 -> [t] // t0 存储的已经是地址了，直接 mov 过去就行
 *
 * @param c
 * @param op
 * @return
 */
static linked_t *arm64_lower_lea(closure_t *c, lir_op_t *op) {
    linked_t *list = linked_new();
    linked_push(list, op);

    // 这会导致 def 消失，可为什么 def 是 indirect addr 这也很奇怪
    if (!lir_operand_in_reg(op->output)) {
        lir_operand_t *temp = temp_var_operand_with_alloc(c->module, lir_operand_type(op->output));
        assert(temp);

        lir_operand_t *dst = op->output;
        op->output = lir_reset_operand(temp, op->output->pos);

        linked_push(list, lir_op_move(dst, op->output));
    }

    return list;
}

/**
 * Lower FMA instructions (MADD/MSUB/FMADD/FMSUB)
 * 将 first, second, addend 操作数转换为 VAR，从而让寄存器分配能够分配寄存器
 *
 * FMA instruction format:
 *   first: mul_first (Rn)
 *   second: mul_second (Rm)
 *   addend: addend/minuend (Ra)
 *   output: result (Rd)
 *
 * @param c
 * @param op
 * @return
 */
static linked_t *arm64_lower_fma(closure_t *c, lir_op_t *op) {
    linked_t *list = linked_new();

    // first 必须是 VAR
    if (!lir_operand_in_reg(op->first)) {
        op->first = arm64_convert_use_var(c, list, op->first);
    }

    // second 必须是 VAR
    if (!lir_operand_in_reg(op->second)) {
        op->second = arm64_convert_use_var(c, list, op->second);
    }

    // addend 必须是 VAR
    if (!lir_operand_in_reg(op->addend)) {
        op->addend = arm64_convert_use_var(c, list, op->addend);
    }

    linked_push(list, op);

    // 如果 output 不是 VAR 则需要额外的 MOV
    if (!lir_operand_in_reg(op->output)) {
        lir_operand_t *temp = temp_var_operand_with_alloc(c->module, lir_operand_type(op->output));
        assert(temp);

        lir_operand_t *dst = op->output;
        op->output = lir_reset_operand(temp, op->output->pos);

        linked_push(list, lir_op_move(dst, op->output));
    }

    return list;
}

// an immediate whose bits are all zero: 0, false, null, +0.0
static bool arm64_zero_imm(lir_imm_t *imm) {
    if (is_integer(imm->kind) || imm->kind == TYPE_BOOL || imm->kind == TYPE_ANYPTR) {
        return imm->int_value == 0;
    }
    if (imm->kind == TYPE_FLOAT32) {
        uint32_t bits;
        memcpy(&bits, &imm->f32_value, sizeof(bits));
        return bits == 0;
    }
    if (imm->kind == TYPE_FLOAT64) {
        uint64_t bits;
        memcpy(&bits, &imm->f64_value, sizeof(bits));
        return bits == 0;
    }
    return false;
}

/**
 * A call of the libm float function floor/ceil/trunc/round/sqrt (the f32 forms end in 'f') becomes its instruction:
 * no call, so no spill of the live float registers around it and the caller may stay a leaf. asm keeps its calls
 */
static void arm64_lower_fmath(closure_t *c, lir_op_t *op) {
    if (c->fndef->is_asm || op->code != LIR_OPCODE_CALL || op->raw_call || !op->output ||
        op->output->assert_type != LIR_OPERAND_VAR || op->first->assert_type != LIR_OPERAND_SYMBOL_LABEL) {
        return;
    }
    slice_t *args = op->second->value;
    if (!args || args->count != 1) {
        return;
    }
    type_kind kind = lir_operand_type(args->take[0]).map_imm_kind;
    if (!is_float(kind) || lir_operand_type(op->output).map_imm_kind != kind) {
        return;
    }
    char *ident = ((lir_symbol_label_t *) op->first->value)->ident;
    char *names[] = {"floor", "ceil", "trunc", "round", "sqrt"};
    lir_opcode_t codes[] = {ARM64_OPCODE_FRINTM, ARM64_OPCODE_FRINTP, ARM64_OPCODE_FRINTZ, ARM64_OPCODE_FRINTA,
                            LIR_OPCODE_FSQRT};
    for (int i = 0; i < 5; ++i) {
        size_t n = strlen(names[i]);
        if (strncmp(ident, names[i], n) != 0) {
            continue;
        }
        char *suffix = kind == TYPE_FLOAT32 ? "f" : "";
        if (str_equal(ident + n, suffix)) {
            op->code = codes[i];
            op->first = lir_reset_operand(args->take[0], LIR_FLAG_FIRST);
            op->second = NULL;
        }
        return;
    }
}

static void arm64_lower_block(closure_t *c, basic_block_t *block) {
    assert(c);
    assert(block);
    c->in_asm = block->is_asm;

    linked_t *operations = linked_new();
    LINKED_FOR(block->operations) {
        lir_op_t *op = LINKED_VALUE();

        // an inst call takes its operands as they are
        if (op->code == LIR_OPCODE_RAW_ASM) {
            linked_push(operations, op);
            continue;
        }

        arm64_lower_fmath(c, op);

        // a zero stored to memory is a store of the zero register (CLV), with no register to load it in (before the
        // immediates: a float zero would be loaded from a constant first)
        if (op->code == LIR_OPCODE_MOVE && op->first->assert_type == LIR_OPERAND_IMM &&
            (op->output->assert_type == LIR_OPERAND_INDIRECT_ADDR || op->output->assert_type == LIR_OPERAND_STACK) &&
            arm64_zero_imm(op->first->value)) {
            op->code = LIR_OPCODE_CLV;
            op->first = NULL;
            linked_concat(operations, arm64_lower_symbol_var(c, op));
            linked_push(operations, op);
            continue;
        }

        linked_t *symbol_operations = linked_new();
        linked_concat(operations, arm64_lower_imm(c, op, symbol_operations));

        if (symbol_operations->count > 0) {
            basic_block_t *first_block = c->blocks->take[0];
            linked_t *insert_operations = first_block->operations;
            if (block->id == first_block->id) {
                insert_operations = operations;
            }

            // maybe empty
            linked_node *insert_head = insert_operations->front->succ->succ; // safepoint
            // a .x function has none: when its body is a loop, this is the jump to it
            if (insert_head && insert_head->value && lir_op_branch(insert_head->value)) {
                insert_head = insert_head->prev;
            }

            for (linked_node *sym_node = symbol_operations->front; sym_node != symbol_operations->rear; sym_node = sym_node->succ) {
                lir_op_t *sym_op = sym_node->value;
                insert_head = linked_insert_after(insert_operations, insert_head, sym_op);
            }
        }

        linked_concat(operations, arm64_lower_symbol_var(c, op));

        if (lir_op_call(op) && op->second->value != NULL) {
            linked_t *call_operations = arm64_lower_call(c, op);
            for (linked_node *call_node = call_operations->front; call_node != call_operations->rear;
                 call_node = call_node->succ) {
                lir_op_t *temp_op = call_node->value;

                linked_concat(operations, arm64_lower_symbol_var(c, temp_op));

                if (temp_op->code == LIR_OPCODE_MOVE && !lir_can_mov(temp_op)) {
                    temp_op->first = arm64_convert_use_var(c, operations, temp_op->first);
                    linked_push(operations, temp_op);
                    continue;
                }

                linked_push(operations, temp_op);
            }
            continue;
        }

        if (op->code == LIR_OPCODE_FN_BEGIN) {
            linked_t *fn_begin_operations = arm64_lower_fn_begin(c, op);
            for (linked_node *fn_begin_node = fn_begin_operations->front; fn_begin_node != fn_begin_operations->rear;
                 fn_begin_node = fn_begin_node->succ) {
                lir_op_t *temp_op = fn_begin_node->value;
                linked_concat(operations, arm64_lower_symbol_var(c, temp_op));

                if (temp_op->code == LIR_OPCODE_MOVE && !lir_can_mov(temp_op)) {
                    temp_op->first = arm64_convert_use_var(c, operations, temp_op->first);
                    linked_push(operations, temp_op);
                    continue;
                }

                linked_push(operations, temp_op);
            }
            continue;
        }

        if (op->code == LIR_OPCODE_RETURN) {
            linked_concat(operations, arm64_lower_return(c, op));
            continue;
        }

        if (op->code == LIR_OPCODE_SAFEPOINT) {
            linked_concat(operations, arm64_lower_safepoint(c, op));
            continue;
        }

        // a var a RETURN returns lives in the caller's return buffer (x8), so its value needs no copy there
        if (op->code == LIR_OPCODE_LEA && c->return_big_operand &&
            op->first->assert_type == LIR_OPERAND_STACK && op->output->assert_type == LIR_OPERAND_VAR &&
            closure_nrvo(c, ((lir_var_t *) op->output->value)->ident)) {
            linked_push(operations, lir_op_move(op->output, c->return_big_operand));
            continue;
        }

        if (op->code == LIR_OPCODE_LEA) {
            linked_concat(operations, arm64_lower_lea(c, op));
            continue;
        }

        if (op->code == LIR_OPCODE_SELECT) {
            linked_concat(operations, arm64_lower_select(c, op));
            continue;
        }

        if (lir_op_ternary(op) || lir_op_fmath(op) || op->code == LIR_OPCODE_NOT || op->code == LIR_OPCODE_NEG ||
            lir_op_convert(op) || op->code == LIR_OPCODE_FMIN || op->code == LIR_OPCODE_FMAX) {
            linked_concat(operations, arm64_lower_ternary(c, op));
            continue;
        }

        if (lir_op_contain_cmp(op)) {
            linked_concat(operations, arm64_lower_cmp(c, op));
            continue;
        }

        if (op->code == LIR_OPCODE_MOVE && !lir_can_mov(op)) {
            op->first = arm64_convert_use_var(c, operations, op->first);
            linked_push(operations, op);
            continue;
        }

        linked_push(operations, op);
    }

    block->operations = operations;
}

typedef struct {
    lir_op_t *op;
    basic_block_t *block;
    int at; // the index of op in its block
    lir_operand_t *operand; // the [T + offset] it reads or writes
    lir_operand_t **slot; // the field of op that holds it
    uint8_t pos;
    bool store;
} scalar_access_t;

typedef struct {
    lir_op_t *lea;
    basic_block_t *block;
    linked_node *node;
    bool bad;
    slice_t *accesses;
} scalar_temp_t;

static void scalar_visit(table_t *temps, lir_operand_t **slot, uint8_t pos, lir_op_t *op, basic_block_t *block,
                         int at) {
    lir_operand_t *o = slot ? *slot : NULL;
    if (!o) {
        return;
    }
    switch (o->assert_type) {
        case LIR_OPERAND_VAR: {
            scalar_temp_t *t = table_get(temps, ((lir_var_t *) o->value)->ident);
            if (t && !(op == t->lea && o == op->output)) {
                t->bad = true;
            }
            return;
        }
        case LIR_OPERAND_INDIRECT_ADDR: {
            lir_indirect_addr_t *addr = o->value;
            if (addr->index && addr->index->assert_type == LIR_OPERAND_VAR) {
                scalar_temp_t *t = table_get(temps, ((lir_var_t *) addr->index->value)->ident);
                if (t) {
                    t->bad = true;
                }
            }
            if (!addr->base || addr->base->assert_type != LIR_OPERAND_VAR) {
                return;
            }
            scalar_temp_t *t = table_get(temps, ((lir_var_t *) addr->base->value)->ident);
            if (!t) {
                return;
            }
            if (op->code == LIR_OPCODE_LEA || addr->index || !is_number(addr->type.map_imm_kind) || block->is_asm) {
                t->bad = true;
                return;
            }
            if (!pos) {
                t->bad = true; // in a list of args, which other ops may share
                return;
            }
            scalar_access_t *a = NEW(scalar_access_t);
            a->op = op;
            a->block = block;
            a->at = at;
            a->operand = o;
            a->slot = slot;
            a->pos = pos;
            a->store = o == op->output;
            slice_push(t->accesses, a);
            return;
        }
        case LIR_OPERAND_ARGS: {
            slice_t *args = o->value;
            for (int i = 0; i < args->count; ++i) {
                scalar_visit(temps, (lir_operand_t **) &args->take[i], 0, op, block, at);
            }
            return;
        }
        case LIR_OPERAND_PHI_BODY:
        case LIR_OPERAND_VARS:
        case LIR_OPERAND_PARAMS: {
            slice_t *vars = o->value;
            for (int i = 0; i < vars->count; ++i) {
                scalar_temp_t *t = table_get(temps, ((lir_var_t *) vars->take[i])->ident);
                if (t) {
                    t->bad = true;
                }
            }
            return;
        }
        default:
            return;
    }
}

static int64_t scalar_offset(scalar_access_t *a) {
    return ((lir_indirect_addr_t *) a->operand->value)->offset;
}

static type_kind scalar_kind(scalar_access_t *a) {
    return ((lir_indirect_addr_t *) a->operand->value)->type.map_imm_kind;
}

// the store of the field comes before the read on every path: before it in its block, or in a block above it
static bool scalar_dominates(scalar_access_t *store, scalar_access_t *read) {
    if (store->block == read->block) {
        return store->at < read->at;
    }
    return lir_block_dominates(store->block, read->block);
}

static bool scalar_temp_ok(scalar_temp_t *t) {
    if (t->bad) {
        return false;
    }
    slice_t *as = t->accesses;
    for (int i = 0; i < as->count; ++i) {
        scalar_access_t *a = as->take[i];
        int64_t off = scalar_offset(a);
        int64_t size = type_kind_sizeof(scalar_kind(a));
        if (off < 0) {
            return false;
        }
        // a float imm has no register yet after lower
        if (a->store && a->op->first && a->op->first->assert_type == LIR_OPERAND_IMM &&
            is_float(((lir_imm_t *) a->op->first->value)->kind)) {
            return false;
        }
        int stores = 0;
        scalar_access_t *store = NULL;
        for (int j = 0; j < as->count; ++j) {
            scalar_access_t *b = as->take[j];
            int64_t boff = scalar_offset(b);
            if (boff == off) {
                if (scalar_kind(b) != scalar_kind(a)) {
                    return false;
                }
                if (b->store) {
                    stores++;
                    store = b;
                }
            } else if (boff < off + size && off < boff + type_kind_sizeof(scalar_kind(b))) {
                return false; // fields that overlap
            }
        }
        // one store makes the field, each read of it comes after
        if (stores != 1 || (!a->store && !scalar_dominates(store, a))) {
            return false;
        }
    }
    return as->count > 0;
}

/**
 * A struct in a stack slot that is only written and read field by field, each field written once before its reads,
 * keeps its fields in vars instead of the slot: the struct a fn builds to return in the float registers, the one a
 * call returns in them, a small rect or color made and read in place. The slot holds no pointer, nothing else takes
 * its address, and no asm line reads or writes it, those stay loads and stores
 */
static void arm64_scalar_temps(closure_t *c) {
    table_t *temps = table_new();
    slice_t *list = slice_new();
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op->code != LIR_OPCODE_LEA || !op->output || op->output->assert_type != LIR_OPERAND_VAR ||
                !op->first || op->first->assert_type != LIR_OPERAND_STACK) {
                continue;
            }
            lir_stack_t *stack = op->first->value;
            lir_var_t *var = op->output->value;
            scalar_temp_t *t = table_get(temps, var->ident);
            if (t) {
                t->bad = true; // made twice
                continue;
            }
            t = NEW(scalar_temp_t);
            t->lea = op;
            t->block = block;
            t->node = node;
            t->bad = !stack->agg || stack->agg->has_ptr || block->is_asm;
            t->accesses = slice_new();
            table_set(temps, var->ident, t);
            slice_push(list, t);
        }
    }
    if (list->count == 0) {
        table_free(temps);
        return;
    }
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        int at = 0;
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            scalar_visit(temps, &op->output, LIR_FLAG_OUTPUT, op, block, at);
            scalar_visit(temps, &op->first, LIR_FLAG_FIRST, op, block, at);
            scalar_visit(temps, &op->second, LIR_FLAG_SECOND, op, block, at);
            scalar_visit(temps, &op->addend, LIR_FLAG_ADDEND, op, block, at);
            at++;
        }
    }
    for (int i = 0; i < list->count; ++i) {
        scalar_temp_t *t = list->take[i];
        if (!scalar_temp_ok(t)) {
            continue;
        }
        table_t *lanes = table_new(); // offset -> the var of the field
        for (int j = 0; j < t->accesses->count; ++j) {
            scalar_access_t *a = t->accesses->take[j];
            char key[32];
            snprintf(key, sizeof(key), "%ld", (long) scalar_offset(a));
            lir_operand_t *lane = table_get(lanes, key);
            if (!lane) {
                lane = temp_var_operand(c->module, type_kind_new(scalar_kind(a)));
                table_set(lanes, strdup(key), lane);
            }
            // a new operand: another op may share the old one
            *a->slot = lir_reset_operand(lane, a->pos);
        }
        table_free(lanes);
        linked_remove(t->block->operations, t->node);
    }
    table_free(temps);
}

void arm64_lower(closure_t *c) {
    // 按基本块遍历所有指令
    SLICE_FOR(c->blocks) {
        basic_block_t *block = SLICE_VALUE(c->blocks);
        arm64_lower_block(c, block);

        // 设置 block 的首尾 op
        lir_set_quick_op(block);
    }
    arm64_scalar_temps(c);
    SLICE_FOR(c->blocks) {
        lir_set_quick_op(SLICE_VALUE(c->blocks));
    }
}
