#ifndef NAX_SRC_LOWER_LOWER_H_
#define NAX_SRC_LOWER_LOWER_H_

static inline void lower_imm_symbol(closure_t *c, lir_operand_t *imm_operand, linked_t *list, linked_t *symbol_operations) {
    lir_imm_t *imm = imm_operand->value;
    assert(imm);

    // check value exists, if exists assign unique var ident, and add lea global to var ident
    // and change op use imm to var ident
    char *key;
    if (imm->kind == TYPE_RAW_STRING) {
        key = str_connect("s:", imm->string_value);
    } else {
        // f32 and f64 constants with the same bits, such as 0.0, are not the same constant
        key = dsprintf("f%d:%ld", imm->kind, imm->int_value);
    }

    asm_global_symbol_t *global_symbol = table_get(c->module->global_symbol_table, key);
    if (!global_symbol) {
        char *unique_name = label_ident_with_prefix(c->module, "g");
        global_symbol = NEW(asm_global_symbol_t);
        assert(global_symbol);
        global_symbol->name = unique_name;

        if (imm->kind == TYPE_RAW_STRING) {
            assert(imm->string_value);
            global_symbol->size = imm->strlen + 1;
            global_symbol->alignment = 1;
            global_symbol->value = (uint8_t *) imm->string_value;
        } else if (imm->kind == TYPE_FLOAT64) {
            global_symbol->size = type_kind_sizeof(imm->kind);
            global_symbol->alignment = type_kind_sizeof(imm->kind);
            global_symbol->value = (uint8_t *) &imm->f64_value;
        } else if (imm->kind == TYPE_FLOAT32) {
            global_symbol->size = type_kind_sizeof(imm->kind);
            global_symbol->alignment = type_kind_sizeof(imm->kind);
            global_symbol->value = (uint8_t *) &imm->f32_value;
        } else {
            assertf(false, "not support type %s", type_kind_str[imm->kind]);
        }

        symbol_table_set_raw_string(c->module, global_symbol->name, type_kind_new(TYPE_RAW_STRING), imm->strlen);
        slice_push(c->asm_symbols, global_symbol);
        table_set(c->module->global_symbol_table, key, global_symbol);
    }

    lir_symbol_var_t *symbol_var = NEW(lir_symbol_var_t);
    symbol_var->t = type_kind_new(imm->kind);
    symbol_var->ident = global_symbol->name;

    lir_operand_t *local_var_operand = NULL;
    // float 采用共享插入方案，然后尝试通过 interval split 进行优化
    if (imm->kind == TYPE_RAW_STRING) {
        symbol_var->t = type_kind_new(TYPE_ANYPTR);

        local_var_operand = temp_var_operand(c->module, type_kind_new(imm->kind));
        linked_push(list, lir_op_lea(local_var_operand, operand_new(LIR_OPERAND_SYMBOL_VAR, symbol_var)));
    } else {
        // 插入到函数开头，后续在尝试优化
        local_var_operand = table_get(c->local_imm_table, key);
        if (local_var_operand == NULL) {
            local_var_operand = temp_var_operand(c->module, type_kind_new(imm->kind));
            // add const flag
            lir_var_t *var = local_var_operand->value; // def
            var->flag |= FLAG(LIR_FLAG_CONST);
            var->imm_value.f64_value = imm->f64_value;
            var->remat_ops = linked_new();

            linked_push(symbol_operations, lir_op_nop_def(local_var_operand));

            if (BUILD_ARCH == ARCH_AMD64) {
                linked_push(var->remat_ops, lir_op_move(local_var_operand, operand_new(LIR_OPERAND_SYMBOL_VAR, symbol_var)));
            } else {
                // remat 模板使用固定寄存器
                reg_t *fixed_reg = (BUILD_ARCH == ARCH_ARM64) ? x16 : T6;
                lir_operand_t *reg_operand = lir_reg_operand(fixed_reg->index, type_kind_new(TYPE_ANYPTR));
                linked_push(var->remat_ops, lir_op_lea(reg_operand, operand_new(LIR_OPERAND_SYMBOL_VAR, symbol_var)));
                lir_operand_t *indirect_src = indirect_addr_operand(c->module, type_kind_new(imm->kind), lir_reg_operand(fixed_reg->index, type_kind_new(TYPE_ANYPTR)), 0);
                linked_push(var->remat_ops, lir_op_move(local_var_operand, indirect_src)); // copy 到 var 里面看起来不是这么多合理。
            }
            table_set(c->local_imm_table, key, local_var_operand);
        }
    }

    // imm replace to local var
    lir_operand_t *temp_operand = lir_reset_operand(local_var_operand, imm_operand->pos);

    // use
    if (is_float(imm->kind)) {
        lir_var_t *var = temp_operand->value;
        var->flag |= FLAG(LIR_FLAG_CONST);
        var->imm_value.f64_value = imm->f64_value;
    }

    imm_operand->assert_type = temp_operand->assert_type;
    imm_operand->value = temp_operand->value;
}

/**
 * An inout variable of an encoding macro is read and written in one register: ssa gave the input and
 * the output two versions, both become one temp that holds the value before the op and the result after
 */
static inline void lower_raw_asm(closure_t *c, linked_t *list, lir_op_t *op) {
    lir_raw_asm_t *raw = op->raw;
    slice_t *inputs = op->first->value;
    slice_t *outputs = op->second->value;
    int first_inout = outputs->count - raw->inouts->count;

    linked_t *after = linked_new();
    for (int i = 0; i < raw->inouts->count; ++i) {
        int input_index = (int) (int64_t) raw->inouts->take[i];
        lir_operand_t *input = inputs->take[input_index];
        lir_operand_t *output = outputs->take[first_inout + i];
        if (input->assert_type != LIR_OPERAND_VAR) {
            continue;
        }

        lir_operand_t *temp = temp_var_operand(c->module, lir_operand_type(input));
        linked_push(list, lir_op_move(temp, input));
        inputs->take[input_index] = lir_reset_operand(temp, LIR_FLAG_FIRST);
        outputs->take[first_inout + i] = lir_reset_operand(temp, LIR_FLAG_OUTPUT);
        linked_push(after, lir_op_move(output, temp));
    }

    linked_push(list, op);
    linked_concat(list, after);
}

#endif //NAX_SRC_LOWER_LOWER_H_
