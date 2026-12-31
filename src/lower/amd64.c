#include "amd64.h"
#include "amd64_abi.h"
#include "lower.h"
#include "src/lir.h"
#include "src/types.h"

static lir_operand_t *amd64_convert_first_to_temp(closure_t *c, linked_t *list, lir_operand_t *first) {
    lir_operand_t *temp = temp_var_operand_with_alloc(c->module, lir_operand_type(first));

    linked_push(list, lir_op_move(temp, first));
    return lir_reset_operand(temp, first->pos);
}


static linked_t *amd64_lower_neg(closure_t *c, lir_op_t *op) {
    linked_t *list = linked_new();
    //    assert(op->output->assert_type == LIR_OPERAND_VAR);

    lir_operand_t *old_output = NULL;
    if (op->output->assert_type != LIR_OPERAND_VAR) {
        // output 替换
        lir_operand_t *new_output = temp_var_operand_with_alloc(c->module, lir_operand_type(op->output));
        old_output = op->output;
        op->output = lir_reset_operand(new_output, op->output->pos);
    }

    type_t t = lir_operand_type(op->output);
    if (is_integer_or_anyptr(t.map_imm_kind)) {
        linked_push(list, op);

        if (old_output) {
            linked_push(list, lir_op_move(old_output, op->output));
        }

        return list;
    }

    linked_push(list, lir_op_move(op->output, op->first));

    // op->second 是 -0.0 立即数，已在 amd64_lower_block 中被 lower_imm 转换为 var
    // -0.0 的位表示就是符号位掩码 (0x80000000 for f32, 0x8000000000000000 for f64)
    assert(op->second && op->second->assert_type == LIR_OPERAND_VAR);
    linked_push(list, lir_op_new(LIR_OPCODE_XOR, op->output, op->second, op->output));

    if (old_output) {
        linked_push(list, lir_op_move(old_output, op->output));
    }


    return list;
}

/**
 * amd64 由于不支持直接操作浮点型和字符串, 所以将其作为全局变量直接注册到 closure asm_symbols 中
 * 并添加 lea 指令对值进行加载
 * 所以在 string 和 float 类型进行特殊处理，可以更容易在 native trans 时进行操作
 * @param c
 * @param block
 * @param node
 */
static linked_t *amd64_lower_imm(closure_t *c, lir_op_t *op, linked_t *symbol_operations) {
    linked_t *list = linked_new();

    // imm 提取
    slice_t *imm_operands = extract_op_operands(op, FLAG(LIR_OPERAND_IMM), 0, false);
    for (int i = 0; i < imm_operands->count; ++i) {
        lir_operand_t *imm_operand = imm_operands->take[i];
        lir_imm_t *imm = imm_operand->value;

        if (imm->kind == TYPE_RAW_STRING || is_float(imm->kind)) {

            lower_imm_symbol(c, imm_operand, list, symbol_operations);

        } else if (is_qword_int(imm->kind)) {
            // mov r64,imm64 转换成 mov rm64,imm32
            if (imm->int_value > INT32_MAX || imm->int_value < INT32_MIN) {
                if (op->code != LIR_OPCODE_MOVE || op->output->assert_type != LIR_OPERAND_VAR) {
                    // 大数值必须通过 reg 转化,
                    type_t t = lir_operand_type(imm_operand);
                    lir_operand_t *temp = temp_var_operand(c->module, type_kind_new(t.map_imm_kind));

                    linked_push(list, lir_op_move(temp, imm_operand));
                    temp = lir_reset_operand(temp, imm_operand->pos);
                    imm_operand->assert_type = temp->assert_type;
                    imm_operand->value = temp->value;
                }
            }
        }
    }

    return list;
}

