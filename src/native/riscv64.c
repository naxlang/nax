#include "riscv64.h"
#include "src/binary/encoding/riscv64/asm.h"
#include "src/debug/debug.h"
#include "src/register/arch/riscv64.h"
#include "src/register/interval.h"
#include <assert.h>

static slice_t *riscv64_native_block(closure_t *c, basic_block_t *block);

typedef slice_t *(*riscv64_native_fn)(closure_t *c, lir_op_t *op);

static riscv64_asm_operand_t *riscv64_convert_operand_to_free_reg(closure_t *c, lir_op_t *op, slice_t *operations,
                                                                  riscv64_asm_operand_t *source,
                                                                  bool is_int, bool sign, uint8_t size);

/**
 * 分发入口, 基于 op->code 做选择(包含 label code)
 * @param c
 * @param op
 * @return
 */
static slice_t *riscv64_native_op(closure_t *c, lir_op_t *op);

/**
 * 处理大数值的移动操作
 * @param operations 操作序列
 * @param result 目标寄存器操作数
 * @param value 需要移动的值
 */
static void riscv64_mov_imm(lir_op_t *op, slice_t *operations, riscv64_asm_operand_t *result, int64_t value) {
    // li 伪指令可以处理超过 12 位(-2048 ~ 2047)的 imm 操作数到 reg 中
    assert(result->type == RISCV64_ASM_OPERAND_REG);
    slice_push(operations, RISCV64_INST(RV_LI, result, RO_IMM(value)));
}

/**
 * 判断操作数是否为整数类型
 */
static bool riscv64_is_integer_operand(lir_operand_t *operand) {
    if (operand->assert_type == LIR_OPERAND_REG) {
        reg_t *reg = operand->value;
        return reg->flag & FLAG(LIR_FLAG_ALLOC_INT);
    }

    // bool 也被当成 int 类型
    return !is_float(lir_operand_type(operand).map_imm_kind);
}

// riscv64 computes integers in 64 bits only. An add, a shift to the left or a negation leaves bits above the width of a
// narrow result, and a right shift, a division or a comparison reads them, so the result is extended from its own width
// in place. A narrow value in a register is always extended, signed ones with their sign and unsigned ones with zeros,
// as the loads (lw/lwu and the like) do.
static void riscv64_extend_into(lir_op_t *op, slice_t *operations, riscv64_asm_operand_t *result,
                                riscv64_asm_operand_t *source) {
    if (result->type != RISCV64_ASM_OPERAND_REG || !riscv64_is_integer_operand(op->output)) {
        return;
    }

    int64_t size = op->output->size;
    if (size != BYTE && size != WORD && size != DWORD) {
        return;
    }

    bool sign = is_signed(lir_operand_type(op->output).map_imm_kind);
    riscv64_asm_raw_opcode_t extend;
    if (size == BYTE) {
        extend = sign ? RV_SEXT_B : RV_ZEXT_B;
    } else if (size == WORD) {
        extend = sign ? RV_SEXT_H : RV_ZEXT_H;
    } else {
        extend = sign ? RV_SEXT_W : RV_ZEXT_W;
    }
    slice_push(operations, RISCV64_INST(extend, result, source));
}

static void riscv64_extend_narrow(lir_op_t *op, slice_t *operations, riscv64_asm_operand_t *result) {
    riscv64_extend_into(op, operations, result, result);
}

/**
 * lir_operand 转换为 RISCV64汇编操作数
 */
static riscv64_asm_operand_t *
lir_operand_trans_riscv64(closure_t *c, lir_op_t *op, lir_operand_t *operand, slice_t *operations) {
    riscv64_asm_operand_t *result = NULL;

    if (operand->assert_type == LIR_OPERAND_REG) {
        reg_t *reg = operand->value;
        result = RO_REG(reg);
        result->size = reg->size;
        return result;
    }

    uint32_t mem_size = 0;

    if (operand->assert_type == LIR_OPERAND_STACK) {
        lir_stack_t *stack = operand->value;
        mem_size = stack->size;
        // RISC-V 使用 [fp+offset] 形式访问栈
        result = RO_INDIRECT(R_FP, stack->slot, mem_size);
    } else if (operand->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
        lir_indirect_addr_t *indirect = operand->value;
        lir_operand_t *base = indirect->base;
        assert(base);
        mem_size = type_kind_sizeof(indirect->type.map_imm_kind);

        // 处理栈基址
        if (base->assert_type == LIR_OPERAND_STACK) {
            assert(op->code == LIR_OPCODE_LEA);
            lir_stack_t *stack = base->value;
            result = RO_INDIRECT(R_FP, stack->slot + indirect->offset, mem_size);
        } else {
            assert(base->assert_type == LIR_OPERAND_REG);
            reg_t *reg = base->value;
            result = RO_INDIRECT(reg, indirect->offset, mem_size);

            // [base + index * scale + disp]: the second scratch register takes base + index * scale, the first one
            // stays free for a large disp
            if (indirect->index) {
                assert(indirect->index->assert_type == LIR_OPERAND_REG);
                reg_t *tmp = scratch_reg(c, LIR_FLAG_ALLOC_INT, 1);
                reg_t *index_reg = reg_select(((reg_t *) indirect->index->value)->index, TYPE_UINT64);
                riscv64_asm_operand_t *index_operand = RO_REG(index_reg);
                if (indirect->scale > 1) {
                    int64_t shift = indirect->scale == 2 ? 1 : (indirect->scale == 4 ? 2 : 3);
                    slice_push(operations, RISCV64_INST(RV_SLLI, RO_REG(tmp), index_operand, RO_IMM(shift)));
                    index_operand = RO_REG(tmp);
                }
                slice_push(operations, RISCV64_INST(RV_ADD, RO_REG(tmp), RO_REG(reg), index_operand));
                result = RO_INDIRECT(tmp, indirect->offset, mem_size);
            }
        }
    }

    // RISC-V只支持12位有符号立即数作为偏移量
    // 如果偏移量超出范围，需要使用临时寄存器
    if (result && result->type == RISCV64_ASM_OPERAND_INDIRECT &&
        (result->indirect.offset < -2048 || result->indirect.offset > 2047)) {
        // the scratch register takes the address
        reg_t *tmp = scratch_reg(c, LIR_FLAG_ALLOC_INT, 0);
        riscv64_mov_imm(op, operations, RO_REG(tmp), result->indirect.offset);
        slice_push(operations, RISCV64_INST(RV_ADD, RO_REG(tmp), RO_REG(tmp), RO_REG(result->indirect.reg)));
        result = RO_INDIRECT(tmp, 0, mem_size);
    }

    // 如果是非 MOVE 指令的第二个操作数且是内存操作数，需要先加载到寄存器
    if (operand->pos == LIR_FLAG_SECOND && lir_is_mem(operand) && op->code != LIR_OPCODE_MOVE) {
        return riscv64_convert_operand_to_free_reg(c, op, operations, result, riscv64_is_integer_operand(operand),
                                                   is_signed(lir_operand_type(operand).map_imm_kind), mem_size);
    }

    if (result) {
        return result;
    }

    if (operand->assert_type == LIR_OPERAND_IMM) {
        lir_imm_t *v = operand->value;
        assert(v->kind != TYPE_RAW_STRING && v->kind != TYPE_FLOAT);

        // 根据不同类型返回立即数
        if (v->kind == TYPE_INT || v->kind == TYPE_UINT ||
            v->kind == TYPE_INT64 || v->kind == TYPE_UINT64 ||
            v->kind == TYPE_ANYPTR) {
            result = RO_IMM(v->uint_value);
        } else if (v->kind == TYPE_INT8 || v->kind == TYPE_UINT8 ||
                   v->kind == TYPE_INT16 || v->kind == TYPE_UINT16 ||
                   v->kind == TYPE_INT32 || v->kind == TYPE_UINT32) {
            result = RO_IMM(v->uint_value);
        } else if (v->kind == TYPE_FLOAT32 || v->kind == TYPE_FLOAT ||
                   v->kind == TYPE_FLOAT64) {
            // 对于浮点数，先加载到临时寄存器
            result = RO_IMM(*(uint64_t *) &v->f64_value);
        } else if (v->kind == TYPE_BOOL) {
            result = RO_IMM(v->bool_value);
        }

        assertf(result, "unsupported immediate type");

        // 如果是三元运算符的第二个操作数且是立即数 (addi t0, 3000, t1)，RISC-V 的立即数范围有限制
        // 如果超出范围，则需要先加载到临时寄存器
        if (operand->pos == LIR_FLAG_SECOND && lir_op_ternary(op) &&
            (result->immediate < -2048 || result->immediate > 2047)) {
            riscv64_asm_operand_t *temp_reg = RO_REG(scratch_reg(c, LIR_FLAG_ALLOC_INT, 0));
            riscv64_mov_imm(op, operations, temp_reg, result->immediate);
            result = temp_reg;
        }

        return result;
    }

    if (operand->assert_type == LIR_OPERAND_SYMBOL_VAR) {
        lir_symbol_var_t *v = operand->value;
        result = RO_SYM(v->ident, false, 0, 0);
        return result;
    }

    if (operand->assert_type == LIR_OPERAND_SYMBOL_LABEL) {
        lir_symbol_label_t *v = operand->value;
        return RO_SYM(v->ident, v->is_local, 0, 0);
    }

    assert(false && "unsupported operand type");
    return NULL;
}

