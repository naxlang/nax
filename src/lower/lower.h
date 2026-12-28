#ifndef NAX_SRC_LOWER_LOWER_H_
#define NAX_SRC_LOWER_LOWER_H_

// The key of a string constant is its whole text: a zero byte, where a key would end, is written \0, and a backslash \\.
// Go names the symbols of its strings by the quoted text in the same way.
static inline char *lower_string_key(const lir_imm_t *imm) {
    int64_t escaped = 0;
    for (int64_t i = 0; i < imm->strlen; ++i) {
        escaped += imm->string_value[i] == '\0' || imm->string_value[i] == '\\';
    }
    char *key = mallocz(2 + imm->strlen + escaped + 1);
    char *to = key;
    *to++ = 's';
    *to++ = ':';
    for (int64_t i = 0; i < imm->strlen; ++i) {
        char byte = imm->string_value[i];
        if (byte == '\0' || byte == '\\') {
            *to++ = '\\';
        }
        *to++ = byte == '\0' ? '0' : byte;
    }
    return key;
}

static inline void lower_imm_symbol(closure_t *c, lir_operand_t *imm_operand, linked_t *list, linked_t *symbol_operations) {
    lir_imm_t *imm = imm_operand->value;
    assert(imm);

    // check value exists, if exists assign unique var ident, and add lea global to var ident
    // and change op use imm to var ident
    char *key;
    if (imm->kind == TYPE_RAW_STRING) {
        key = lower_string_key(imm);
    } else {
        // f32 and f64 constants with the same bits, such as 0.0, are not the same constant
        key = dsprintf("f%d:%" PRIu64, imm->kind, imm->uint_value);
    }

    asm_global_symbol_t *global_symbol = table_get(c->const_table, key);
    if (!global_symbol) {
        arena_keep_begin(); // the assembler reads the symbol
        global_symbol = closure_symbol_new(c, strdup(key), false);
        global_symbol->const_strlen = imm->strlen;

        if (imm->kind == TYPE_RAW_STRING) {
            assert(imm->string_value);
            global_symbol->size = imm->strlen + 1;
            global_symbol->alignment = 1;
            global_symbol->value = (uint8_t *) imm->string_value;
        } else if (imm->kind == TYPE_FLOAT64) {
            global_symbol->size = type_kind_sizeof(imm->kind);
            global_symbol->alignment = type_kind_sizeof(imm->kind);
            global_symbol->value = memcpy(mallocz(sizeof(double)), &imm->f64_value, sizeof(double));
        } else if (imm->kind == TYPE_FLOAT32) {
            global_symbol->size = type_kind_sizeof(imm->kind);
            global_symbol->alignment = type_kind_sizeof(imm->kind);
            global_symbol->value = memcpy(mallocz(sizeof(float)), &imm->f32_value, sizeof(float));
        } else {
            assertf(false, "not support type %s", type_kind_str[imm->kind]);
        }

        arena_keep_end();
    }

    lir_symbol_var_t *symbol_var = NEW(lir_symbol_var_t);
    symbol_var->t = type_kind_new(imm->kind);
    symbol_var->ident = global_symbol->name;
    symbol_var->is_local = true;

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

            // the allocator reloads the constant from its symbol, native finds a register for the address where the
            // load needs one
            linked_push(var->remat_ops, lir_op_move(local_var_operand, operand_new(LIR_OPERAND_SYMBOL_VAR, symbol_var)));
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

#endif //NAX_SRC_LOWER_LOWER_H_