// an address takes a 32 bit displacement, the asm mode writes larger ones: a register takes it
static void amd64_lower_displacement(closure_t *c, lir_op_t *op, linked_t *list) {
    lir_operand_t *operands[] = {op->first, op->second, op->output};
    for (int i = 0; i < 3; ++i) {
        lir_operand_t *operand = operands[i];
        if (!operand || operand->assert_type != LIR_OPERAND_INDIRECT_ADDR) {
            continue;
        }
        lir_indirect_addr_t *addr = operand->value;
        if (addr->offset >= INT32_MIN && addr->offset <= INT32_MAX) {
            continue;
        }

        lir_operand_t *temp = temp_var_operand(c->module, type_kind_new(TYPE_INT64));
        linked_push(list, lir_op_move(temp, int_operand(addr->offset)));
        if (addr->index) {
            linked_push(list, lir_op_new(LIR_OPCODE_ADD, temp, addr->base, temp));
            addr->base = lir_operand_copy(temp);
        } else {
            addr->index = lir_operand_copy(temp);
            addr->scale = 1;
        }
        addr->offset = 0;
        set_operand_flag(operand);
    }
}

/**
 * AMD64 对于整数类型的 ADD/SUB/AND/OR/XOR 支持 imm 作为第二操作数
 * 所以对于这些操作，不需要将 imm 转换为临时变量
 */
static bool amd64_ternary_support_imm(lir_op_t *op) {
    if (op->second->assert_type != LIR_OPERAND_IMM) {
        return false;
    }
    if (!is_integer_or_anyptr(lir_operand_type(op->output).map_imm_kind)) {
        return false;
    }
    // ADD, SUB, AND, OR, XOR 支持 imm 作为第二操作数
    return op->code == LIR_OPCODE_ADD ||
           op->code == LIR_OPCODE_SUB ||
           op->code == LIR_OPCODE_AND ||
           op->code == LIR_OPCODE_OR ||
           op->code == LIR_OPCODE_XOR;
}

/**
 * 三元组中  add imm, rax -> rax 是完全合法都指令，但是需要转换成二元组时
 * 却无法简单都通过 mov first -> result 来操作，因为此时 result = second, 所以 first 会覆盖掉 second 都值
 * @param c
 * @param op
 * @return
 */
// an asm line such as a = ADD a, b names one register as output and first, it is two address already
static bool amd64_asm_in_place(closure_t *c, lir_op_t *op) {
    return c->fndef->is_asm && op->output->assert_type == LIR_OPERAND_REG &&
           op->first->assert_type == LIR_OPERAND_REG && reg_equals(op->output->value, op->first->value);
}

static linked_t *amd64_lower_ternary(closure_t *c, lir_op_t *op) {
    assert(op->first && op->second && op->output);

    linked_t *list = linked_new();
    if (amd64_asm_in_place(c, op)) {
        linked_push(list, op);
        return list;
    }

    // an asm line names its output register and nothing else lives in it, so out = first, out = out op second needs
    // no temp, unless second is that register
    if (c->fndef->is_asm && op->output->assert_type == LIR_OPERAND_REG &&
        !(op->second->assert_type == LIR_OPERAND_REG && reg_equals(op->second->value, op->output->value))) {
        linked_push(list, lir_op_move(op->output, op->first));
        linked_push(list, lir_op_new(op->code, op->output, op->second, op->output));
        return list;
    }

    // 通过一个临时 var, 让 first = output = reg, 从而将三元转换成二元表达式
    type_t t = lir_operand_type(op->output);
    lir_operand_t *temp = temp_var_operand(c->module, t);

    linked_push(list, lir_op_move(temp, op->first));
    linked_push(list, lir_op_new(op->code, temp, op->second, temp));
    linked_push(list, lir_op_move(op->output, temp));

    return list;
}