/**
 * 将内存操作数转换为寄存器操作数
 */
static riscv64_asm_operand_t *riscv64_convert_operand_to_free_reg(closure_t *c, lir_op_t *op, slice_t *operations,
                                                                  riscv64_asm_operand_t *source,
                                                                  bool is_int, bool sign, uint8_t size) {
    riscv64_asm_operand_t *free_reg;

    if (is_int) {
        free_reg = RO_REG(scratch_reg(c, LIR_FLAG_ALLOC_INT, 0));

        // 按大小和符号选择加载指令，和 riscv64_native_mov 的加载一致
        if (size == BYTE) {
            slice_push(operations, RISCV64_INST(sign ? RV_LB : RV_LBU, free_reg, source));
        } else if (size == WORD) {
            slice_push(operations, RISCV64_INST(sign ? RV_LH : RV_LHU, free_reg, source));
        } else if (size == DWORD) {
            slice_push(operations, RISCV64_INST(sign ? RV_LW : RV_LWU, free_reg, source));
        } else {
            slice_push(operations, RISCV64_INST(RV_LD, free_reg, source));
        }
    } else {
        free_reg = RO_REG(scratch_reg(c, LIR_FLAG_ALLOC_FLOAT, 0));

        // 根据大小选择适当的浮点加载指令
        if (size == DWORD) {
            slice_push(operations, RISCV64_INST(RV_FLW, free_reg, source));
        } else {
            slice_push(operations, RISCV64_INST(RV_FLD, free_reg, source));
        }
    }

    return free_reg;
}

/**
 * 实现基本的MOVE指令
 */
static slice_t *riscv64_native_lea(closure_t *c, lir_op_t *op);

static slice_t *riscv64_native_mov(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    // a float constant reloads from its symbol: the scratch register takes the address
    if (op->first->assert_type == LIR_OPERAND_SYMBOL_VAR) {
        lir_operand_t *addr = lir_reg_operand(scratch_reg(c, LIR_FLAG_ALLOC_INT, 0)->index, type_kind_new(TYPE_ANYPTR));
        slice_concat(operations, riscv64_native_lea(c, lir_op_lea(addr, op->first)));
        lir_operand_t *src = indirect_addr_operand(c->module, lir_operand_type(op->first), addr, 0);
        slice_concat(operations, riscv64_native_mov(c, lir_op_move(op->output, src)));
        return operations;
    }

    assert(op->output->assert_type == LIR_OPERAND_REG || op->first->assert_type == LIR_OPERAND_REG);

    riscv64_asm_operand_t *source = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);

    // 检查源操作数类型
    if (op->first->assert_type == LIR_OPERAND_REG) {
        if (riscv64_is_integer_operand(op->first)) {
            if (op->output->assert_type == LIR_OPERAND_REG) {
                // REG -> REG
                slice_push(operations, RISCV64_INST(RV_MV, result, source));
            } else {
                assert(result->size > 0);
                // REG -> MEM
                if (result->size == BYTE) {
                    slice_push(operations, RISCV64_INST(RV_SB, source, result));
                } else if (result->size == WORD) {
                    slice_push(operations, RISCV64_INST(RV_SH, source, result));
                } else if (result->size == DWORD) {
                    slice_push(operations, RISCV64_INST(RV_SW, source, result));
                } else {
                    slice_push(operations, RISCV64_INST(RV_SD, source, result));
                }
            }
        } else {
            // 浮点寄存器操作
            if (op->output->assert_type == LIR_OPERAND_REG) {
                // FREG -> FREG
                if (source->size == DWORD) {
                    slice_push(operations, RISCV64_INST(RV_FMV_S, result, source));
                } else {
                    slice_push(operations, RISCV64_INST(RV_FMV_D, result, source));
                }
            } else {
                // FREG -> MEM
                if (source->size == DWORD) {
                    slice_push(operations, RISCV64_INST(RV_FSW, source, result));
                } else {
                    slice_push(operations, RISCV64_INST(RV_FSD, source, result));
                }
            }
        }
    } else if (op->first->assert_type == LIR_OPERAND_IMM) {
        // move imm -> reg
        lir_imm_t *imm = op->first->value;
        assert(is_number(imm->kind) || imm->kind == TYPE_BOOL);
        int64_t value = imm->int_value;

        // 使用RISC-V的LI指令加载立即数
        riscv64_mov_imm(op, operations, result, value);
    } else if (op->first->assert_type == LIR_OPERAND_STACK ||
               op->first->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
        // 内存到寄存器的移动
        // MEM -> REG
        if (riscv64_is_integer_operand(op->output)) {
            if (source->size == BYTE) {
                // 检查是否为有符号类型
                if (is_signed(lir_operand_type(op->first).map_imm_kind)) {
                    slice_push(operations, RISCV64_INST(RV_LB, result, source)); // RISC-V的 LB 已经是符号扩展
                } else {
                    slice_push(operations, RISCV64_INST(RV_LBU, result, source)); // 无符号加载
                }
            } else if (source->size == WORD) {
                if (is_signed(lir_operand_type(op->first).map_imm_kind)) {
                    slice_push(operations, RISCV64_INST(RV_LH, result, source)); // 有符号加载
                } else {
                    slice_push(operations, RISCV64_INST(RV_LHU, result, source)); // 无符号加载
                }
            } else if (source->size == DWORD) {
                if (is_signed(lir_operand_type(op->first).map_imm_kind)) {
                    slice_push(operations, RISCV64_INST(RV_LW, result, source)); // 有符号加载
                } else {
                    slice_push(operations, RISCV64_INST(RV_LWU, result, source)); // 无符号加载
                }
            } else {
                slice_push(operations, RISCV64_INST(RV_LD, result, source));
            }
        } else {
            // 浮点寄存器加载
            if (source->size == DWORD) {
                slice_push(operations, RISCV64_INST(RV_FLW, result, source));
            } else {
                slice_push(operations, RISCV64_INST(RV_FLD, result, source));
            }
        }
    } else {
        assert(false && "Unsupported operand type for MOV");
    }

    return operations;
}

/**
 * 实现ADD指令
 */
static slice_t *riscv64_native_add(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    riscv64_asm_operand_t *left = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *right = lir_operand_trans_riscv64(c, op, op->second, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);

    // 使用ADD指令进行加法
    if (riscv64_is_integer_operand(op->output)) {
        if (right->type == RISCV64_ASM_OPERAND_IMMEDIATE) {
            slice_push(operations, RISCV64_INST(RV_ADDI, result, left, right));
        } else {
            // 寄存器间加法
            slice_push(operations, RISCV64_INST(RV_ADD, result, left, right));
        }
        riscv64_extend_narrow(op, operations, result);
    } else {
        // 浮点加法
        if (result->size == DWORD) {
            slice_push(operations, RISCV64_INST(RV_FADD_S, result, left, right));
        } else {
            slice_push(operations, RISCV64_INST(RV_FADD_D, result, left, right));
        }
    }

    return operations;
}

/**
 * 实现SUB指令
 */
static slice_t *riscv64_native_sub(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    riscv64_asm_operand_t *left = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *right = lir_operand_trans_riscv64(c, op, op->second, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);

    // 使用SUB指令进行减法
    if (riscv64_is_integer_operand(op->output)) {
        if (right->type == RISCV64_ASM_OPERAND_IMMEDIATE &&
            right->immediate > -2048 && right->immediate <= 2047) {
            // 立即数在范围内，可以使用ADDI和负数, -2048 的相反数超出范围
            slice_push(operations, RISCV64_INST(RV_ADDI, result, left, RO_IMM(-right->immediate)));
        } else if (right->type == RISCV64_ASM_OPERAND_IMMEDIATE) {
            // 立即数超出范围，需要先加载到寄存器
            riscv64_asm_operand_t *temp_reg = RO_REG(scratch_reg(c, LIR_FLAG_ALLOC_INT, 0));
            riscv64_mov_imm(op, operations, temp_reg, right->immediate);
            slice_push(operations, RISCV64_INST(RV_SUB, result, left, temp_reg));
        } else {
            // 寄存器间减法
            slice_push(operations, RISCV64_INST(RV_SUB, result, left, right));
        }
        riscv64_extend_narrow(op, operations, result);
    } else {
        // 浮点减法
        if (result->size == DWORD) {
            slice_push(operations, RISCV64_INST(RV_FSUB_S, result, left, right));
        } else {
            slice_push(operations, RISCV64_INST(RV_FSUB_D, result, left, right));
        }
    }

    return operations;
}

/**
 * 实现乘法指令
 */
