#include "arm64.h"
#include "peephole.h"
#include "src/lir.h"
#include "src/types.h"
#include "utils/linked.h"
#include "utils/slice.h"


/**
 * mov x0 -> temp_var
 * XXX use_reg, temp_var -> x0
 * ---
 * XXX use_reg, x0 -> x0
 *
 * or
 *
 * mov x0 -> temp_var
 * XXX temp_var, use_reg -> x0
 * ---
 * XXX x0, use_reg -> x0
 */
static bool peephole_move_elimination_match2(closure_t *c, basic_block_t *block, lir_op_t *op1, lir_op_t *op2) {
    // 第一个指令必须是MOVE指令
    if (op1->code != LIR_OPCODE_MOVE) {
        return false;
    }

    if (!lir_can_mov_eliminable(op2->code)) {
        return false;
    }

    // MOVE指令必须有输入和输出操作数
    if (op1->first == NULL || op1->output == NULL) {
        return false;
    }

    // MOVE指令的输出必须是变量类型
    if (op1->output->assert_type != LIR_OPERAND_VAR) {
        return false;
    }

    // a load and the store of its value to the same address stay: they are accesses of the memory
    if (op1->first->assert_type != LIR_OPERAND_VAR && op1->first->assert_type != LIR_OPERAND_REG) {
        return false;
    }

    // 检查临时变量是否只在 op2 中使用一次，且不在 live_out 中
    lir_var_t *temp_var = op1->output->value;
    if (!peephole_can_remove_var(block, temp_var)) {
        return false;
    }

    // 情况1: XXX use_reg, temp_var -> x0
    // 优化为: XXX use_reg, x0 -> x0  (其中x0是MOVE的输入)
    if (op2->second != NULL && lir_operand_equal(op2->second, op1->output)) {
        // 第二个指令的输出必须等于MOVE指令的输入
        if (!lir_operand_equal(op2->output, op1->first)) {
            return false;
        }

        // 执行优化：将第二个指令的second操作数替换为MOVE的输入
        op2->second = lir_reset_operand(op1->first, LIR_FLAG_SECOND);
        return true;
    } else if (op2->first != NULL && lir_operand_equal(op2->first, op1->output)) {
        // 第二个指令的输出必须等于MOVE指令的输入
        if (!lir_operand_equal(op2->output, op1->first)) {
            return false;
        }

        // 执行优化：将第二个指令的first操作数替换为MOVE的输入
        op2->first = lir_reset_operand(op1->first, LIR_FLAG_FIRST);
        return true;
    }

    return false;
}


/**
 * XXX use_reg, use_var -> def_temp_var
 * MOV def_temp_var -> x0
 * ---
 * XXX use_reg, use_var -> x0 (use mov id and resolve  char)
 *
 */
static bool peephole_move_elimination_match1(closure_t *c, basic_block_t *block, lir_op_t *op1, lir_op_t *op2) {
    if (!lir_can_mov_eliminable(op1->code)) {
        return false;
    }

    if (op2->code != LIR_OPCODE_MOVE) {
        return false;
    }

    if (op1->output == NULL) {
        return false;
    }

    if (op2->first == NULL) {
        return false;
    }

    if (op2->output->assert_type != LIR_OPERAND_VAR && op2->output->assert_type != LIR_OPERAND_REG) {
        return false;
    }

    if (op2->first->assert_type != LIR_OPERAND_VAR || op1->output->assert_type != LIR_OPERAND_VAR) {
        return false;
    }

    lir_var_t *output_var = op1->output->value;
    if (output_var->flag & FLAG(LIR_FLAG_CONST)) {
        return false;
    }

    if (!lir_operand_equal(op1->output, op2->first)) {
        return false;
    }

    // 检查变量是否只在 op2 中使用一次，且不在 live_out 中
    lir_var_t *temp_var = op1->output->value;
    if (!peephole_can_remove_var(block, temp_var)) {
        return false;
    }


    op1->output = lir_reset_operand(op2->output, LIR_FLAG_OUTPUT);
    op1->resolve_char = op2->resolve_char;
    return true;
}

/**
 * 窥孔优化：识别 XXX VAR -> MOVE VAR, REG|VAR 模式并优化为 XXX -> REG|VAR
 * 
 * 优化模式：
 * 指令1: XXX first, second -> var_temp|reg_temp|indirect_addr_temp
 * 指令2: MOVE var_temp|reg_temp|indirect_addr_temp -> reg|var
 * 
 * 优化为：
 * 指令1: XXX first, second -> reg|var
 */