static linked_t *amd64_lower_shift(closure_t *c, lir_op_t *op) {
    linked_t *list = linked_new();

    // an immediate count is encoded in the instruction, rcx stays untouched
    if (op->second->assert_type == LIR_OPERAND_IMM && amd64_asm_in_place(c, op)) {
        linked_push(list, op);
        return list;
    }
    if (op->second->assert_type == LIR_OPERAND_IMM) {
        type_t t = lir_operand_type(op->output);
        lir_operand_t *temp = temp_var_operand(c->module, type_kind_new(t.map_imm_kind));
        linked_push(list, lir_op_move(temp, op->first));
        linked_push(list, lir_op_new(op->code, temp, op->second, temp));
        linked_push(list, lir_op_move(op->output, temp));
        return list;
    }

    // second to cl/rcx
    lir_operand_t *fit_cx_operand = lir_reg_operand(cl->index, lir_operand_type(op->second));
    linked_push(list, lir_op_move(fit_cx_operand, op->second));

    type_t t = lir_operand_type(op->output);
    lir_operand_t *temp = temp_var_operand(c->module, type_kind_new(t.map_imm_kind));
    linked_push(list, lir_op_move(temp, op->first));

    // 这里相当于做了一次基于寄存器的类型转换了
    lir_operand_t *cl_operand = lir_reg_operand(cl->index, type_kind_new(TYPE_UINT8));
    // sar/sal
    linked_push(list, lir_op_new(op->code, temp, cl_operand, temp));
    linked_push(list, lir_op_move(op->output, temp));

    return list;
}

static linked_t *amd64_lower_mul(closure_t *c, lir_op_t *op) {
    linked_t *list = linked_new();
    type_t output_type = lir_operand_type(op->output);

    // byte 类型使用单操作数 mul (需要 rax)
    if (output_type.map_imm_kind == TYPE_UINT8 || output_type.map_imm_kind == TYPE_INT8) {
        lir_operand_t *ax_operand = lir_reg_operand(rax->index, output_type);

        // second cannot be imm for single-operand mul
        if (op->second->assert_type != LIR_OPERAND_VAR) {
            op->second = amd64_convert_first_to_temp(c, list, op->second);
        }

        // mov first -> al
        linked_push(list, lir_op_move(ax_operand, op->first));

        // mul al, second -> al (only care about low bits)
        linked_push(list, lir_op_new(op->code, ax_operand, op->second, ax_operand));
        linked_push(list, lir_op_move(op->output, ax_operand));

        return list;
    }

    // byte 以上类型使用 imul 策略
    // imul 支持两种形式:
    // 1. imul r, r/m (two-operand): r = r * r/m
    // 2. imul r, r/m, imm (three-operand): r = r/m * imm

    // 三操作数形式: first 或 second 有一个是 imm
    // imul 三操作数支持 first != output，无需额外 mov
    if (op->first->assert_type == LIR_OPERAND_IMM || op->second->assert_type == LIR_OPERAND_IMM) {
        // 确保 imm 在 second 位置
        if (op->first->assert_type == LIR_OPERAND_IMM) {
            lir_operand_t *temp = op->first;
            op->first = lir_reset_operand(op->second, LIR_FLAG_FIRST);
            op->second = lir_reset_operand(temp, LIR_FLAG_SECOND);
        }
        // 如果 first 仍然是 imm (两个都是 imm 的情况)，需要转换为 temp
        if (op->first->assert_type == LIR_OPERAND_IMM) {
            op->first = amd64_convert_first_to_temp(c, list, op->first);
        }

        // 三操作数形式 imul r, r/m, imm 要求 output 必须是寄存器
        lir_operand_t *old_output = NULL;
        if (op->output->assert_type != LIR_OPERAND_VAR) {
            lir_operand_t *new_output = temp_var_operand(c->module, lir_operand_type(op->output));
            old_output = op->output;
            op->output = lir_reset_operand(new_output, op->output->pos);
        }

        // 直接使用三操作数形式 imul output, first, second(imm)
        linked_push(list, op);

        if (old_output) {
            linked_push(list, lir_op_move(old_output, op->output));
        }

        return list;
    }

    // 两个操作数都是 var: 使用二操作数形式 imul r, r/m
    // 通过 amd64_lower_ternary 实现: mov first -> temp; imul temp, second -> temp; mov temp -> output
    return amd64_lower_ternary(c, op);
}