static slice_t *riscv64_native_mulh(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    riscv64_asm_operand_t *left = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *right = lir_operand_trans_riscv64(c, op, op->second, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);
    slice_push(operations, RISCV64_INST(op->code == LIR_OPCODE_UMULH ? RV_MULHU : RV_MULH, result, left, right));
    return operations;
}

static slice_t *riscv64_native_mul(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    riscv64_asm_operand_t *left = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *right = lir_operand_trans_riscv64(c, op, op->second, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);

    // 处理立即数乘法
    if (right->type == RISCV64_ASM_OPERAND_IMMEDIATE && riscv64_is_integer_operand(op->output)) {
        // RISC-V没有直接的立即数乘法指令，需要先加载到寄存器
        riscv64_asm_operand_t *temp_reg = RO_REG(scratch_reg(c, LIR_FLAG_ALLOC_INT, 0));
        riscv64_mov_imm(op, operations, temp_reg, right->immediate);
        right = temp_reg;
    }

    // 执行乘法操作
    if (riscv64_is_integer_operand(op->output)) {
        slice_push(operations, RISCV64_INST(RV_MUL, result, left, right));
        riscv64_extend_narrow(op, operations, result);
    } else {
        // 浮点乘法
        if (result->size == DWORD) {
            slice_push(operations, RISCV64_INST(RV_FMUL_S, result, left, right));
        } else {
            slice_push(operations, RISCV64_INST(RV_FMUL_D, result, left, right));
        }
    }

    return operations;
}

/**
 * 实现除法指令
 */
static slice_t *riscv64_native_div(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    riscv64_asm_operand_t *dividend = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *divisor = lir_operand_trans_riscv64(c, op, op->second, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);

    // 处理立即数除法
    if (divisor->type == RISCV64_ASM_OPERAND_IMMEDIATE && riscv64_is_integer_operand(op->output)) {
        // RISC-V没有直接的立即数除法指令，需要先加载到寄存器
        riscv64_asm_operand_t *temp_reg = RO_REG(scratch_reg(c, LIR_FLAG_ALLOC_INT, 0));
        riscv64_mov_imm(op, operations, temp_reg, divisor->immediate);
        divisor = temp_reg;
    }

    // 执行除法操作
    if (riscv64_is_integer_operand(op->output)) {
        if (op->code == LIR_OPCODE_SDIV) {
            // 有符号除法
            slice_push(operations, RISCV64_INST(RV_DIV, result, dividend, divisor));
        } else {
            // 无符号除法
            slice_push(operations, RISCV64_INST(RV_DIVU, result, dividend, divisor));
        }
        riscv64_extend_narrow(op, operations, result);
    } else {
        // 浮点除法
        if (result->size == DWORD) {
            slice_push(operations, RISCV64_INST(RV_FDIV_S, result, dividend, divisor));
        } else {
            slice_push(operations, RISCV64_INST(RV_FDIV_D, result, dividend, divisor));
        }
    }

    return operations;
}

/**
 * 实现余数指令
 */
static slice_t *riscv64_native_rem(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    riscv64_asm_operand_t *dividend = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *divisor = lir_operand_trans_riscv64(c, op, op->second, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);

    // 处理立即数
    if (divisor->type == RISCV64_ASM_OPERAND_IMMEDIATE) {
        riscv64_asm_operand_t *temp_reg = RO_REG(scratch_reg(c, LIR_FLAG_ALLOC_INT, 0));
        riscv64_mov_imm(op, operations, temp_reg, divisor->immediate);
        divisor = temp_reg;
    }

    // 执行余数操作
    if (op->code == LIR_OPCODE_SREM) {
        // 有符号余数
        slice_push(operations, RISCV64_INST(RV_REM, result, dividend, divisor));
    } else {
        // 无符号余数
        slice_push(operations, RISCV64_INST(RV_REMU, result, dividend, divisor));
    }

    return operations;
}

/**
 * 实现位运算指令：AND
 */
static slice_t *riscv64_native_and(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    riscv64_asm_operand_t *first = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *second = lir_operand_trans_riscv64(c, op, op->second, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);

    // 处理立即数
    if (second->type == RISCV64_ASM_OPERAND_IMMEDIATE) {
        if (second->immediate >= -2048 && second->immediate <= 2047) {
            // 使用ANDI指令
            slice_push(operations, RISCV64_INST(RV_ANDI, result, first, second));
        } else {
            // 立即数超出范围，需要先加载到寄存器
            riscv64_asm_operand_t *temp_reg = RO_REG(scratch_reg(c, LIR_FLAG_ALLOC_INT, 0));
            riscv64_mov_imm(op, operations, temp_reg, second->immediate);
            slice_push(operations, RISCV64_INST(RV_AND, result, first, temp_reg));
        }
    } else {
        // 寄存器间位与操作
        slice_push(operations, RISCV64_INST(RV_AND, result, first, second));
    }

    return operations;
}

/**
 * 实现位运算指令：OR
 */
static slice_t *riscv64_native_or(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    riscv64_asm_operand_t *first = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *second = lir_operand_trans_riscv64(c, op, op->second, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);

    // 处理立即数
    if (second->type == RISCV64_ASM_OPERAND_IMMEDIATE) {
        if (second->immediate >= -2048 && second->immediate <= 2047) {
            // 使用ORI指令
            slice_push(operations, RISCV64_INST(RV_ORI, result, first, second));
        } else {
            // 立即数超出范围，需要先加载到寄存器
            riscv64_asm_operand_t *temp_reg = RO_REG(scratch_reg(c, LIR_FLAG_ALLOC_INT, 0));
            riscv64_mov_imm(op, operations, temp_reg, second->immediate);
            slice_push(operations, RISCV64_INST(RV_OR, result, first, temp_reg));
        }
    } else {
        // 寄存器间位或操作
        slice_push(operations, RISCV64_INST(RV_OR, result, first, second));
    }

    return operations;
}

/**
 * 实现位运算指令：XOR
 */
static slice_t *riscv64_native_xor(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    riscv64_asm_operand_t *first = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *second = lir_operand_trans_riscv64(c, op, op->second, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);

    // 处理立即数
    if (second->type == RISCV64_ASM_OPERAND_IMMEDIATE) {
        if (second->immediate >= -2048 && second->immediate <= 2047) {
            // 使用XORI指令
            slice_push(operations, RISCV64_INST(RV_XORI, result, first, second));
        } else {
            // 立即数超出范围，需要先加载到寄存器
            riscv64_asm_operand_t *temp_reg = RO_REG(scratch_reg(c, LIR_FLAG_ALLOC_INT, 0));
            riscv64_mov_imm(op, operations, temp_reg, second->immediate);
            slice_push(operations, RISCV64_INST(RV_XOR, result, first, temp_reg));
        }
    } else {
        // 寄存器间异或操作
        slice_push(operations, RISCV64_INST(RV_XOR, result, first, second));
    }

    return operations;
}

/**
 * 实现取反指令(NOT)
 */
static slice_t *riscv64_native_not(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    riscv64_asm_operand_t *source = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);

    // RISC-V使用XORI指令和-1实现NOT操作
    slice_push(operations, RISCV64_INST(RV_XORI, result, source, RO_IMM(-1)));
    riscv64_extend_narrow(op, operations, result);

    return operations;
}

/**
 * 实现取负指令(NEG)
 */
static slice_t *riscv64_native_neg(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    riscv64_asm_operand_t *source = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);

    if (riscv64_is_integer_operand(op->first)) {
        // RISC-V使用从0减去源值来实现NEG
        slice_push(operations, RISCV64_INST(RV_SUB, result, RO_REG(ZEROREG), source));
        riscv64_extend_narrow(op, operations, result);
    } else {
        // 浮点取负
        if (source->size == DWORD) {
            slice_push(operations, RISCV64_INST(RV_FNEG_S, result, source));
        } else {
            slice_push(operations, RISCV64_INST(RV_FNEG_D, result, source));
        }
    }

    return operations;
}

/**
 * 实现移位指令
 */
static slice_t *riscv64_native_shift(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    riscv64_asm_operand_t *source = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *shift_amount = lir_operand_trans_riscv64(c, op, op->second, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);

    // 选择适当的移位指令
    riscv64_asm_raw_opcode_t opcode;
    riscv64_asm_raw_opcode_t imm_opcode;

    switch (op->code) {
        case LIR_OPCODE_USHL:
            opcode = RV_SLL;
            imm_opcode = RV_SLLI;
            break;
        case LIR_OPCODE_USHR:
            opcode = RV_SRL;
            imm_opcode = RV_SRLI;
            break;
        case LIR_OPCODE_SSHR:
            opcode = RV_SRA;
            imm_opcode = RV_SRAI;
            break;
        default:
            assert(false && "Unsupported shift operation");
    }

    // 处理立即数移位
    if (shift_amount->type == RISCV64_ASM_OPERAND_IMMEDIATE) {
        // 立即数移位, the low 6 bits of the count, as the shift by a register reads it
        slice_push(operations, RISCV64_INST(imm_opcode, result, source, RO_IMM(shift_amount->immediate & 63)));
    } else {
        // 寄存器移位
        slice_push(operations, RISCV64_INST(opcode, result, source, shift_amount));
    }
    riscv64_extend_narrow(op, operations, result);

    return operations;
}