static bool
peephole_move_elimination(closure_t *c, basic_block_t *block, slice_t *ops, int *cursor, slice_t *new_ops) {
    // 如果没有下一条指令，直接保留当前指令
    if (*cursor + 1 >= ops->count) {
        return false;
    }

    lir_op_t *op1 = ops->take[*cursor];
    lir_op_t *op2 = ops->take[*cursor + 1];

    // match1: op1 被修改，op2 被移除
    if (peephole_move_elimination_match1(c, block, op1, op2)) {
        slice_push(new_ops, op1);
        *cursor += 2; // 跳过 op1 和 op2
        return true;
    }

    // match2: op1 被移除，op2 被修改
    if (peephole_move_elimination_match2(c, block, op1, op2)) {
        slice_push(new_ops, op2);
        *cursor += 2; // 跳过 op1 和 op2
        return true;
    }

    return false;
}

/**
 * 判断操作数类型是否为浮点数
 */
static bool is_float_operand(lir_operand_t *operand) {
    if (!operand) return false;
    type_t t = lir_operand_type(operand);
    return is_float(t.map_imm_kind);
}

/**
 * 检查变量是否是浮点常量 2.0 的定义（通过 LIR_FLAG_CONST 标志）
 * 浮点数 lower 阶段会设置 var->flag 为 LIR_FLAG_CONST
 */
static bool is_float_var_const_two(lir_operand_t *operand) {
    if (!operand || operand->assert_type != LIR_OPERAND_VAR) {
        return false;
    }

    lir_var_t *var = operand->value;
    if (!(var->flag & FLAG(LIR_FLAG_CONST))) {
        return false;
    }

    // 检查浮点数 imm_value 是否为 2.0
    type_t t = lir_operand_type(operand);
    if (t.map_imm_kind == TYPE_FLOAT64) {
        return var->imm_value.f64_value == 2.0;
    }
    if (t.map_imm_kind == TYPE_FLOAT32) {
        return var->imm_value.f32_value == 2.0f;
    }

    return false;
}

/**
 * 检查 MOV 指令是否是 MOV IMM[2] -> VAR
 */
static bool is_mov_imm_two(lir_op_t *op, lir_operand_t **out_var) {
    if (op->code != LIR_OPCODE_MOVE) {
        return false;
    }
    if (!op->first || op->first->assert_type != LIR_OPERAND_IMM) {
        return false;
    }
    if (!op->output || op->output->assert_type != LIR_OPERAND_VAR) {
        return false;
    }

    lir_imm_t *imm = op->first->value;
    if (!is_integer(imm->kind)) {
        return false;
    }

    if (imm->int_value == 2) {
        *out_var = op->output;
        return true;
    }

    return false;
}

/**
 * ARM64 强度削减优化：将 x * 2 转换为 x + x
 * 
 * 浮点模式：
 *   MUL VAR[const_2.0], VAR[x] -> result  (VAR 带有 LIR_FLAG_CONST)
 *   -> ADD VAR[x], VAR[x] -> result
 * 
 * 整数模式：
 *   MOV IMM[2] -> VAR[t2]
 *   MUL VAR[t], VAR[t2] -> result
 *   -> ADD VAR[t], VAR[t] -> result  (如果 t2 只在 MUL 使用，则删除 MOV)
 */
static bool peephole_strength_reduction_mul2(closure_t *c, basic_block_t *block, slice_t *ops, int *cursor, slice_t *new_ops) {
    lir_op_t *op = ops->take[*cursor];

    // 检查是否是 MOV IMM[2] -> VAR 模式（整数）
    lir_operand_t *imm_two_var = NULL;
    if (is_mov_imm_two(op, &imm_two_var)) {
        if (*cursor + 1 >= ops->count) {
            return false;
        }

        lir_op_t *mul_op = ops->take[*cursor + 1];
        if (mul_op->code != LIR_OPCODE_MUL) {
            return false;
        }

        lir_operand_t *other_operand = NULL;
        if (lir_operand_equal(mul_op->first, imm_two_var)) {
            other_operand = mul_op->second;
        } else if (lir_operand_equal(mul_op->second, imm_two_var)) {
            other_operand = mul_op->first;
        }

        if (other_operand != NULL) {
            mul_op->code = LIR_OPCODE_ADD;
            mul_op->first = lir_reset_operand(other_operand, LIR_FLAG_FIRST);
            mul_op->second = lir_reset_operand(other_operand, LIR_FLAG_SECOND);

            lir_var_t *var = imm_two_var->value;
            if (!peephole_can_remove_var(block, var)) {
                slice_push(new_ops, op);
            }

            slice_push(new_ops, mul_op);
            *cursor += 2;
            return true;
        }
    }

    // 处理 MUL 指令（浮点模式）
    if (op->code != LIR_OPCODE_MUL) {
        return false;
    }

    if (is_float_var_const_two(op->first)) {
        // MUL const_2.0, x -> ADD x, x
        op->code = LIR_OPCODE_ADD;
        op->first = lir_reset_operand(op->second, LIR_FLAG_FIRST);
        slice_push(new_ops, op);
        (*cursor)++;
        return true;
    } else if (is_float_var_const_two(op->second)) {
        // MUL x, const_2.0 -> ADD x, x
        op->code = LIR_OPCODE_ADD;
        op->second = lir_reset_operand(op->first, LIR_FLAG_SECOND);
        slice_push(new_ops, op);
        (*cursor)++;
        return true;
    }

    return false;
}