static linked_t *amd64_lower_factor(closure_t *c, lir_op_t *op) {
    if (op->code == LIR_OPCODE_MUL) {
        return amd64_lower_mul(c, op);
    }

    linked_t *list = linked_new();

    type_t output_type = lir_operand_type(op->output);

    // second cannot imm?
    if (op->second->assert_type != LIR_OPERAND_VAR) {
        op->second = amd64_convert_first_to_temp(c, list, op->second);
    }

    // the 8 bit divide leaves its remainder in ah, which the allocator does not know as a register: it may give rax away
    // before ah is read. Bytes are divided as 32 bits
    if (output_type.map_imm_kind == TYPE_UINT8 || output_type.map_imm_kind == TYPE_INT8) {
        if (op->first->assert_type != LIR_OPERAND_VAR) {
            op->first = amd64_convert_first_to_temp(c, list, op->first);
        }
        bool sign = op->code == LIR_OPCODE_SDIV || op->code == LIR_OPCODE_SREM;
        type_t wide = type_kind_new(sign ? TYPE_INT32 : TYPE_UINT32);
        lir_operand_t *first = temp_var_operand_with_alloc(c->module, wide);
        lir_operand_t *second = temp_var_operand_with_alloc(c->module, wide);
        lir_operand_t *result = temp_var_operand_with_alloc(c->module, wide);
        linked_push(list, sign ? lir_op_sext(first, op->first) : lir_op_uext(first, op->first));
        linked_push(list, sign ? lir_op_sext(second, op->second) : lir_op_uext(second, op->second));
        linked_concat(list, amd64_lower_factor(c, lir_op_new(op->code, first, second, result)));
        linked_push(list, lir_op_trunc(op->output, result));
        return list;
    }

    // rax * second -> rdx:rax
    if (op->code == LIR_OPCODE_UMULH || op->code == LIR_OPCODE_SMULH) {
        lir_operand_t *low = lir_reg_operand(rax->index, output_type);
        lir_operand_t *high = lir_reg_operand(rdx->index, output_type);
        linked_push(list, lir_op_move(low, op->first));
        linked_push(list, lir_op_new(op->code, low, op->second, high));
        linked_push(list, lir_op_move(op->output, high));
        return list;
    }

    lir_opcode_t op_code = op->code;
    if (op->code == LIR_OPCODE_UREM) {
        op_code = LIR_OPCODE_UDIV; // rem 也是基于 div 计算得到的
    }
    if (op->code == LIR_OPCODE_SREM) {
        op_code = LIR_OPCODE_SDIV;
    }

    assert(op_code == LIR_OPCODE_UDIV || op_code == LIR_OPCODE_SDIV);

    lir_operand_t *ax_operand = lir_reg_operand(rax->index, output_type);
    lir_operand_t *dx_operand = lir_reg_operand(rdx->index, output_type);

    // 将被除数加载到AX/EAX/RAX
    linked_push(list, lir_op_move(ax_operand, op->first));

    // the high half of the dividend: its sign, or zero
    if (op_code == LIR_OPCODE_SDIV) {
        linked_push(list, lir_op_new(AMD64_OPCODE_CQO, ax_operand, NULL, dx_operand));
    } else {
        linked_push(list, lir_op_new(LIR_OPCODE_CLR, NULL, NULL, dx_operand));
    }

    // 选择结果寄存器
    lir_operand_t *result_operand = ax_operand; // 商
    if (op->code == LIR_OPCODE_UREM || op->code == LIR_OPCODE_SREM) {
        result_operand = dx_operand; // 余数
    }


    lir_operand_t *dividend_operand = lir_regs_operand(2, ax_operand->value, dx_operand->value);

    // 执行除法
    linked_push(list, lir_op_new(op_code, dividend_operand, op->second, result_operand));
    linked_push(list, lir_op_move(op->output, result_operand));

    return list;
}

static linked_t *amd64_lower_safepoint(closure_t *c, lir_op_t *op) {
    linked_t *list = linked_new();

    lir_operand_t *result_operand = operand_new(LIR_OPERAND_REG, r11);

    // 增加 label continue
    linked_push(list, lir_op_new(op->code, NULL, NULL, result_operand));

    return list;
}

/**
 * 对于 NEG float，添加 -0.0 作为 second 操作数
 * -0.0 的位表示就是符号位掩码 (0x80000000 for f32, 0x8000000000000000 for f64)
 * 后续由 lower_imm 转换为 var，用于 XOR 实现取反
 */