/**
 * 实现比较指令(SCC)
 */
static slice_t *riscv64_native_scc(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    riscv64_asm_operand_t *first = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *second = lir_operand_trans_riscv64(c, op, op->second, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);
    assert(result->type == RISCV64_ASM_OPERAND_REG || result->type == RISCV64_ASM_OPERAND_FREG);

    // 判断是否为整数操作数
    bool is_integer = riscv64_is_integer_operand(op->first);

    if (is_integer) {
        // 整数比较逻辑（处理立即数）
        if (second->type == RISCV64_ASM_OPERAND_IMMEDIATE) {
            // second + 1 below wraps to 0 for the largest unsigned value
            bool wraps = second->immediate == -1 && (op->code == LIR_OPCODE_USLE || op->code == LIR_OPCODE_USGT);
            if (second->immediate < -2048 || second->immediate > 2046 || wraps) {
                riscv64_asm_operand_t *temp_reg = RO_REG(scratch_reg(c, LIR_FLAG_ALLOC_INT, 0));
                riscv64_mov_imm(op, operations, temp_reg, second->immediate);
                second = temp_reg;
            }
        }

        // 整数比较指令
        switch (op->code) {
            case LIR_OPCODE_SGT:
                if (second->type == RISCV64_ASM_OPERAND_IMMEDIATE) {
                    slice_push(operations, RISCV64_INST(RV_SLTI, result, first, RO_IMM(second->immediate + 1)));
                    slice_push(operations, RISCV64_INST(RV_XORI, result, result, RO_IMM(1)));
                } else {
                    slice_push(operations, RISCV64_INST(RV_SLT, result, second, first));
                }
                break;

            case LIR_OPCODE_SGE:
                if (second->type == RISCV64_ASM_OPERAND_IMMEDIATE) {
                    slice_push(operations, RISCV64_INST(RV_SLTI, result, first, second));
                } else {
                    slice_push(operations, RISCV64_INST(RV_SLT, result, first, second));
                }
                slice_push(operations, RISCV64_INST(RV_XORI, result, result, RO_IMM(1)));
                break;

            case LIR_OPCODE_SLT:
                if (second->type == RISCV64_ASM_OPERAND_IMMEDIATE) {
                    slice_push(operations, RISCV64_INST(RV_SLTI, result, first, second));
                } else {
                    slice_push(operations, RISCV64_INST(RV_SLT, result, first, second));
                }
                break;

            case LIR_OPCODE_USLT:
                if (second->type == RISCV64_ASM_OPERAND_IMMEDIATE) {
                    slice_push(operations, RISCV64_INST(RV_SLTIU, result, first, second));
                } else {
                    slice_push(operations, RISCV64_INST(RV_SLTU, result, first, second));
                }
                break;

            case LIR_OPCODE_SLE:
                if (second->type == RISCV64_ASM_OPERAND_IMMEDIATE) {
                    slice_push(operations, RISCV64_INST(RV_SLTI, result, first, RO_IMM(second->immediate + 1)));
                } else {
                    slice_push(operations, RISCV64_INST(RV_SLT, result, second, first));
                    slice_push(operations, RISCV64_INST(RV_XORI, result, result, RO_IMM(1)));
                }
                break;

            case LIR_OPCODE_USLE:
                if (second->type == RISCV64_ASM_OPERAND_IMMEDIATE) {
                    slice_push(operations, RISCV64_INST(RV_SLTIU, result, first, RO_IMM(second->immediate + 1)));
                } else {
                    slice_push(operations, RISCV64_INST(RV_SLTU, result, second, first));
                    slice_push(operations, RISCV64_INST(RV_XORI, result, result, RO_IMM(1)));
                }
                break;

            case LIR_OPCODE_USGT:
                if (second->type == RISCV64_ASM_OPERAND_IMMEDIATE) {
                    // first > second 等价于 !(first <= second) 等价于 !(first < second+1)
                    slice_push(operations, RISCV64_INST(RV_SLTIU, result, first, RO_IMM(second->immediate + 1)));
                    slice_push(operations, RISCV64_INST(RV_XORI, result, result, RO_IMM(1)));
                } else {
                    slice_push(operations, RISCV64_INST(RV_SLTU, result, second, first));
                }
                break;

            case LIR_OPCODE_USGE:
                if (second->type == RISCV64_ASM_OPERAND_IMMEDIATE) {
                    slice_push(operations, RISCV64_INST(RV_SLTIU, result, first, second));
                } else {
                    slice_push(operations, RISCV64_INST(RV_SLTU, result, first, second));
                }
                slice_push(operations, RISCV64_INST(RV_XORI, result, result, RO_IMM(1)));
                break;

            case LIR_OPCODE_SEE:
                if (second->type == RISCV64_ASM_OPERAND_IMMEDIATE) {
                    slice_push(operations, RISCV64_INST(RV_XORI, result, first, second));
                } else {
                    slice_push(operations, RISCV64_INST(RV_XOR, result, first, second));
                }
                slice_push(operations, RISCV64_INST(RV_SLTIU, result, result, RO_IMM(1)));
                break;

            case LIR_OPCODE_SNE:
                if (second->type == RISCV64_ASM_OPERAND_IMMEDIATE) {
                    slice_push(operations, RISCV64_INST(RV_XORI, result, first, second));
                } else {
                    slice_push(operations, RISCV64_INST(RV_XOR, result, first, second));
                }
                slice_push(operations, RISCV64_INST(RV_SLTU, result, RO_REG(ZEROREG), result));
                break;

            default:
                assert(false && "Unsupported integer SCC operation");
        }
    } else {
        // 浮点数比较逻辑
        // 确定使用单精度还是双精度指令
        bool is_double = (first->size == 8); // 8字节为双精度，4字节为单精度

        switch (op->code) {
            case LIR_OPCODE_SGT: // first > second 等价于 second < first
                if (is_double) {
                    slice_push(operations, RISCV64_INST(RV_FLT_D, result, second, first));
                } else {
                    slice_push(operations, RISCV64_INST(RV_FLT_S, result, second, first));
                }
                break;

            case LIR_OPCODE_SGE: // first >= second 等价于 second <= first, NaN 时 !(first < second) 为 true
                if (is_double) {
                    slice_push(operations, RISCV64_INST(RV_FLE_D, result, second, first));
                } else {
                    slice_push(operations, RISCV64_INST(RV_FLE_S, result, second, first));
                }
                break;

            case LIR_OPCODE_SLT: // first < second
                if (is_double) {
                    slice_push(operations, RISCV64_INST(RV_FLT_D, result, first, second));
                } else {
                    slice_push(operations, RISCV64_INST(RV_FLT_S, result, first, second));
                }
                break;

            case LIR_OPCODE_SLE: // first <= second
                if (is_double) {
                    slice_push(operations, RISCV64_INST(RV_FLE_D, result, first, second));
                } else {
                    slice_push(operations, RISCV64_INST(RV_FLE_S, result, first, second));
                }
                break;

            case LIR_OPCODE_SEE: // first == second
                if (is_double) {
                    slice_push(operations, RISCV64_INST(RV_FEQ_D, result, first, second));
                } else {
                    slice_push(operations, RISCV64_INST(RV_FEQ_S, result, first, second));
                }
                break;

            case LIR_OPCODE_SNE: // first != second 等价于 !(first == second)
                if (is_double) {
                    slice_push(operations, RISCV64_INST(RV_FEQ_D, result, first, second));
                } else {
                    slice_push(operations, RISCV64_INST(RV_FEQ_S, result, first, second));
                }
                slice_push(operations, RISCV64_INST(RV_XORI, result, result, RO_IMM(1)));
                break;

            case LIR_OPCODE_USLT: // 浮点数没有无符号比较，使用有符号比较
                if (is_double) {
                    slice_push(operations, RISCV64_INST(RV_FLT_D, result, first, second));
                } else {
                    slice_push(operations, RISCV64_INST(RV_FLT_S, result, first, second));
                }
                break;

            default:
                assert(false && "Unsupported float SCC operation");
        }
    }

    return operations;
}