/**
 * Integer multiply-add: MUL + ADD/SUB -> MADD/MSUB. The integer result is the same as the two instructions.
 *
 * A float mul and add or sub stays two instructions, in fn and asm bodies alike: FMADD/FMSUB/FNMSUB round once
 * where FMUL + FADD round twice, so the last bit would differ from Rust (which never contracts) and from nax's
 * own amd64 and riscv64 builds. A fused float op is written explicitly with an inst in an asm body.
 *
 * Pattern 1: MUL + ADD -> MADD
 *   MUL first, second -> mul_result
 *   ADD mul_result, addend -> result  或  ADD addend, mul_result -> result
 *   => MADD first, [second, addend] -> result
 *      result = addend + first * second
 *
 * Pattern 2: MUL + SUB -> MSUB
 *   MUL first, second -> mul_result
 *   SUB minuend, mul_result -> result  (mul_result 是减数)
 *   => MSUB first, [second, minuend] -> result
 *      result = minuend - first * second
 *   SUB mul_result, x has no integer instruction and stays two.
 */
static bool peephole_fma_recognition(closure_t *c, basic_block_t *block, slice_t *ops, int *cursor, slice_t *new_ops) {
    // 检查是否有足够的指令
    if (*cursor + 1 >= ops->count) {
        return false;
    }

    lir_op_t *mul_op = ops->take[*cursor];
    lir_op_t *next_op = ops->take[*cursor + 1];

    // 只处理 MUL 指令
    if (mul_op->code != LIR_OPCODE_MUL) {
        return false;
    }

    // MUL 必须有输出且是变量类型
    if (!mul_op->output || mul_op->output->assert_type != LIR_OPERAND_VAR) {
        return false;
    }

    // a register an asm body names keeps its own instruction
    if (mul_op->first->assert_type != LIR_OPERAND_VAR || mul_op->second->assert_type != LIR_OPERAND_VAR) {
        return false;
    }

    // a float mul and add never fuse, see above
    if (is_float_operand(mul_op->first)) {
        return false;
    }

    // 检查下一条是否是 ADD 或 SUB
    if (next_op->code != LIR_OPCODE_ADD && next_op->code != LIR_OPCODE_SUB) {
        return false;
    }

    // 检查 MUL 输出是否只在下一条指令中使用一次
    // 需要检查整个 block，确保变量在 block 中只有一次使用，且不在 live_out 中
    lir_var_t *mul_out_var = mul_op->output->value;
    if (!peephole_can_remove_var(block, mul_out_var)) {
        return false;
    }

    // 确定 MADD/MSUB 操作数
    lir_operand_t *mul_first = mul_op->first;
    lir_operand_t *mul_second = mul_op->second;
    lir_operand_t *mul_output = mul_op->output;
    lir_operand_t *other_operand = NULL; // addend 或 minuend
    lir_opcode_t fma_opcode;

    if (next_op->code == LIR_OPCODE_ADD && lir_operand_equal(next_op->first, mul_output)) {
        other_operand = next_op->second; // ADD(mul_result, addend)
        fma_opcode = ARM64_OPCODE_MADD;
    } else if (next_op->code == LIR_OPCODE_ADD && lir_operand_equal(next_op->second, mul_output)) {
        other_operand = next_op->first; // ADD(addend, mul_result)
        fma_opcode = ARM64_OPCODE_MADD;
    } else if (next_op->code == LIR_OPCODE_SUB && lir_operand_equal(next_op->second, mul_output)) {
        other_operand = next_op->first; // SUB(minuend, mul_result)
        fma_opcode = ARM64_OPCODE_MSUB;
    } else {
        return false;
    }

    // 经过 lower 后，mul 的 first 和 second 必须是 VAR 类型
    assert(mul_first->assert_type == LIR_OPERAND_VAR);
    assert(mul_second->assert_type == LIR_OPERAND_VAR);

    // 经过 lower 后，只有 ADD 的 second 可能是 IMM，额外的 MOV 会抵消 MADD 收益，跳过
    if (!other_operand || other_operand->assert_type != LIR_OPERAND_VAR) {
        return false;
    }

    // 修改 next_op 为 MADD/MSUB 指令
    // first: mul_first (Rn), second: mul_second (Rm), addend: other_operand (Ra)
    next_op->code = fma_opcode;
    next_op->first = lir_reset_operand(mul_first, LIR_FLAG_FIRST);
    next_op->second = lir_reset_operand(mul_second, LIR_FLAG_SECOND);
    next_op->addend = lir_reset_operand(other_operand, LIR_FLAG_ADDEND);
    set_operand_flag(next_op->addend);
    // output 保持不变

    // 不保留 MUL 指令，只保留转换后的 MADD/MSUB 指令
    slice_push(new_ops, next_op);
    *cursor += 2; // 跳过 MUL 和 ADD/SUB 指令

    return true;
}