static void amd64_prepare_neg_float(lir_op_t *op) {
    if (op->code != LIR_OPCODE_NEG || !is_float(lir_operand_type(op->output).map_imm_kind)) {
        return;
    }

    type_t t = lir_operand_type(op->output);
    lir_imm_t *neg_zero_imm = NEW(lir_imm_t);
    neg_zero_imm->kind = t.map_imm_kind;
    if (t.map_imm_kind == TYPE_FLOAT64) {
        neg_zero_imm->f64_value = -0.0;
    } else {
        neg_zero_imm->f32_value = -0.0f;
    }
    op->second = operand_new(LIR_OPERAND_IMM, neg_zero_imm);
}

// A float == or != and its branches. ucomiss reports unordered (a NaN) as equal, ZF = 1, so sete and je would find a
// NaN equal to everything. `a == b` is `a >= b && b >= a` instead: setae is 0 on unordered. An asm line stays one
// compare, native tests PF after it
static bool amd64_float_eq(closure_t *c, lir_op_t *op) {
    return !c->fndef->is_asm &&
           (op->code == LIR_OPCODE_SEE || op->code == LIR_OPCODE_SNE || op->code == LIR_OPCODE_BEE ||
            op->code == LIR_OPCODE_BNE) &&
           is_float(lir_operand_type(op->first).map_imm_kind);
}

static linked_t *amd64_lower_float_eq(closure_t *c, lir_op_t *op) {
    linked_t *list = linked_new();
    lir_operand_t *a = op->first;
    lir_operand_t *b = op->second;
    if (a->assert_type != LIR_OPERAND_VAR) {
        a = amd64_convert_first_to_temp(c, list, a);
    }
    if (b->assert_type != LIR_OPERAND_VAR) {
        b = amd64_convert_first_to_temp(c, list, b);
    }

    type_t bool_type = type_kind_new(TYPE_BOOL);
    lir_operand_t *ge = temp_var_operand_with_alloc(c->module, bool_type);
    lir_operand_t *le = temp_var_operand_with_alloc(c->module, bool_type);
    linked_push(list, lir_op_new(LIR_OPCODE_SGE, lir_reset_operand(a, LIR_FLAG_FIRST),
                                 lir_reset_operand(b, LIR_FLAG_SECOND), ge));
    linked_push(list, lir_op_new(LIR_OPCODE_SGE, lir_reset_operand(b, LIR_FLAG_FIRST),
                                 lir_reset_operand(a, LIR_FLAG_SECOND), le));

    bool branch = op->code == LIR_OPCODE_BEE || op->code == LIR_OPCODE_BNE;
    bool equal = op->code == LIR_OPCODE_SEE || op->code == LIR_OPCODE_BEE;
    lir_operand_t *eq = branch || !equal ? temp_var_operand_with_alloc(c->module, bool_type) : op->output;
    linked_concat(list, amd64_lower_ternary(c, lir_op_new(LIR_OPCODE_AND, lir_reset_operand(ge, LIR_FLAG_FIRST),
                                                          lir_reset_operand(le, LIR_FLAG_SECOND), eq)));
    if (branch) {
        // jump when the equality is what the branch asks for
        lir_opcode_t code = equal ? LIR_OPCODE_BNE : LIR_OPCODE_BEE;
        linked_push(list, lir_op_new(code, lir_reset_operand(eq, LIR_FLAG_FIRST), bool_operand(false), op->output));
    } else if (!equal) {
        // a != b is (a == b) == false
        linked_push(list, lir_op_new(LIR_OPCODE_SEE, lir_reset_operand(eq, LIR_FLAG_FIRST), bool_operand(false),
                                     op->output));
    }
    return list;
}

/**
 * SELECT a, b, t, f compares a register a with b, as a compare does (an integer immediate a is swapped to b), and
 * moves t or f, which cmov takes from registers only
 */
static linked_t *amd64_lower_select(closure_t *c, lir_op_t *op) {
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
        if (o->assert_type != LIR_OPERAND_VAR && !(i == 1 && int_cmp)) {
            args->take[i] = amd64_convert_first_to_temp(c, list, o);
        }
    }
    linked_push(list, op);
    return list;
}