static slice_t *riscv64_native_bcc(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    assert(op->output->assert_type == LIR_OPERAND_SYMBOL_LABEL);
    assert(op->first->assert_type == LIR_OPERAND_REG);
    // the lower turns a float compare into a set and a branch on it
    assert(((reg_t *) op->first->value)->flag & FLAG(LIR_FLAG_ALLOC_INT));

    riscv64_asm_operand_t *first = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *second = lir_operand_trans_riscv64(c, op, op->second, operations);
    riscv64_asm_operand_t *target = lir_operand_trans_riscv64(c, op, op->output, operations);

    assert(target->type == RISCV64_ASM_OPERAND_SYMBOL);
    target->symbol.reloc_type = ASM_RISCV64_RELOC_BRANCH;

    int branch_opcode;
    bool need_invert = false;
    switch (op->code) {
        case LIR_OPCODE_BEE:
            branch_opcode = RV_BNE;
            break;
        case LIR_OPCODE_BNE:
            branch_opcode = RV_BEQ;
            break;
        case LIR_OPCODE_BLT:
            branch_opcode = RV_BGE;
            break;
        case LIR_OPCODE_BGE:
            branch_opcode = RV_BLT;
            break;
        case LIR_OPCODE_BGT:
            branch_opcode = RV_BGE;
            need_invert = true;
            break;
        case LIR_OPCODE_BLE:
            branch_opcode = RV_BLT;
            need_invert = true;
            break;
        case LIR_OPCODE_BULT:
            branch_opcode = RV_BGEU;
            break;
        case LIR_OPCODE_BUGE:
            branch_opcode = RV_BLTU;
            break;
        case LIR_OPCODE_BUGT:
            branch_opcode = RV_BGEU;
            need_invert = true;
            break;
        case LIR_OPCODE_BULE:
            branch_opcode = RV_BLTU;
            need_invert = true;
            break;
        default:
            assert(false && "Unsupported branch comparison operation");
            return operations;
    }

    riscv64_asm_operand_t *compare_first = first;
    riscv64_asm_operand_t *compare_second = second;
    if (need_invert) {
        compare_first = second;
        compare_second = first;
    }

    // 使用反转跳转模式：BNE + J 来避免跳转范围限制
    riscv64_asm_operand_t *skip_target = RO_IMM(8);

    // the lower leaves no immediate but 0, which is the zero register
    if (compare_first->type == RISCV64_ASM_OPERAND_IMMEDIATE) {
        assert(compare_first->immediate == 0);
        compare_first = RO_REG(ZEROREG);
    }
    if (compare_second->type == RISCV64_ASM_OPERAND_IMMEDIATE) {
        assert(compare_second->immediate == 0);
        compare_second = RO_REG(ZEROREG);
    }
    slice_push(operations, RISCV64_INST(branch_opcode, compare_first, compare_second, skip_target));

    slice_push(operations, RISCV64_INST(RV_J, target));

    return operations;
}

/**
 * 实现无条件跳转指令(BAL)
 */
static slice_t *riscv64_native_bal(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    if (need_eliminate_bal_fn_end(c, op)) {
        return operations;
    }

    riscv64_asm_operand_t *target = lir_operand_trans_riscv64(c, op, op->output, operations);

    assert(target->type == RISCV64_ASM_OPERAND_SYMBOL);
    target->symbol.reloc_type = ASM_RISCV64_RELOC_JAL;

    // 用 RISC-V 的 J 指令进行无条件跳转, J 是 jal 的伪指令，所以直接使用 ASM_RISCV64_RELOC_JAL 重定位即可
    slice_push(operations, RISCV64_INST(RV_J, target));

    return operations;
}

/**
 * 实现函数调用指令(CALL)
 */
static slice_t *riscv64_native_call(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    riscv64_asm_operand_t *fn_addr = lir_operand_trans_riscv64(c, op, op->first, operations);

    // 函数调用
    if (fn_addr->type == RISCV64_ASM_OPERAND_SYMBOL) {
        fn_addr->symbol.reloc_type = ASM_RISCV64_RELOC_CALL;
        // 对于全局函数符号，使用 CALL 伪指令
        slice_push(operations, RISCV64_INST(RV_CALL, fn_addr));
    } else {
        assert(fn_addr->type == RISCV64_ASM_OPERAND_REG);
        // 对于寄存器中的函数地址，使用 JALR 指令
        slice_push(operations, RISCV64_INST(RV_JALR, fn_addr));
    }

    return operations;
}

/**
 * 实现标签指令(LABEL)
 */
static slice_t *riscv64_native_label(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    lir_symbol_label_t *label_operand = op->output->value;

    // 生成标签伪指令
    slice_push(operations, RISCV64_INST(RV_LABEL, RO_SYM(label_operand->ident, label_operand->is_local, 0, 0)));

    return operations;
}

/**
 * 实现清零指令(CLR)
 */
static slice_t *riscv64_native_clr(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);

    if (result->type == RISCV64_ASM_OPERAND_REG) {
        // 对于整数寄存器，使用MV指令和零寄存器
        slice_push(operations, RISCV64_INST(RV_MV, result, RO_REG(ZEROREG)));
    } else {
        // 对于浮点寄存器，需要先清零整数寄存器，再转换
        riscv64_asm_operand_t *temp_reg = RO_REG(scratch_reg(c, LIR_FLAG_ALLOC_INT, 0));
        slice_push(operations, RISCV64_INST(RV_MV, temp_reg, RO_REG(ZEROREG)));

        if (result->size == DWORD) {
            slice_push(operations, RISCV64_INST(RV_FCVT_S_W, result, temp_reg));
        } else {
            slice_push(operations, RISCV64_INST(RV_FCVT_D_W, result, temp_reg));
        }
    }

    return operations;
}

/**
 * 实现内存清零指令(CLV)
 */
static slice_t *riscv64_native_clv(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    lir_operand_t *output = op->output;
    assert(output->assert_type == LIR_OPERAND_REG ||
           output->assert_type == LIR_OPERAND_STACK ||
           output->assert_type == LIR_OPERAND_INDIRECT_ADDR);

    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, output, operations);

    if (output->assert_type == LIR_OPERAND_REG) {
        // 清零寄存器
        return riscv64_native_clr(c, op);
    }

    if (result->type == RISCV64_ASM_OPERAND_INDIRECT) {
        uint8_t size = result->size;

        // 使用零寄存器存储0到内存
        if (size == BYTE) {
            slice_push(operations, RISCV64_INST(RV_SB, RO_REG(ZEROREG), result));
        } else if (size == WORD) {
            slice_push(operations, RISCV64_INST(RV_SH, RO_REG(ZEROREG), result));
        } else if (size == DWORD) {
            slice_push(operations, RISCV64_INST(RV_SW, RO_REG(ZEROREG), result));
        } else {
            slice_push(operations, RISCV64_INST(RV_SD, RO_REG(ZEROREG), result));
        }

        return operations;
    }

    assert(false);
    return operations;
}

/**
 * The prologue and the epilogue run where only arguments or results are live, t0 holds neither of them, so the frame
 * code takes it for an offset beyond the 12 bits of an immediate
 */
#define RISCV64_FRAME_TMP T0

/**
 * The slot of the i-th callee-saved register: above the outgoing stack arguments at sp, which a call
 * would overwrite, and below the locals
 */
static riscv64_asm_operand_t *riscv64_callee_saved_slot(closure_t *c, lir_op_t *op, slice_t *operations, int i) {
    int64_t offset = c->call_stack_max_offset + (c->callee_saved->count - 1 - i) * QWORD;
    if (offset <= 2047) {
        return RO_INDIRECT(R_SP, offset, QWORD);
    }

    riscv64_mov_imm(op, operations, RO_REG(RISCV64_FRAME_TMP), offset);
    slice_push(operations, RISCV64_INST(RV_ADD, RO_REG(RISCV64_FRAME_TMP), RO_REG(R_SP), RO_REG(RISCV64_FRAME_TMP)));
    return RO_INDIRECT(RISCV64_FRAME_TMP, 0, QWORD);
}

/**
 * 实现函数开始指令(FN_BEGIN)
 */
static slice_t *riscv64_native_fn_begin(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    if (c->fndef->is_naked) {
        return operations;
    }

    int64_t offset = c->stack_offset;
    offset += c->call_stack_max_offset;

    // callee-saved 寄存器占用的栈空间
    int64_t callee_saved_size = c->callee_saved->count * QWORD;
    offset += callee_saved_size;

    // 按16字节对齐栈
    offset = align_up(offset, 16);

    // 保存返回地址和帧指针
    // 对于RISC-V，需要保存ra(x1)和fp(s0/x8)
    slice_push(operations, RISCV64_INST(RV_ADDI, RO_REG(R_SP), RO_REG(R_SP), RO_IMM(-16)));
    slice_push(operations, RISCV64_INST(RV_SD, RO_REG(RA), RO_INDIRECT(R_SP, 8, QWORD))); // ret_addr
    slice_push(operations, RISCV64_INST(RV_SD, RO_REG(R_FP), RO_INDIRECT(R_SP, 0, QWORD))); // prev_fp

    // 更新帧指针(fp+0 = prev_fp, fp+8 = ret_addr)
    slice_push(operations, RISCV64_INST(RV_ADDI, RO_REG(R_FP), RO_REG(R_SP), RO_IMM(0)));

    // 分配栈空间
    if (offset > 0) {
        if (offset > 2047) {
            riscv64_mov_imm(op, operations, RO_REG(RISCV64_FRAME_TMP), offset);
            slice_push(operations, RISCV64_INST(RV_SUB, RO_REG(R_SP), RO_REG(R_SP), RO_REG(RISCV64_FRAME_TMP)));
        } else {
            slice_push(operations, RISCV64_INST(RV_ADDI, RO_REG(R_SP), RO_REG(R_SP), RO_IMM(-offset)));
        }
    }

    // 保存 callee-saved 寄存器
    for (int i = 0; i < c->callee_saved->count; ++i) {
        reg_t *reg = c->callee_saved->take[i];
        riscv64_asm_operand_t *slot = riscv64_callee_saved_slot(c, op, operations, i);
        bool is_float = (reg->flag & FLAG(LIR_FLAG_ALLOC_FLOAT)) != 0;
        if (is_float) {
            slice_push(operations, RISCV64_INST(RV_FSD, RO_REG(reg), slot));
        } else {
            slice_push(operations, RISCV64_INST(RV_SD, RO_REG(reg), slot));
        }
    }

    // gc_bits 补 0
    if (c->call_stack_max_offset) {
        uint16_t bits_start = c->stack_offset / POINTER_SIZE;
        uint16_t bits_count = c->call_stack_max_offset / POINTER_SIZE;
        for (int i = 0; i < bits_count; ++i) {
            bitmap_grow_set(c->stack_gc_bits, bits_start + i, 0);
        }
    }

    c->stack_offset = offset;
    return operations;
}