static int peephole_find(slice_t *ops, lir_op_t *op) {
    for (int i = ops->count - 1; i >= 0; --i) {
        if (ops->take[i] == op) {
            return i;
        }
    }
    return -1;
}

/**
 * OR (x << k), (x >> (bits - k)) -> ROR x, bits - k, one instruction where it was three, the rotl of a hash step:
 * the two shifts that only the OR reads go
 */
static bool peephole_rotate_recognition(closure_t *c, basic_block_t *block, slice_t *ops, int *cursor,
                                        slice_t *new_ops) {
    lir_op_t *op = ops->take[*cursor];
    if (op->code != LIR_OPCODE_OR || !op->first || !op->second || op->first->assert_type != LIR_OPERAND_VAR ||
        op->second->assert_type != LIR_OPERAND_VAR) {
        return false;
    }
    type_kind kind = lir_operand_type(op->first).map_imm_kind;
    int64_t bits = type_kind_sizeof(kind) * 8;
    if (!is_integer(kind) || (bits != 32 && bits != 64) || lir_operand_type(op->second).map_imm_kind != kind) {
        return false;
    }
    lir_var_t *a = op->first->value;
    lir_var_t *b = op->second->value;
    if (!peephole_reads_at_most(block, a, 1) || !peephole_reads_at_most(block, b, 1)) {
        return false;
    }
    int ia = peephole_def_before(ops, *cursor, a);
    int ib = peephole_def_before(ops, *cursor, b);
    if (ia < 0 || ib < 0) {
        return false;
    }
    lir_op_t *shl = ops->take[ia];
    lir_op_t *shr = ops->take[ib];
    if (shl->code == LIR_OPCODE_USHR && shr->code == LIR_OPCODE_USHL) {
        lir_op_t *t = shl;
        shl = shr;
        shr = t;
    }
    if (shl->code != LIR_OPCODE_USHL || shr->code != LIR_OPCODE_USHR) {
        return false;
    }
    lir_operand_t *x = shl->first;
    if (x->assert_type != LIR_OPERAND_VAR || shr->first->assert_type != LIR_OPERAND_VAR ||
        !str_equal(((lir_var_t *) x->value)->ident, ((lir_var_t *) shr->first->value)->ident) ||
        lir_operand_type(x).map_imm_kind != kind) {
        return false;
    }
    if (shl->second->assert_type != LIR_OPERAND_IMM || shr->second->assert_type != LIR_OPERAND_IMM) {
        return false;
    }
    lir_imm_t *kl = shl->second->value;
    lir_imm_t *kr = shr->second->value;
    if (!is_integer(kl->kind) || !is_integer(kr->kind) || kl->int_value < 1 || kl->int_value >= bits ||
        kl->int_value + kr->int_value != bits) {
        return false;
    }
    // x is still the value the shifts read where the ROR reads it
    int from = ia < ib ? ia : ib;
    if (!peephole_unwritten_between(ops, from, *cursor, x)) {
        return false;
    }
    int na = peephole_find(new_ops, ops->take[ia]);
    int nb = peephole_find(new_ops, ops->take[ib]);
    if (na < 0 || nb < 0) {
        return false;
    }
    slice_remove(new_ops, na > nb ? na : nb);
    slice_remove(new_ops, na > nb ? nb : na);

    op->code = ARM64_OPCODE_ROR;
    op->first = lir_reset_operand(x, LIR_FLAG_FIRST);
    op->second = lir_reset_operand(shr->second, LIR_FLAG_SECOND);
    slice_push(new_ops, op);
    *cursor += 1;
    return true;
}