/**
 * A call of libm sqrt or sqrtf becomes sqrtsd or sqrtss: no call, so no spill of the live float registers around it.
 * floor, ceil and trunc take roundss, which x86-64 has from v2 on only. asm keeps its calls
 */
static void amd64_lower_fmath(closure_t *c, lir_op_t *op) {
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
    if (str_equal(ident, kind == TYPE_FLOAT32 ? "sqrtf" : "sqrt")) {
        op->code = LIR_OPCODE_FSQRT;
        op->first = lir_reset_operand(args->take[0], LIR_FLAG_FIRST);
        op->second = NULL;
    }
}

/**
 * A float to an u64. cvttsd2si gives a signed number, and the least one for all that do not fit it, those from 2^63 on.
 * They are converted less 2^63, and the top bit is put back:
 *
 * low = x as i64;  high = (x - 2^63) as i64;  output = low | (high & (low >> 63))
 *
 * The ops go behind node, each is lowered in its turn.
 */
static void amd64_lower_ftou64(closure_t *c, linked_t *operations, linked_node *node, lir_op_t *op) {
    type_t float_type = lir_operand_type(op->first);
    type_t int_type = type_kind_new(TYPE_INT64);
    bool is_f32 = float_type.map_imm_kind == TYPE_FLOAT32;
    double top = 9223372036854775808.0; // 2^63
    lir_operand_t *x = temp_var_operand_with_alloc(c->module, float_type);
    lir_operand_t *rest = temp_var_operand_with_alloc(c->module, float_type);
    lir_operand_t *low = temp_var_operand_with_alloc(c->module, int_type);
    lir_operand_t *high = temp_var_operand_with_alloc(c->module, int_type);
    lir_operand_t *mask = temp_var_operand_with_alloc(c->module, int_type);
    lir_operand_t *part = temp_var_operand_with_alloc(c->module, int_type);

    lir_op_t *ops[] = {
            lir_op_move(x, op->first),
            lir_op_new(LIR_OPCODE_FTOSI, x, NULL, low),
            lir_op_new(LIR_OPCODE_SUB, x, is_f32 ? float32_operand((float) top) : float_operand(top), rest),
            lir_op_new(LIR_OPCODE_FTOSI, rest, NULL, high),
            lir_op_new(LIR_OPCODE_SSHR, low, integer_operand(63, TYPE_INT64), mask),
            lir_op_new(LIR_OPCODE_AND, high, mask, part),
            lir_op_new(LIR_OPCODE_OR, low, part, op->output),
    };
    for (int i = 0; i < sizeof(ops) / sizeof(ops[0]); ++i) {
        node = linked_insert_after(operations, node, ops[i]);
    }
}

/**
 * The operand of a conversion as it is, without a copy. An asm line converts in the registers it names, and a load that
 * extends takes its memory. Not a narrow integer converted from or to a float: the native widens that in place, and the
 * bits above it are not of the line
 */
static bool amd64_convert_takes(closure_t *c, lir_op_t *op, lir_operand_t *operand) {
    if (operand->assert_type == LIR_OPERAND_VAR || !c->fndef->is_asm) {
        return operand->assert_type == LIR_OPERAND_VAR;
    }
    if (operand->assert_type != LIR_OPERAND_REG) {
        return operand == op->first && lir_op_extend_load(op);
    }
    type_kind kind = lir_operand_type(operand).map_imm_kind;
    return op->code == LIR_OPCODE_UEXT || op->code == LIR_OPCODE_SEXT || op->code == LIR_OPCODE_TRUNC ||
           is_float(kind) || type_kind_sizeof(kind) >= DWORD;
}