/**
 * 实现函数结束指令(FN_END)
 */
static slice_t *riscv64_native_return(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    // #naked asm has no frame to take down
    if (c->fndef->is_naked) {
        if (op->output) {
            // JMP f goes there instead
            riscv64_asm_operand_t *target = lir_operand_trans_riscv64(c, op, op->output, operations);
            target->symbol.reloc_type = ASM_RISCV64_RELOC_CALL;
            slice_push(operations, RISCV64_INST(RV_TAIL, target));
            return operations;
        }
        slice_push(operations, RISCV64_INST(RV_RET));
        return operations;
    }

    // 恢复 callee-saved 寄存器 (逆序)
    for (int i = c->callee_saved->count - 1; i >= 0; --i) {
        reg_t *reg = c->callee_saved->take[i];
        riscv64_asm_operand_t *slot = riscv64_callee_saved_slot(c, op, operations, i);
        bool is_float = (reg->flag & FLAG(LIR_FLAG_ALLOC_FLOAT)) != 0;
        if (is_float) {
            slice_push(operations, RISCV64_INST(RV_FLD, RO_REG(reg), slot));
        } else {
            slice_push(operations, RISCV64_INST(RV_LD, RO_REG(reg), slot));
        }
    }

    // 恢复栈指针
    if (c->stack_offset > 0) {
        if (c->stack_offset > 2047) {
            riscv64_mov_imm(op, operations, RO_REG(RISCV64_FRAME_TMP), c->stack_offset);
            slice_push(operations, RISCV64_INST(RV_ADD, RO_REG(R_SP), RO_REG(R_SP), RO_REG(RISCV64_FRAME_TMP)));
        } else {
            slice_push(operations, RISCV64_INST(RV_ADDI, RO_REG(R_SP), RO_REG(R_SP), RO_IMM(c->stack_offset)));
        }
    }

    // 恢复帧指针和返回地址
    slice_push(operations, RISCV64_INST(RV_LD, RO_REG(R_FP), RO_INDIRECT(R_SP, 0, QWORD)));
    slice_push(operations, RISCV64_INST(RV_LD, RO_REG(RA), RO_INDIRECT(R_SP, 8, QWORD)));
    slice_push(operations, RISCV64_INST(RV_ADDI, RO_REG(R_SP), RO_REG(R_SP), RO_IMM(16)));

    // 返回
    slice_push(operations, RISCV64_INST(RV_RET));

    return operations;
}

static slice_t *riscv64_native_fn_end(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    if (lir_returns_at_end(c)) {
        operations = riscv64_native_return(c, op);
    }

    // assist preempt label
    //    char *preempt_ident = str_connect(c->linkident, ".preempt");
    //    slice_push(operations, RISCV64_INST(RV_LABEL, RO_SYM(preempt_ident, true, 0, 0)));
    //    slice_push(operations, RISCV64_INST(RV_CALL, RO_SYM(ASSIST_PREEMPT_YIELD_IDENT, false, 0, 0)));
    //
    //    char *safepoint_ident = str_connect(c->linkident, ".sp.end");
    //    slice_push(operations, RISCV64_INST(RV_J, RO_SYM(safepoint_ident, true, 0, 0)));

    return operations;
}

/**
 * 实现加载有效地址指令(LEA)
 */
static slice_t *riscv64_native_lea(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    riscv64_asm_operand_t *addr = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);

    if (op->first->assert_type == LIR_OPERAND_SYMBOL_LABEL ||
        op->first->assert_type == LIR_OPERAND_SYMBOL_VAR) {
        // 加载符号地址，使用 LA 伪指令, LA 指令和 CALL 指令使用同样的重定位方式
        addr->symbol.reloc_type = ASM_RISCV64_RELOC_CALL;
        slice_push(operations, RISCV64_INST(RV_LA, result, addr));
    } else if (op->first->assert_type == LIR_OPERAND_STACK ||
               op->first->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
        // the operand already holds the address: base + index * scale or a far offset is in a scratch register, and
        // what is left of the offset fits in 12 bits
        assert(addr->type == RISCV64_ASM_OPERAND_INDIRECT);
        slice_push(operations, RISCV64_INST(RV_ADDI, result, RO_REG(addr->indirect.reg), RO_IMM(addr->indirect.offset)));
    }

    return operations;
}

/**
 * 实现空操作指令(NOP)
 */
static slice_t *riscv64_native_nop(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    return operations;
}

static slice_t *riscv64_native_asm_nop(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    slice_push(operations, RISCV64_INST(RV_ADDI, RO_REG(ZEROREG), RO_REG(ZEROREG), RO_IMM(0)));
    return operations;
}

// the assembler runs the inst once the layout is known, see macro_encode
static slice_t *riscv64_native_raw_asm(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    riscv64_asm_inst_t *inst = RISCV64_INST(RV_RAW);
    inst->raw = op;
    slice_push(operations, inst);
    return operations;
}

/**
 * 扩展指令(SEXT/UEXT)：按源操作数的宽度扩展，再按结果自己的类型扩展
 */
static slice_t *riscv64_native_ext(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    riscv64_asm_operand_t *source = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);

    bool load = lir_op_extend_load(op);
    int64_t source_size = load ? source->size : op->first->size;
    bool sign = op->code == LIR_OPCODE_SEXT;
    riscv64_asm_raw_opcode_t extend = RV_MV;
    if (source_size == BYTE) {
        extend = load ? (sign ? RV_LB : RV_LBU) : (sign ? RV_SEXT_B : RV_ZEXT_B);
    } else if (source_size == WORD) {
        extend = load ? (sign ? RV_LH : RV_LHU) : (sign ? RV_SEXT_H : RV_ZEXT_H);
    } else if (source_size == DWORD) {
        extend = load ? (sign ? RV_LW : RV_LWU) : (sign ? RV_SEXT_W : RV_ZEXT_W);
    }
    slice_push(operations, RISCV64_INST(extend, result, source));
    // a signed source in a narrow unsigned result still has its sign above the width of the result
    if (op->output->size < source_size ||
        (sign && op->output->size < QWORD && !is_signed(lir_operand_type(op->output).map_imm_kind))) {
        riscv64_extend_narrow(op, operations, result);
    }

    return operations;
}

/**
 * 截断指令(TRUNC)：保留低位，再按结果自己的类型扩展
 */
static slice_t *riscv64_native_trunc(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    assert(op->output->assert_type == LIR_OPERAND_REG || op->first->assert_type == LIR_OPERAND_REG);
    assert(op->first->size > op->output->size);

    riscv64_asm_operand_t *source = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);

    riscv64_extend_into(op, operations, result, source);

    return operations;
}

static slice_t *riscv64_native_ftrunc(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    riscv64_asm_operand_t *source = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);

    // f64 -> f32 转换
    slice_push(operations, RISCV64_INST(RV_FCVT_S_D, result, source));

    return operations;
}

/**
 * 实现浮点数扩展指令(FEXT) - 单精度到双精度
 */
static slice_t *riscv64_native_fext(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    riscv64_asm_operand_t *source = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);

    slice_push(operations, RISCV64_INST(RV_FCVT_D_S, result, source));

    return operations;
}

/**
 * 实现浮点数转有符号整数指令(FTOSI)
 */
static slice_t *riscv64_native_ftosi(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    riscv64_asm_operand_t *source = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);

    // 根据源浮点数精度和目标整数大小选择指令
    if (source->size == DWORD) {
        // 单精度浮点转整数
        if (result->size == DWORD) {
            slice_push(operations, RISCV64_INST(RV_FCVT_W_S, result, source, RO_RDM(RISCV64_RTZ))); // RTZ模式
        } else {
            slice_push(operations, RISCV64_INST(RV_FCVT_L_S, result, source, RO_RDM(RISCV64_RTZ))); // RTZ模式
        }
    } else {
        // 双精度浮点转整数
        if (result->size == DWORD) {
            slice_push(operations, RISCV64_INST(RV_FCVT_W_D, result, source, RO_RDM(RISCV64_RTZ))); // RTZ模式
        } else {
            slice_push(operations, RISCV64_INST(RV_FCVT_L_D, result, source, RO_RDM(RISCV64_RTZ))); // RTZ模式
        }
    }
    if (op->output->size < DWORD) {
        riscv64_extend_narrow(op, operations, result);
    }

    return operations;
}