/**
 * t = x SHIFT k; d = y OP t -> d = y OP (x SHIFT k), the shift an operand of add, sub, and, orr or eor where t has no
 * other reader: `add w0, w1, w1, lsr #8` for a lsr and an add
 */
static bool peephole_shifted_operand(closure_t *c, basic_block_t *block, slice_t *ops, int *cursor, slice_t *new_ops) {
    lir_op_t *op = ops->take[*cursor];
    lir_opcode_t code;
    bool commutes = true;
    switch (op->code) {
        case LIR_OPCODE_ADD: code = ARM64_OPCODE_ADD_SH; break;
        case LIR_OPCODE_SUB: code = ARM64_OPCODE_SUB_SH; commutes = false; break;
        case LIR_OPCODE_AND: code = ARM64_OPCODE_AND_SH; break;
        case LIR_OPCODE_OR: code = ARM64_OPCODE_ORR_SH; break;
        case LIR_OPCODE_XOR: code = ARM64_OPCODE_EOR_SH; break;
        default: return false;
    }
    if (!op->first || !op->second || !op->output || op->first->assert_type != LIR_OPERAND_VAR ||
        op->second->assert_type != LIR_OPERAND_VAR || op->output->assert_type != LIR_OPERAND_VAR) {
        return false;
    }
    type_kind kind = lir_operand_type(op->output).map_imm_kind;
    int64_t bits = type_kind_sizeof(kind) * 8;
    if (!is_integer(kind) || (bits != 32 && bits != 64) || lir_operand_type(op->first).map_imm_kind != kind ||
        lir_operand_type(op->second).map_imm_kind != kind) {
        return false;
    }

    // the shifted operand: second, or first where the op commutes
    for (int side = 0; side < (commutes ? 2 : 1); ++side) {
        lir_operand_t *shifted = side == 0 ? op->second : op->first;
        lir_operand_t *other = side == 0 ? op->first : op->second;
        lir_var_t *t = shifted->value;
        if (str_equal(t->ident, ((lir_var_t *) other->value)->ident) || !peephole_reads_at_most(block, t, 1)) {
            continue;
        }
        int at = peephole_def_before(ops, *cursor, t);
        if (at < 0) {
            continue;
        }
        lir_op_t *shift = ops->take[at];
        uint8_t shift_kind;
        if (shift->code == LIR_OPCODE_USHL) {
            shift_kind = 0;
        } else if (shift->code == LIR_OPCODE_USHR) {
            shift_kind = 1;
        } else if (shift->code == LIR_OPCODE_SSHR) {
            shift_kind = 2;
        } else {
            continue;
        }
        lir_operand_t *x = shift->first;
        if (!x || x->assert_type != LIR_OPERAND_VAR || lir_operand_type(x).map_imm_kind != kind ||
            !shift->second || shift->second->assert_type != LIR_OPERAND_IMM) {
            continue;
        }
        lir_imm_t *amount = shift->second->value;
        if (!is_integer(amount->kind) || amount->int_value < 0 || amount->int_value >= bits) {
            continue;
        }
        // x is still the value the shift read where the op reads it
        if (!peephole_unwritten_between(ops, at, *cursor, x)) {
            continue;
        }
        int n = peephole_find(new_ops, shift);
        if (n < 0) {
            continue;
        }
        slice_remove(new_ops, n);

        op->code = code;
        op->shift_kind = shift_kind;
        op->shift_amount = (uint8_t) amount->int_value;
        op->first = lir_reset_operand(other, LIR_FLAG_FIRST);
        op->second = lir_reset_operand(x, LIR_FLAG_SECOND);
        slice_push(new_ops, op);
        *cursor += 1;
        return true;
    }
    return false;
}

/**
 * t = load u8|u16 [addr]; u = UEXT t -> u = MOVE t: ldrb and ldrh already clear the bits above what they load
 */