static void amd64_lower_block(closure_t *c, basic_block_t *block) {
    if (!c->fndef->is_asm) {
        lir_merge_zero_stores(c, block);
    }
    linked_t *operations = linked_new();
    LINKED_FOR(block->operations) {
        lir_op_t *op = LINKED_VALUE();

        // an inst call takes its operands as they are
        if (op->code == LIR_OPCODE_RAW_ASM) {
            linked_push(operations, op);
            continue;
        }

        if (op->code == LIR_OPCODE_FTOUI && type_kind_sizeof(lir_operand_type(op->output).map_imm_kind) == QWORD) {
            amd64_lower_ftou64(c, block->operations, LINKED_NODE(), op);
            continue;
        }

        amd64_lower_fmath(c, op);
        amd64_prepare_neg_float(op);
        amd64_lower_displacement(c, op, operations);

        linked_t *symbol_operations = linked_new();
        linked_concat(operations, amd64_lower_imm(c, op, symbol_operations));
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

            for (linked_node *sym_node = symbol_operations->front;
                 sym_node != symbol_operations->rear; sym_node = sym_node->succ) {
                lir_op_t *sym_op = sym_node->value;
                insert_head = linked_insert_after(insert_operations, insert_head, sym_op);
            }
        }

        // after amd64_lower_imm: a float immediate is read from its symbol
        if (amd64_float_eq(c, op)) {
            linked_concat(operations, amd64_lower_float_eq(c, op));
            continue;
        }

        if (op->code == LIR_OPCODE_SELECT) {
            linked_concat(operations, amd64_lower_select(c, op));
            continue;
        }

        if (lir_op_call(op) && op->second->value != NULL) {
            linked_t *call_operations = amd64_lower_call(c, op);
            for (linked_node *call_node = call_operations->front; call_node != call_operations->rear;
                 call_node = call_node->succ) {
                lir_op_t *temp_op = call_node->value;

                if (temp_op->code == LIR_OPCODE_MOVE && !lir_can_mov(temp_op)) {
                    temp_op->first = amd64_convert_first_to_temp(c, operations, temp_op->first);
                    linked_push(operations, temp_op);
                    continue;
                }

                linked_push(operations, temp_op);
            }

            continue;
        }

        if (op->code == LIR_OPCODE_NEG) {
            linked_concat(operations, amd64_lower_neg(c, op));
            continue;
        }

        if (op->code == LIR_OPCODE_FN_BEGIN) {
            linked_t *fn_begin_operations = amd64_lower_fn_begin(c, op);
            for (linked_node *fn_begin_node = fn_begin_operations->front; fn_begin_node != fn_begin_operations->rear;
                 fn_begin_node = fn_begin_node->succ) {
                lir_op_t *temp_op = fn_begin_node->value;

                if (temp_op->code == LIR_OPCODE_MOVE && !lir_can_mov(temp_op)) {
                    temp_op->first = amd64_convert_first_to_temp(c, operations, temp_op->first);
                    linked_push(operations, temp_op);
                    continue;
                }

                linked_push(operations, temp_op);
            }

            continue;
        }

        if (op->code == LIR_OPCODE_RETURN) {
            linked_concat(operations, amd64_lower_return(c, op));
            continue;
        }

        // float 不需要特别处理, 其不会特殊占用寄存器
        if (lir_op_factor(op) && is_integer_or_anyptr(lir_operand_type(op->output).map_imm_kind)) {
            // inter 类型的 mul 和 div 需要转换成 amd64 单操作数兼容操作
            linked_concat(operations, amd64_lower_factor(c, op));
            continue;
        }

        if (op->code == LIR_OPCODE_USHL || op->code == LIR_OPCODE_USHR || op->code == LIR_OPCODE_SSHR) {
            linked_concat(operations, amd64_lower_shift(c, op));
            continue;
        }

        // `cmp reg, imm` and `cmp [mem], imm` take the immediate second: an integer immediate on the left is swapped to
        // the right, instead of being loaded into a register first
        bool int_cmp = lir_op_contain_cmp(op) && !is_float(lir_operand_type(op->first).map_imm_kind);
        if (!c->fndef->is_asm && int_cmp && op->first->assert_type == LIR_OPERAND_IMM &&
            (op->second->assert_type == LIR_OPERAND_VAR || op->second->assert_type == LIR_OPERAND_INDIRECT_ADDR)) {
            lir_operand_t *imm = op->first;
            op->first = lir_reset_operand(op->second, LIR_FLAG_FIRST);
            op->second = lir_reset_operand(imm, LIR_FLAG_SECOND);
            op->code = lir_cmp_mirror(op->code);
        }

        // an asm line compares a register it names as it is, and memory is compared with an integer immediate in place
        if (lir_op_contain_cmp(op) && op->first->assert_type != LIR_OPERAND_VAR &&
            !(c->fndef->is_asm && op->first->assert_type == LIR_OPERAND_REG) &&
            !(int_cmp && op->first->assert_type == LIR_OPERAND_INDIRECT_ADDR &&
              op->second->assert_type == LIR_OPERAND_IMM)) {
            op->first = amd64_convert_first_to_temp(c, operations, op->first);
            linked_push(operations, op);
            continue;
        }

        if (op->code == LIR_OPCODE_SAFEPOINT) {
            linked_concat(operations, amd64_lower_safepoint(c, op));
            continue;
        }

        // a var a RETURN returns lives in the caller's return buffer, so its value needs no copy there
        if (op->code == LIR_OPCODE_LEA && c->return_big_operand && op->first->assert_type == LIR_OPERAND_STACK &&
            op->output->assert_type == LIR_OPERAND_VAR && closure_nrvo(c, ((lir_var_t *) op->output->value)->ident)) {
            linked_push(operations, lir_op_move(op->output, c->return_big_operand));
            continue;
        }

        // lea symbol_label -> var 等都是允许的，主要是应对 imm int
        if (op->code == LIR_OPCODE_LEA && op->first->assert_type == LIR_OPERAND_IMM) {
            op->first = amd64_convert_first_to_temp(c, operations, op->first);
            linked_push(operations, op);
            continue;
        }

        if (op->code == LIR_OPCODE_LEA && !lir_can_lea(op)) {
            // lea first output
            // ---- change to
            // lea first -> temp_var
            // mov temp_var -> output
            lir_operand_t *temp = temp_var_operand_with_alloc(c->module, lir_operand_type(op->output));
            linked_push(operations, lir_op_lea(temp, op->first));
            linked_push(operations, lir_op_move(op->output, temp));

            continue;
        }

        if (lir_op_convert(op) || lir_op_fmath(op)) {
            // the native of UITOF writes its source, so that is a copy
            if (op->code == LIR_OPCODE_UITOF || !amd64_convert_takes(c, op, op->first)) {
                op->first = amd64_convert_first_to_temp(c, operations, op->first);
            }
            linked_push(operations, op);

            if (!amd64_convert_takes(c, op, op->output)) {
                lir_operand_t *temp = temp_var_operand_with_alloc(c->module, lir_operand_type(op->output));
                lir_operand_t *output = op->output;
                op->output = lir_reset_operand(temp, op->output->pos); // replace output
                linked_push(operations, lir_op_move(output, temp));
            }

            continue;
        }

        if (lir_op_like_move(op) && !lir_can_mov(op)) {
            op->first = amd64_convert_first_to_temp(c, operations, op->first);
            linked_push(operations, op);
            continue;
        }

        // VEX takes three operands, a vector op keeps them from x86-64-v3 on
        if (lir_op_vector(op) && reg_vector_bytes(c->fndef) > OWORD) {
            linked_push(operations, op);
            continue;
        }

        // 所有都三元运算都是不兼容 amd64 的，所以这里尽可能的进行三元转换为二元的处理
        if (lir_op_ternary(op) || lir_op_vector(op) || op->code == LIR_OPCODE_FMIN || op->code == LIR_OPCODE_FMAX) {
            linked_concat(operations, amd64_lower_ternary(c, op));
            continue;
        }

        linked_push(operations, op);
    }

    block->operations = operations;
}

void amd64_lower(closure_t *c) {
    // 按基本块遍历所有指令
    SLICE_FOR(c->blocks) {
        basic_block_t *block = SLICE_VALUE(c->blocks);
        amd64_lower_block(c, block);

        // 设置 block 的首尾 op
        lir_set_quick_op(block);
    }
}