static slice_t *riscv64_native_ftoui(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    riscv64_asm_operand_t *source = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);


    // 根据源浮点数精度和目标整数大小选择指令
    if (source->size == DWORD) {
        // 单精度浮点转无符号整数
        if (result->size == DWORD) {
            slice_push(operations, RISCV64_INST(RV_FCVT_L_S, result, source, RO_RDM(RISCV64_RTZ))); // RTZ模式
        } else {
            slice_push(operations, RISCV64_INST(RV_FCVT_LU_S, result, source, RO_RDM(RISCV64_RTZ))); // RTZ模式
        }
    } else {
        // 双精度浮点转无符号整数
        if (result->size == DWORD) {
            slice_push(operations, RISCV64_INST(RV_FCVT_L_D, result, source, RO_RDM(RISCV64_RTZ))); // RTZ模式
        } else {
            slice_push(operations, RISCV64_INST(RV_FCVT_LU_D, result, source, RO_RDM(RISCV64_RTZ))); // RTZ模式
        }
    }
    riscv64_extend_narrow(op, operations, result);

    return operations;
}


/**
 * 实现有符号整数转浮点数指令(SITOF)
 */
static slice_t *riscv64_native_sitof(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    riscv64_asm_operand_t *source = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);

    // 根据源整数大小和目标浮点数精度选择指令
    if (result->size == DWORD) {
        // 转换为单精度浮点数
        if (source->size <= DWORD) {
            slice_push(operations, RISCV64_INST(RV_FCVT_S_W, result, source));
        } else {
            slice_push(operations, RISCV64_INST(RV_FCVT_S_L, result, source));
        }
    } else {
        // 转换为双精度浮点数
        if (source->size <= DWORD) {
            slice_push(operations, RISCV64_INST(RV_FCVT_D_W, result, source));
        } else {
            slice_push(operations, RISCV64_INST(RV_FCVT_D_L, result, source));
        }
    }

    return operations;
}

/**
 * BITCAST: fmv.x.w, fmv.x.d, fmv.w.x or fmv.d.x between the register files, a plain move inside one. A narrow integer
 * result is extended by its own type: fmv.x.w always extends the sign
 */
static slice_t *riscv64_native_bitcast(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    riscv64_asm_operand_t *source = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);
    bool from_int = riscv64_is_integer_operand(op->first);
    bool to_int = riscv64_is_integer_operand(op->output);
    bool is_double = type_kind_sizeof(lir_operand_type(op->output).map_imm_kind) == QWORD;

    riscv64_asm_raw_opcode_t code;
    if (from_int && to_int) {
        code = RV_MV;
    } else if (!from_int && !to_int) {
        code = is_double ? RV_FMV_D : RV_FMV_S;
    } else if (to_int) {
        code = is_double ? RV_FMV_X_D : RV_FMV_X_W;
    } else {
        code = is_double ? RV_FMV_D_X : RV_FMV_W_X;
    }
    slice_push(operations, RISCV64_INST(code, result, source));
    if (to_int) {
        riscv64_extend_narrow(op, operations, result);
    }
    return operations;
}

/**
 * 实现无符号整数转浮点数指令(UITOF)
 */
static slice_t *riscv64_native_uitof(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    riscv64_asm_operand_t *source = lir_operand_trans_riscv64(c, op, op->first, operations);
    riscv64_asm_operand_t *result = lir_operand_trans_riscv64(c, op, op->output, operations);

    // 根据源整数大小和目标浮点数精度选择指令
    if (result->size == DWORD) {
        // 转换为单精度浮点数
        if (source->size <= DWORD) {
            slice_push(operations, RISCV64_INST(RV_FCVT_S_WU, result, source));
        } else {
            slice_push(operations, RISCV64_INST(RV_FCVT_S_LU, result, source));
        }
    } else {
        // 转换为双精度浮点数
        if (source->size <= DWORD) {
            slice_push(operations, RISCV64_INST(RV_FCVT_D_WU, result, source));
        } else {
            slice_push(operations, RISCV64_INST(RV_FCVT_D_LU, result, source));
        }
    }

    return operations;
}


static slice_t *riscv64_native_safepoint(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    reg_t *flag_reg = op->output->value;
    riscv64_asm_operand_t *flag = RO_REG(flag_reg);

    slice_push(operations, RISCV64_INST(RV_LD, flag, RO_INDIRECT(S11, 0, QWORD)));

    //    char *preempt_ident = str_connect(c->linkident, ".preempt");
    //    slice_push(operations, RISCV64_INST(RV_BNE, flag, RO_REG(ZEROREG), RO_SYM(preempt_ident, true, 0, 0)));
    //
    //    // 增加一个跳回 label, preempt.end
    //    char *safepoint_ident = str_connect(c->linkident, ".sp.end");
    //    slice_push(operations, RISCV64_INST(RV_LABEL, RO_SYM(safepoint_ident, true, 0, 0)));

    // 比较值是否为 0, 进行指令跳过
    slice_push(operations, RISCV64_INST(RV_BEQ, flag, RO_REG(ZEROREG), RO_IMM(12)));
    slice_push(operations, RISCV64_INST(RV_CALL, RO_SYM(ASSIST_PREEMPT_YIELD_IDENT, false, 0, ASM_RISCV64_RELOC_CALL)));

    return operations;
}


static slice_t *riscv64_native_push(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    riscv64_asm_operand_t *value = lir_operand_trans_riscv64(c, op, op->first, operations);

    // 先减少 SP (栈指针向下增长)
    slice_push(operations, RISCV64_INST(RV_ADDI, RO_REG(R_SP), RO_REG(R_SP), RO_IMM(-value->size)));

    // 将值存储到栈上
    assert(value->size >= 4);
    if (value->size == 4) {
        slice_push(operations, RISCV64_INST(RV_SW, value, RO_INDIRECT(R_SP, 0, value->size)));
    } else {
        slice_push(operations, RISCV64_INST(RV_SD, value, RO_INDIRECT(R_SP, 0, value->size)));
    }

    return operations;
}

// add imm to reg, through the scratch register when imm does not fit the 12 bits of addi
static void riscv64_memcpy_add(closure_t *c, lir_op_t *op, slice_t *operations, reg_t *result, reg_t *reg, int64_t imm) {
    if (imm >= -2048 && imm <= 2047) {
        slice_push(operations, RISCV64_INST(RV_ADDI, RO_REG(result), RO_REG(reg), RO_IMM(imm)));
        return;
    }
    reg_t *tmp = scratch_reg(c, LIR_FLAG_ALLOC_INT, 0);
    riscv64_mov_imm(op, operations, RO_REG(tmp), imm);
    slice_push(operations, RISCV64_INST(RV_ADD, RO_REG(result), RO_REG(reg), RO_REG(tmp)));
}

static void riscv64_memcpy_word(lir_op_t *op, slice_t *operations, reg_t *data, reg_t *dst, reg_t *src, int64_t offset) {
    slice_push(operations, RISCV64_INST(RV_FLD, RO_REG(data), RO_INDIRECT(src, offset, QWORD)));
    slice_push(operations, RISCV64_INST(RV_FSD, RO_REG(data), RO_INDIRECT(dst, offset, QWORD)));
}

/**
 * MEMCPY (dst, src[, count]) -> data, #n (riscv64 has no flags), the shape of arm64_native_memcpy with 8 byte words:
 *
 *   n <= 256:  fld data, o(src); fsd data, o(dst)                    for each whole 8 bytes
 *   n > 256:   count = n / 32, set before the op                     done = n & ~31
 *           L: four of fld data, o(src); fsd data, o(dst); addi src, src, 32; addi dst, dst, 32;
 *              addi count, count, -1; bnez count, L
 *              the whole words left, then src -= done; dst -= done
 *
 * The 1..7 bytes left are one more 8 byte copy that ends at n, overlapping bytes already copied. The loop branches to
 * a label: the assembler picks 2 or 4 bytes for an instruction by its registers, so its length is not known here.
 */