static bool peephole_loaded_uext(closure_t *c, basic_block_t *block, slice_t *ops, int *cursor, slice_t *new_ops) {
    lir_op_t *op = ops->take[*cursor];
    if (op->code != LIR_OPCODE_UEXT || !op->first || op->first->assert_type != LIR_OPERAND_VAR || !op->output ||
        op->output->assert_type != LIR_OPERAND_VAR) {
        return false;
    }
    type_kind from = lir_operand_type(op->first).map_imm_kind;
    type_kind to = lir_operand_type(op->output).map_imm_kind;
    if (!is_integer(from) || is_signed(from) || type_kind_sizeof(from) > 2 || !is_integer(to)) {
        return false;
    }
    int at = peephole_def_before(ops, *cursor, op->first->value);
    if (at < 0) {
        return false;
    }
    lir_op_t *load = ops->take[at];
    if (load->code != LIR_OPCODE_MOVE || !load->first ||
        (load->first->assert_type != LIR_OPERAND_INDIRECT_ADDR && load->first->assert_type != LIR_OPERAND_STACK &&
         load->first->assert_type != LIR_OPERAND_SYMBOL_VAR)) {
        return false;
    }
    // the load is a zero extending one of the same width
    type_kind loaded = lir_operand_type(load->first).map_imm_kind;
    if (!is_integer(loaded) || is_signed(loaded) || type_kind_sizeof(loaded) != type_kind_sizeof(from)) {
        return false;
    }
    op->code = LIR_OPCODE_MOVE;
    slice_push(new_ops, op);
    *cursor += 1;
    return true;
}

// ldr/str take [base, #offset] in -256..255 or up to 4095 units of the size, and [base, index, lsl #k] without an
// offset, the index scaled by 1 or the size
static bool arm64_address_fits(int64_t offset, int64_t size, int64_t scale) {
    if (scale) {
        return offset == 0 && (scale == 1 || scale == size);
    }
    return (offset >= -256 && offset <= 255) || (offset >= 0 && offset % size == 0 && offset / size <= 4095);
}

static inline void arm64_peephole_handle_block(closure_t *c, basic_block_t *block, var_counts_t *reads,
                                               var_counts_t *use_count) {
    slice_t *ops = slice_new();

    LINKED_FOR(block->operations) {
        lir_op_t *op = LINKED_VALUE();
        slice_push(ops, op);
        peephole_count_reads(reads, op, -1);
    }
    block->reads_outside = reads; // the reads of the other blocks, which the rewrites of this one leave as they are
    block->use_count = use_count;

    peephole_build_use_count(block, ops);
    peephole_fold_address(block, ops, arm64_address_fits);

    int iterations = 0;
    int max_iterations = 5; // 防止无限循环

    bool changed = true;
    while (changed && iterations < max_iterations) {
        changed = false;
        iterations++;

        // the previous round's rewrites changed the operand uses, so the counts have
        // to be rebuilt or move elimination drops a def that is still referenced
        peephole_build_use_count(block, ops);

        slice_t *new_ops = slice_new();
        int cursor = 0;
        while (cursor < ops->count) {
            if (peephole_fma_recognition(c, block, ops, &cursor, new_ops)) {
                changed = true;
                continue;
            }

            // asm writes the instructions it wants, these only rewrite the code the compiler made
            if (!c->fndef->is_asm && (peephole_rotate_recognition(c, block, ops, &cursor, new_ops) ||
                                      peephole_loaded_uext(c, block, ops, &cursor, new_ops) ||
                                      peephole_shifted_operand(c, block, ops, &cursor, new_ops))) {
                changed = true;
                continue;
            }

            if (peephole_strength_reduction_mul2(c, block, ops, &cursor, new_ops)) {
                changed = true;
                continue;
            }

            if (peephole_move_elimination(c, block, ops, &cursor, new_ops)) {
                changed = true;
                continue;
            }

            assert(ops->take[cursor]);
            slice_push(new_ops, ops->take[cursor]);
            cursor++;
        }

        slice_free(ops);
        ops = new_ops;
    }

    linked_t *new_operations = linked_new();
    for (int i = 0; i < ops->count; i++) {
        lir_op_t *op = ops->take[i];
        assert(op);
        linked_push(new_operations, op);
        peephole_count_reads(reads, op, 1);
    }
    block->reads_outside = NULL;
    block->use_count = NULL;

    slice_free(ops);
    linked_free(block->operations);
    block->operations = new_operations;
    lir_set_quick_op(block);
}


void arm64_peephole_pre(closure_t *c) {
    var_counts_t *reads = peephole_fn_reads(c);
    var_counts_t *use_count = var_counts_new(c);
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        arm64_peephole_handle_block(c, block, reads, use_count);
    }
}