static slice_t *riscv64_native_memcpy(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    slice_t *inputs = op->first->value;
    reg_t *dst = reg_select(((reg_t *) ((lir_operand_t *) inputs->take[0])->value)->index, TYPE_UINT64);
    reg_t *src = reg_select(((reg_t *) ((lir_operand_t *) inputs->take[1])->value)->index, TYPE_UINT64);
    reg_t *data = op->output->value;
    int64_t size = (int64_t) ((lir_imm_t *) op->addend->value)->uint_value;
    assert(size >= 8);

    if (dst->index == src->index) {
        return operations;
    }

    int64_t done = 0;
    if (size > LIR_MEMCPY_UNROLL_MAX) {
        char *loop_ident = local_sym_with_fn(c, dsprintf(".memcpy.%d", c->memcpy_count++));
        reg_t *count = ((lir_operand_t *) inputs->take[2])->value;
        done = size & ~31;
        slice_push(operations, RISCV64_INST(RV_LABEL, RO_SYM(loop_ident, true, 0, 0)));
        for (int64_t o = 0; o < 32; o += 8) {
            riscv64_memcpy_word(op, operations, data, dst, src, o);
        }
        slice_push(operations, RISCV64_INST(RV_ADDI, RO_REG(src), RO_REG(src), RO_IMM(32)));
        slice_push(operations, RISCV64_INST(RV_ADDI, RO_REG(dst), RO_REG(dst), RO_IMM(32)));
        slice_push(operations, RISCV64_INST(RV_ADDI, RO_REG(count), RO_REG(count), RO_IMM(-1)));
        slice_push(operations, RISCV64_INST(RV_BNE, RO_REG(count), RO_REG(ZEROREG), RO_SYM(loop_ident, true, 0, 0)));
    }

    // src and dst point done bytes further, size - done bytes are left
    int64_t left = size - done;
    int64_t o = 0;
    for (; o + 8 <= left; o += 8) {
        riscv64_memcpy_word(op, operations, data, dst, src, o);
    }
    if (o < left) {
        riscv64_memcpy_word(op, operations, data, dst, src, left - 8);
    }

    if (done > 0) {
        riscv64_memcpy_add(c, op, operations, src, src, -done);
        riscv64_memcpy_add(c, op, operations, dst, dst, -done);
    }
    return operations;
}

// 指令分发表
static riscv64_native_fn riscv64_native_table[] = {
        [LIR_OPCODE_MEMCPY] = riscv64_native_memcpy,
        [LIR_OPCODE_CLR] = riscv64_native_clr,
        [LIR_OPCODE_CLV] = riscv64_native_clv,
        [LIR_OPCODE_NOP] = riscv64_native_nop,
        [LIR_OPCODE_ASM_NOP] = riscv64_native_asm_nop,
        [LIR_OPCODE_RAW_ASM] = riscv64_native_raw_asm,
        [LIR_OPCODE_CALL] = riscv64_native_call,
        [LIR_OPCODE_RT_CALL] = riscv64_native_call,
        [LIR_OPCODE_LABEL] = riscv64_native_label,
        [LIR_OPCODE_PUSH] = riscv64_native_push, // 待实现
        [LIR_OPCODE_RETURN] = riscv64_native_return,
        [LIR_OPCODE_RET] = riscv64_native_nop,
        [LIR_OPCODE_BAL] = riscv64_native_bal,

        [LIR_OPCODE_BEE] = riscv64_native_bcc,
        [LIR_OPCODE_BNE] = riscv64_native_bcc,
        [LIR_OPCODE_BGE] = riscv64_native_bcc,
        [LIR_OPCODE_BGT] = riscv64_native_bcc,
        [LIR_OPCODE_BLE] = riscv64_native_bcc,
        [LIR_OPCODE_BLT] = riscv64_native_bcc,
        [LIR_OPCODE_BUGE] = riscv64_native_bcc,
        [LIR_OPCODE_BUGT] = riscv64_native_bcc,
        [LIR_OPCODE_BULE] = riscv64_native_bcc,
        [LIR_OPCODE_BULT] = riscv64_native_bcc,

        // 一元运算符
        [LIR_OPCODE_NEG] = riscv64_native_neg,

        // 位运算
        [LIR_OPCODE_XOR] = riscv64_native_xor,
        [LIR_OPCODE_NOT] = riscv64_native_not,
        [LIR_OPCODE_OR] = riscv64_native_or,
        [LIR_OPCODE_AND] = riscv64_native_and,
        [LIR_OPCODE_SSHR] = riscv64_native_shift,
        [LIR_OPCODE_USHL] = riscv64_native_shift,
        [LIR_OPCODE_USHR] = riscv64_native_shift,

        // 算数运算
        [LIR_OPCODE_ADD] = riscv64_native_add,
        [LIR_OPCODE_SUB] = riscv64_native_sub,
        [LIR_OPCODE_UDIV] = riscv64_native_div,
        [LIR_OPCODE_SDIV] = riscv64_native_div,
        [LIR_OPCODE_MUL] = riscv64_native_mul,
        [LIR_OPCODE_UMULH] = riscv64_native_mulh,
        [LIR_OPCODE_SMULH] = riscv64_native_mulh,
        [LIR_OPCODE_UREM] = riscv64_native_rem,
        [LIR_OPCODE_SREM] = riscv64_native_rem,

        // 逻辑相关运算符
        [LIR_OPCODE_SGT] = riscv64_native_scc,
        [LIR_OPCODE_SGE] = riscv64_native_scc,
        [LIR_OPCODE_SLT] = riscv64_native_scc,
        [LIR_OPCODE_USLT] = riscv64_native_scc,
        [LIR_OPCODE_SLE] = riscv64_native_scc,
        [LIR_OPCODE_USLE] = riscv64_native_scc,
        [LIR_OPCODE_USGT] = riscv64_native_scc,
        [LIR_OPCODE_USGE] = riscv64_native_scc,
        [LIR_OPCODE_SEE] = riscv64_native_scc,
        [LIR_OPCODE_SNE] = riscv64_native_scc,

        [LIR_OPCODE_MOVE] = riscv64_native_mov,
        [LIR_OPCODE_LEA] = riscv64_native_lea,

        // 类型扩展
        [LIR_OPCODE_UEXT] = riscv64_native_ext,
        [LIR_OPCODE_SEXT] = riscv64_native_ext,
        [LIR_OPCODE_TRUNC] = riscv64_native_trunc,
        [LIR_OPCODE_FTRUNC] = riscv64_native_ftrunc,
        [LIR_OPCODE_FEXT] = riscv64_native_fext,
        [LIR_OPCODE_FTOSI] = riscv64_native_ftosi,
        [LIR_OPCODE_FTOUI] = riscv64_native_ftoui,
        [LIR_OPCODE_SITOF] = riscv64_native_sitof,
        [LIR_OPCODE_UITOF] = riscv64_native_uitof,
        [LIR_OPCODE_BITCAST] = riscv64_native_bitcast,


        [LIR_OPCODE_FN_BEGIN] = riscv64_native_fn_begin,
        [LIR_OPCODE_FN_END] = riscv64_native_fn_end,

        [LIR_OPCODE_SAFEPOINT] = riscv64_native_safepoint,
};

/**
 * 指令分发函数
 */
static slice_t *riscv64_native_op(closure_t *c, lir_op_t *op) {
    riscv64_native_fn fn = riscv64_native_table[op->code];
    assert(fn && "riscv64 native op not support");
    return fn(c, op);
}

/**
 * 处理基本块
 */
/**
 * A scratch register the op borrowed holds what it held before the op again after it: its value waits in its lend
 * cell. A branch takes no scratch register, the allocator leaves its operands registers
 */
static slice_t *riscv64_native_lend(closure_t *c, lir_op_t *op, slice_t *operations) {
    // without its cells the function is generated again, what this pass gives is dropped
    if (!c->lend_slot) {
        return operations;
    }

    slice_t *saves = slice_new();
    slice_t *restores = slice_new();
    for (int f = 0; f < 2; ++f) {
        for (int n = 0; n < 2; ++n) {
            if (!c->scratch_lent[f][n]) {
                continue;
            }
            reg_t *reg = c->scratch[f][n];
            int64_t offset = c->stack_offset + lend_cell(c, f, n);
            assert(offset <= 2047);
            slice_push(saves, RISCV64_INST(f ? RV_FSD : RV_SD, RO_REG(reg), RO_INDIRECT(R_SP, offset, QWORD)));
            slice_push(restores, RISCV64_INST(f ? RV_FLD : RV_LD, RO_REG(reg), RO_INDIRECT(R_SP, offset, QWORD)));
        }
    }
    if (!saves->count) {
        return operations;
    }

    assert(!lir_op_branch(op));
    slice_concat(saves, operations);
    slice_concat(saves, restores);
    return saves;
}

static slice_t *riscv64_native_block(closure_t *c, basic_block_t *block) {
    slice_t *operations = slice_new();
    linked_node *current = linked_first(block->operations);

    while (current->value != NULL) {
        lir_op_t *op = current->value;
        scratch_begin(c, block, op);
        slice_concat(operations, riscv64_native_lend(c, op, riscv64_native_op(c, op)));
        current = current->succ;
    }

    return operations;
}

/**
 * 主入口函数
 */
static void riscv64_native_blocks(closure_t *c) {
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        slice_concat(c->asm_operations, riscv64_native_block(c, block));
    }
}

void riscv64_native(closure_t *c) {
    assert(c->module);

    // a lend without its cells takes them as the last slot of the frame, and the function is generated again
    int64_t stack_offset = c->stack_offset;
    riscv64_native_blocks(c);
    if (c->lend_missing) {
        c->stack_offset = stack_offset;
        lend_slot_new(c);
        c->lend_missing = false;
        c->asm_operations = slice_new();
        riscv64_native_blocks(c);
        assert(!c->lend_missing);
    }
}
