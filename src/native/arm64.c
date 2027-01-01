#include "arm64.h"
#include "flow.h"
#include "src/debug/debug.h"
#include "src/register/arch/arm64.h"
#include "src/register/interval.h"
#include <assert.h>

static slice_t *arm64_native_block(closure_t *c, basic_block_t *block);

static slice_t *arm64_native_lea(closure_t *c, lir_op_t *op);

// the scratch register of the op native generates, see scratch_reg, in the size the value takes
static reg_t *arm64_scratch(closure_t *c, lir_flag_t alloc_type, uint8_t size) {
    return reg_find(alloc_type, scratch_reg(c, alloc_type, 0)->index, size);
}

typedef slice_t *(*arm64_native_fn)(closure_t *c, lir_op_t *op);

/**
 * 分发入口, 基于 op->code 做选择(包含 label code)
 * @param c
 * @param op
 * @return
 */
static slice_t *arm64_native_op(closure_t *c, lir_op_t *op);

/**
 * 处理大数值的移动操作
 * @param operations 操作序列
 * @param result 目标寄存器操作数
 * @param value 需要移动的值
 */
static void arm64_mov_imm(lir_op_t *op, slice_t *operations, arm64_asm_operand_t *result, int64_t value) {
    if (value >= -0XFFFF && value <= 0xFFFF) {
        slice_push(operations, ARM64_INST(R_MOV, result, ARM64_IMM(value)));
        return;
    }

    // 超过 16位的数处理, result 可能是 32位的 w 寄存器，统一转换成 64位的 x 寄存器处理
    assert(result->type == ARM64_ASM_OPERAND_REG);
    result = ARM64_REG(reg_select(result->reg.index, TYPE_INT64));

    // 大数或负数需要使用 MOVZ, MOVK 组合
    uint64_t uvalue = value;
    // 处理低 0 - 16 位
    slice_push(operations, ARM64_INST(R_MOV, result, ARM64_IMM(uvalue & 0xFFFF)));

    if ((uvalue >> 16) & 0xFFFF) {
        // 16 - 32
        slice_push(operations, ARM64_INST(R_MOVK, result, ARM64_IMM((uvalue >> 16) & 0xFFFF), ARM64_SHIFT(16)));
    }
    if ((uvalue >> 32) & 0xFFFF) {
        // 32 - 48
        slice_push(operations, ARM64_INST(R_MOVK, result, ARM64_IMM((uvalue >> 32) & 0xFFFF), ARM64_SHIFT(32)));
    }
    if ((uvalue >> 48) & 0xFFFF) {
        // 48 - 64
        slice_push(operations, ARM64_INST(R_MOVK, result, ARM64_IMM((uvalue >> 48) & 0xFFFF), ARM64_SHIFT(48)));
    }
}

static bool arm64_imm_fits(int64_t imm) {
    return imm >= -((1 << 12) - 1) && imm <= ((1 << 12) - 1);
}

/**
 * An immediate beyond 4095 goes through tmp
 */
static arm64_asm_operand_t *arm64_imm_through(lir_op_t *op, slice_t *operations, int64_t imm, reg_t *tmp) {
    if (arm64_imm_fits(imm)) {
        return ARM64_IMM(imm);
    }
    arm64_mov_imm(op, operations, ARM64_REG(tmp), imm);
    return ARM64_REG(tmp);
}

/**
 * An immediate beyond 4095 goes through the scratch register
 */
static arm64_asm_operand_t *arm64_imm_operand(closure_t *c, lir_op_t *op, slice_t *operations, int64_t imm) {
    return arm64_imm_through(op, operations, imm, arm64_imm_fits(imm) ? NULL : arm64_scratch(c, LIR_FLAG_ALLOC_INT, QWORD));
}

static bool arm64_is_integer_operand(lir_operand_t *operand) {
    if (operand->assert_type == LIR_OPERAND_REG) {
        reg_t *reg = operand->value;
        return reg->flag & FLAG(LIR_FLAG_ALLOC_INT);
    }

    // bool 也被失败成 int 类型
    return !is_float(lir_operand_type(operand).map_imm_kind);
}

// arm64 has no 8 and 16 bit arithmetic. The 32 bit operation leaves its carry or its inverted bits above the width of a
// narrow result, and a right shift, a division or a comparison reads them, so the result is extended from its own
// width in place. A narrow value in a register is always extended: loads and constants are, and so is every result.
static void arm64_extend_narrow(lir_op_t *op, slice_t *operations, arm64_asm_operand_t *result) {
    if (result->type != ARM64_ASM_OPERAND_REG || !arm64_is_integer_operand(op->output)) {
        return;
    }

    int64_t size = op->output->size;
    if (size != BYTE && size != WORD) {
        return;
    }

    bool sign = is_signed(lir_operand_type(op->output).map_imm_kind);
    arm64_asm_raw_opcode_t extend = size == BYTE ? (sign ? R_SXTB : R_UXTB) : (sign ? R_SXTH : R_UXTH);
    slice_push(operations, ARM64_INST(extend, result, result));
}

static void arm64_gen_cmp(closure_t *c, lir_op_t *op, slice_t *operations, arm64_asm_operand_t *source,
                          arm64_asm_operand_t *dest, bool is_int) {
    if (is_int) {
        arm64_asm_raw_opcode_t opcode;
        // a 32 bit compare reads the immediate as 32 bits: 0xffffffff is -1, a cmn #1
        if (source->type == ARM64_ASM_OPERAND_IMMEDIATE && dest->type == ARM64_ASM_OPERAND_REG && dest->size == 4 &&
            source->immediate > 4095 && source->immediate <= UINT32_MAX && (int32_t) source->immediate < 0 &&
            (int32_t) source->immediate >= -4095) {
            source->immediate = (int32_t) source->immediate;
        }
        // the least integer has no negation: it is compared as it is, through the scratch register below
        int64_t least = dest->size == 4 ? INT32_MIN : INT64_MIN;
        if (source->type == ARM64_ASM_OPERAND_IMMEDIATE && source->immediate < 0 && source->immediate != least) {
            source->immediate = -source->immediate;
            opcode = R_CMN;
        } else {
            opcode = R_CMP;
        }

        if (source->type == ARM64_ASM_OPERAND_IMMEDIATE && (source->immediate > 4095 || source->immediate < 0)) {
            // the immediate goes through the scratch register
            arm64_asm_operand_t *free_reg = ARM64_REG(arm64_scratch(c, LIR_FLAG_ALLOC_INT, source->size <= 4 ? DWORD : QWORD));
            arm64_mov_imm(op, operations, free_reg, source->immediate);
            source = free_reg;
        }


        slice_push(operations, ARM64_INST(opcode, dest, source));
    } else {
        assert(dest->type == ARM64_ASM_OPERAND_FREG);
        slice_push(operations, ARM64_INST(R_FCMP, dest, source));
    }
}

// an unsigned offset in units of mem_size (unit at most for a frame slot) a load or store reaches
static bool arm64_unsigned_reach(int64_t offset, int64_t mem_size, int64_t unit) {
    return offset >= 0 && offset % mem_size == 0 && offset / unit <= 4095;
}

// a load or store that takes an unsigned offset scaled by its size: a MOVE, a load that extends, a CLV (a store of the
// zero register), or a memory second of any other op, which convert_operand_to_free_reg loads with the same ldr
static bool arm64_scaled_reach(lir_op_t *op, lir_operand_t *operand, bool is_stack, int64_t mem_size) {
    return (op->code == LIR_OPCODE_MOVE || op->code == LIR_OPCODE_CLV || lir_op_extend_load(op) ||
            (operand->pos == LIR_FLAG_SECOND && !is_stack)) &&
           (op->code == LIR_OPCODE_CLV ||
            (!lir_operand_vector_reg(op->first) && !lir_operand_vector_reg(op->output))) &&
           (mem_size == 1 || mem_size == 2 || mem_size == 4 || mem_size == 8);
}

static arm64_asm_operand_t *convert_operand_to_free_reg(closure_t *c, lir_op_t *op, slice_t *operations,
                                                        arm64_asm_operand_t *source,
                                                        lir_operand_t *operand,
                                                        uint8_t size) {
    bool is_int = false;
    bool is_uint = false;
    if (operand->assert_type == LIR_OPERAND_REG) {
        reg_t *reg = operand->value;
        is_int = reg->flag & FLAG(LIR_FLAG_ALLOC_INT);
    } else {
        type_t t = lir_operand_type(operand);
        if (is_float(t.map_imm_kind)) {
            // not handle
        } else if (is_signed(t.map_imm_kind)) {
            is_int = true;
        } else {
            is_uint = true; // bool/uint...
        }
    }

    // ldr mem -> the scratch register, return it
    arm64_asm_operand_t *free_reg;
    if (is_int) {
        free_reg = ARM64_REG(arm64_scratch(c, LIR_FLAG_ALLOC_INT, size <= 4 ? DWORD : QWORD));
        if (size == BYTE) {
            slice_push(operations, ARM64_INST(R_LDRSB, free_reg, source));
        } else if (size == WORD) {
            slice_push(operations, ARM64_INST(R_LDRSH, free_reg, source));
        } else {
            slice_push(operations, ARM64_INST(R_LDR, free_reg, source));
        }
    } else if (is_uint) {
        free_reg = ARM64_REG(arm64_scratch(c, LIR_FLAG_ALLOC_INT, size <= 4 ? DWORD : QWORD));
        if (size == BYTE) {
            slice_push(operations, ARM64_INST(R_LDRB, free_reg, source));
        } else if (size == WORD) {
            slice_push(operations, ARM64_INST(R_LDRH, free_reg, source));
        } else {
            slice_push(operations, ARM64_INST(R_LDR, free_reg, source)); // ldr 可以根据寄存器选择 32 还是 64bit
        }
    } else {
        free_reg = ARM64_REG(arm64_scratch(c, LIR_FLAG_ALLOC_FLOAT, size == 4 ? DWORD : QWORD));
        slice_push(operations, ARM64_INST(R_LDR, free_reg, source));
    }

    free_reg->size = size;
    return free_reg;
}

/**
 * lir_operand 中不能直接转换为 asm_operand 的参数
 * type_string/lir_operand_memory
 * @param operand
 * @param asm_operand
 * @return
 */
static arm64_asm_operand_t *
lir_operand_trans_arm64(closure_t *c, lir_op_t *op, lir_operand_t *operand, slice_t *operations) {
    arm64_asm_operand_t *result = NULL;
    if (operand->assert_type == LIR_OPERAND_REG) {
        reg_t *reg = operand->value;

        // register 31 is sp only as a base, as the first operand of add/sub and in a move between registers,
        // an asm body that reads sp anywhere else gets it through the scratch register
        bool sp_value = c->fndef->is_asm && reg->index == sp->index && (reg->flag & FLAG(LIR_FLAG_ALLOC_INT)) &&
                        operand->pos != LIR_FLAG_OUTPUT;
        bool add_sub = op->code == LIR_OPCODE_ADD || op->code == LIR_OPCODE_SUB;
        bool sp_encodable = (add_sub && operand->pos == LIR_FLAG_FIRST) ||
                            (op->code == LIR_OPCODE_MOVE && op->output->assert_type == LIR_OPERAND_REG);
        if (sp_value && !sp_encodable) {
            reg_t *tmp = arm64_scratch(c, LIR_FLAG_ALLOC_INT, QWORD);
            slice_push(operations, ARM64_INST(R_ADD, ARM64_REG(tmp), ARM64_REG(sp), ARM64_IMM(0)));
            return ARM64_REG(tmp);
        }

        result = ARM64_REG(reg);
        result->size = reg->size;
        return result;
    }

    uint32_t mem_size = 0;

    if (operand->assert_type == LIR_OPERAND_STACK) {
        lir_stack_t *stack = operand->value;
        mem_size = stack->size;

        int64_t sp_offset = c->stack_offset - (-stack->slot);
        result = ARM64_INDIRECT(sp, sp_offset, 0, mem_size); // 0 表示非 pre/post index

        // ARM64 使用 [fp, #offset] 形式访问栈
        //        result = ARM64_INDIRECT(fp, stack->slot, 0, mem_size); // 0 表示非 pre/post index
    } else if (operand->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
        lir_indirect_addr_t *indirect = operand->value;
        lir_operand_t *base = indirect->base;
        assert(base);
        mem_size = type_kind_sizeof(indirect->type.map_imm_kind);

        // 处理栈基址
        if (base->assert_type == LIR_OPERAND_STACK) {
            assert(op->code == LIR_OPCODE_LEA);
            lir_stack_t *stack = base->value;
            stack->slot += indirect->offset;
            result = ARM64_INDIRECT(fp, stack->slot, 0, stack->size);
        }

        assert(base->assert_type == LIR_OPERAND_REG);

        reg_t *reg = base->value;
        result = ARM64_INDIRECT(reg, indirect->offset, 0, mem_size);

        // a load or store of 1, 2, 4, 8 or 16 bytes takes [base, index, lsl #k] itself, the scale 1 or the size. The
        // scale is 8 at most, so a vector takes it for the scale 1 only
        bool access = op->code == LIR_OPCODE_MOVE || op->code == LIR_OPCODE_VLOAD || op->code == LIR_OPCODE_VSTORE ||
                      lir_op_extend_load(op);
        if (indirect->index && indirect->offset == 0 && access &&
            (mem_size == 1 || mem_size == 2 || mem_size == 4 || mem_size == 8 || mem_size == OWORD) &&
            (indirect->scale == 1 || indirect->scale == mem_size)) {
            assert(indirect->index->assert_type == LIR_OPERAND_REG);
            reg_t *index_reg = reg_select(((reg_t *) indirect->index->value)->index, TYPE_UINT64);
            int64_t shift = indirect->scale == 1 ? 0 : (mem_size == 2 ? 1 : (mem_size == 4 ? 2 : 3));
            return ARM64_REG_OFFSET(reg, index_reg, shift, 3, mem_size);
        }

        // [base + index * scale + disp]: one add gives base + index * scale, in the scratch register or in the output
        // of a LEA
        if (indirect->index) {
            assert(indirect->index->assert_type == LIR_OPERAND_REG);
            reg_t *index_reg = reg_select(((reg_t *) indirect->index->value)->index, TYPE_UINT64);
            int64_t shift = indirect->scale == 2 ? 1 : (indirect->scale == 4 ? 2 : (indirect->scale == 8 ? 3 : 0));
            int64_t disp = indirect->offset;
            bool is_lea = op->code == LIR_OPCODE_LEA;
            reg_t *sum = is_lea ? op->output->value : arm64_scratch(c, LIR_FLAG_ALLOC_INT, QWORD);
            if (!arm64_imm_fits(disp)) {
                // a displacement that does not fit an add takes the scratch register itself, so it goes in first and
                // the shifted index is added last
                reg_t *tmp = is_lea ? arm64_scratch(c, LIR_FLAG_ALLOC_INT, QWORD) : sum;
                arm64_mov_imm(op, operations, ARM64_REG(tmp), disp);
                slice_push(operations, ARM64_INST(R_ADD, ARM64_REG(tmp), ARM64_REG(reg), ARM64_REG(tmp)));
                reg = tmp;
                disp = 0;
            }
            // 8 is lsl of the shifted form. sp is no register of that form, 3 is lsl of the extended form
            int64_t option = reg->index == sp->index ? 3 : 8;
            slice_push(operations, ARM64_INST(R_ADD, ARM64_REG(sum), ARM64_REG(reg), ARM64_REG(index_reg),
                                              ARM64_EXTEND(option, shift)));
            result = ARM64_INDIRECT(sum, disp, 0, mem_size);
        }
    }

    // indirect 有符号偏移范围 [-256, 255], 超出范围时 the scratch register takes the address (此处转换不需要考虑 float 类型)
    //
    // Two accesses reach further without it: a load or store takes an unsigned offset up to 4095 units of its own
    // size (ldr w: a multiple of 4 up to 16380; a CLV is such a store of the zero register), and a LEA only adds the
    // offset, which its own native does with an immediate (or a scratch register): the translation here would be a
    // dead add. A frame slot is such a load or store too: its unit is taken as 4 at most, a register narrower than
    // the slot scales the offset by its own size
    bool is_stack = operand->assert_type == LIR_OPERAND_STACK;
    bool no_index = operand->assert_type != LIR_OPERAND_INDIRECT_ADDR || !((lir_indirect_addr_t *) operand->value)->index;
    bool scaled = no_index && arm64_scaled_reach(op, operand, is_stack, mem_size);
    int64_t unit = is_stack && mem_size > 4 ? 4 : mem_size;
    bool arm64_offset_in_reach = false;
    if (result && result->type == ARM64_ASM_OPERAND_INDIRECT &&
        (is_stack || operand->assert_type == LIR_OPERAND_INDIRECT_ADDR)) {
        // arm64_native_lea adds the offset to the base itself (x29 and the slot for a frame slot)
        arm64_offset_in_reach = op->code == LIR_OPCODE_LEA ||
                                (scaled && arm64_unsigned_reach(result->indirect.offset, mem_size, unit));
    }
    if (result && result->type == ARM64_ASM_OPERAND_INDIRECT && !arm64_offset_in_reach && (
            result->indirect.offset < -256 || result->indirect.offset > 255)) {
        reg_t *tmp = arm64_scratch(c, LIR_FLAG_ALLOC_INT, QWORD);
        // an offset below 16M: one add of its upper bits (an immediate shifted by 12) and the access reaches the
        // low 12 bits, when they are in its reach as above, instead of a mov of the offset and an add
        int64_t offset = result->indirect.offset;
        int64_t low = offset & 0xfff;
        if (op->code != LIR_OPCODE_LEA && offset > 4095 && offset < (1 << 24) &&
            (low <= 255 || (scaled && arm64_unsigned_reach(low, mem_size, unit)))) {
            slice_push(operations, ARM64_INST(R_ADD, ARM64_REG(tmp), ARM64_REG(result->indirect.reg),
                                              ARM64_IMM(offset - low)));
            result->indirect.offset = low;
        } else {
            arm64_asm_operand_t *offset_operand = arm64_imm_through(op, operations, offset, tmp);
            slice_push(operations, ARM64_INST(R_ADD, ARM64_REG(tmp), ARM64_REG(result->indirect.reg), offset_operand));
            result->indirect.offset = 0;
        }
        result->indirect.reg = tmp;
    }

    // 只有 MOVE(str/ldr) 指令可以操作内存地址
    if (operand->pos == LIR_FLAG_SECOND && lir_is_mem(operand) && op->code != LIR_OPCODE_MOVE) {
        return convert_operand_to_free_reg(c, op, operations, result, operand, mem_size);
    }

    if (result) {
        return result;
    }

    if (operand->assert_type == LIR_OPERAND_IMM) {
        lir_imm_t *v = operand->value;
        assert(v->kind != TYPE_RAW_STRING);

        // 根据不同类型返回立即数
        if (v->kind == TYPE_INT || v->kind == TYPE_UINT ||
            v->kind == TYPE_INT64 || v->kind == TYPE_UINT64 ||
            v->kind == TYPE_ANYPTR || is_float(v->kind)) {
            result = ARM64_IMM(v->uint_value);
        } else if (v->kind == TYPE_INT8 || v->kind == TYPE_UINT8 ||
                   v->kind == TYPE_INT16 || v->kind == TYPE_UINT16 ||
                   v->kind == TYPE_INT32 || v->kind == TYPE_UINT32) {
            result = ARM64_IMM(v->uint_value);
        } else if (v->kind == TYPE_FLOAT32 || v->kind == TYPE_FLOAT ||
                   v->kind == TYPE_FLOAT64) {
            result = ARM64_IMM(*(uint64_t *) &v->f64_value);
        } else if (v->kind == TYPE_BOOL) {
            result = ARM64_IMM(v->bool_value);
        }

        assertf(result, "unsupported immediate type");

        result->size = type_kind_sizeof(v->kind);

        // 三元运算符的 second 如果是 imm，imm 有数字大小限制不能超过 4095, 超过时 it goes through the scratch register
        // a negative immediate below -4095 does not fit either, add and sub take its magnitude and flip the opcode
        // the lower left and, orr and eor only the immediates they take
        if (operand->pos == LIR_FLAG_SECOND && lir_op_ternary(op) && !lir_code_logical(op->code) &&
            (result->immediate > 4095 || result->immediate < -4095)) {
            arm64_asm_operand_t *free_reg = ARM64_REG(arm64_scratch(c, LIR_FLAG_ALLOC_INT, result->size <= 4 ? DWORD : QWORD));
            arm64_mov_imm(op, operations, free_reg, result->immediate);
            result = free_reg;
        }


        return result;
    }

    if (operand->assert_type == LIR_OPERAND_SYMBOL_VAR) {
        // sym value 特殊处理，拆解成 adrp + add 定位具体的符号位置

        lir_symbol_var_t *v = operand->value;
        result = ARM64_SYM(v->ident, v->is_local, 0, 0);
        result->size = v->t.storage_size;;
        return result;
    }

    if (operand->assert_type == LIR_OPERAND_SYMBOL_LABEL) {
        lir_symbol_label_t *v = operand->value;
        return ARM64_SYM(v->ident, v->is_local, 0, 0);
    }

    assert(false && "unsupported operand type");
    return NULL;
}

static slice_t *arm64_native_trunc(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    assert(op->output->assert_type == LIR_OPERAND_REG || op->first->assert_type == LIR_OPERAND_REG);

    arm64_asm_operand_t *source = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    int64_t source_size = op->first->size;
    int64_t result_size = op->output->size;

    assert(source_size > result_size); // 确保是截断操作
    assert(result_size > 0);
    arm64_asm_operand_t *w_result = ARM64_REG(reg_select(result->reg.index, TYPE_INT32));
    arm64_asm_operand_t *w_source = ARM64_REG(reg_select(source->reg.index, TYPE_INT32));

    // the bits above the width of the result go, a narrow result is extended from its own width
    bool sign = is_signed(lir_operand_type(op->output).map_imm_kind);
    arm64_asm_raw_opcode_t code = R_MOV;
    if (result_size == BYTE) {
        code = sign ? R_SXTB : R_UXTB;
    } else if (result_size == WORD) {
        code = sign ? R_SXTH : R_UXTH;
    }
    slice_push(operations, ARM64_INST(code, w_result, w_source));

    return operations;
}


static slice_t *arm64_native_sext(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    assert(op->output->assert_type == LIR_OPERAND_REG || op->first->assert_type == LIR_OPERAND_REG);

    arm64_asm_operand_t *source = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    int64_t result_size = op->output->size;
    bool load = lir_op_extend_load(op);
    int64_t source_size = load ? source->size : op->first->size;

    // the width of the source decides, the bits above it may hold anything
    if (source_size == BYTE) {
        slice_push(operations, ARM64_INST(load ? R_LDRSB : R_SXTB, result, source));
    } else if (source_size == WORD) {
        slice_push(operations, ARM64_INST(load ? R_LDRSH : R_SXTH, result, source));
    } else if (source_size == DWORD && result_size == QWORD) {
        slice_push(operations, ARM64_INST(load ? R_LDRSW : R_SXTW, result, source));
    } else {
        slice_push(operations, ARM64_INST(R_MOV, result, source));
    }
    // the sign lies above the width of a narrow unsigned result
    if (result_size < DWORD && is_unsigned(lir_operand_type(op->output).map_imm_kind)) {
        arm64_extend_narrow(op, operations, result);
    }

    return operations;
}

static slice_t *arm64_native_uext(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    assert(op->output->assert_type == LIR_OPERAND_REG || op->first->assert_type == LIR_OPERAND_REG);

    arm64_asm_operand_t *source = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    int64_t result_size = op->output->size;
    bool load = lir_op_extend_load(op);
    int64_t source_size = load ? source->size : op->first->size;

    // the width of the source decides, the bits above it may hold anything
    if (load) {
        // a load into a w register clears the bits above
        arm64_asm_raw_opcode_t code = source_size == BYTE ? R_LDRB : (source_size == WORD ? R_LDRH : R_LDR);
        slice_push(operations, ARM64_INST(code, ARM64_REG(reg_select(result->reg.index, TYPE_UINT32)), source));
    } else if (source_size == BYTE) {
        slice_push(operations, ARM64_INST(R_UXTB, result, source));
    } else if (source_size == WORD) {
        slice_push(operations, ARM64_INST(R_UXTH, result, source));
    } else if (source_size == DWORD && result_size == QWORD) {
        slice_push(operations, ARM64_INST(R_UXTW, result, source));
    } else {
        slice_push(operations, ARM64_INST(R_MOV, result, source));
    }

    return operations;
}

static slice_t *arm64_native_ftrunc(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    arm64_asm_operand_t *source = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    // double 转 float: fcvt s0, d0
    slice_push(operations, ARM64_INST(R_FCVT, result, source));

    return operations;
}

static slice_t *arm64_native_fext(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    arm64_asm_operand_t *source = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    // float 转 double: fcvt d0, s0
    slice_push(operations, ARM64_INST(R_FCVT, result, source));

    return operations;
}

static slice_t *arm64_native_ftosi(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    arm64_asm_operand_t *source = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    // 浮点数转有符号整数: fcvtzs w0, s0 或 fcvtzs x0, d0
    slice_push(operations, ARM64_INST(R_FCVTZS, result, source));

    return operations;
}

static slice_t *arm64_native_ftoui(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    arm64_asm_operand_t *first = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *output = lir_operand_trans_arm64(c, op, op->output, operations);
    int first_size = first->size;
    int output_size = output->size;

    if (output_size < DWORD) {
        arm64_asm_operand_t *new_output = ARM64_REG(reg_select(output->reg.index, TYPE_UINT32));
        slice_push(operations, ARM64_INST(R_UXTH, new_output, output));
        output = new_output;
    } else if (output_size == DWORD) {
        arm64_asm_operand_t *new_output = ARM64_REG(reg_select(output->reg.index, TYPE_UINT64));
        slice_push(operations, ARM64_INST(R_UXTW, new_output, output));
        output = new_output;
    }

    if (output_size == QWORD) {
        slice_push(operations, ARM64_INST(R_FCVTZU, output, first));
    } else {
        slice_push(operations, ARM64_INST(R_FCVTZS, output, first));
    }

    return operations;
}

static slice_t *arm64_native_sitof(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    arm64_asm_operand_t *source = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    // 有符号整数转浮点数: scvtf s0, w0 或 scvtf d0, x0
    slice_push(operations, ARM64_INST(R_SCVTF, result, source));

    return operations;
}

static slice_t *arm64_native_uitof(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    arm64_asm_operand_t *first = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *output = lir_operand_trans_arm64(c, op, op->output, operations);

    // 无符号整数转浮点数: ucvtf s0, w0 或 ucvtf d0, x0
    slice_push(operations, ARM64_INST(R_UCVTF, output, first));

    return operations;
}


/**
 * BITCAST: fmov between the register files, a plain move inside one
 */
static slice_t *arm64_native_bitcast(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    arm64_asm_operand_t *source = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);
    bool from_int = arm64_is_integer_operand(op->first);
    bool to_int = arm64_is_integer_operand(op->output);
    slice_push(operations, ARM64_INST(from_int && to_int ? R_MOV : R_FMOV, result, source));
    return operations;
}

// the lane width the encoder needs for a vector register
static arm64_asm_operand_t *arm64_vector_operand(arm64_asm_operand_t *operand, type_kind kind) {
    operand->lane = type_kind_sizeof(vector_lane_kind(kind));
    return operand;
}

/**
 * mov vd.16b, vn.16b, or ldr/str qt for memory. lir_operand_trans_arm64 keeps the offset of a memory
 * operand in -256..255 or moves the address to the scratch register
 */
static slice_t *arm64_native_vector_mov(closure_t *c, lir_op_t *op, slice_t *operations) {
    arm64_asm_operand_t *source = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    if (op->first->assert_type == LIR_OPERAND_REG && op->output->assert_type == LIR_OPERAND_REG) {
        slice_push(operations, ARM64_INST(R_MOV, result, source));
    } else if (op->output->assert_type == LIR_OPERAND_REG) {
        slice_push(operations, ARM64_INST(R_LDR, result, source));
    } else {
        slice_push(operations, ARM64_INST(R_STR, source, result));
    }
    return operations;
}

/**
 * The lane wise ops of NEON on the whole 128 bits, the lanes come from the type of the output
 */
static slice_t *arm64_native_vector(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    arm64_asm_operand_t *first = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *second = lir_operand_trans_arm64(c, op, op->second, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    type_kind kind = lir_operand_type(op->output).kind;
    bool fp = is_float(vector_lane_kind(kind));
    arm64_asm_raw_opcode_t code;
    switch (op->code) {
        case LIR_OPCODE_VADD:
            code = fp ? R_FADD : R_ADD;
            break;
        case LIR_OPCODE_VSUB:
            code = fp ? R_FSUB : R_SUB;
            break;
        case LIR_OPCODE_VMUL:
            code = fp ? R_FMUL : R_MUL;
            break;
        case LIR_OPCODE_VDIV:
            code = R_FDIV;
            break;
        case LIR_OPCODE_VAND:
            code = R_AND;
            break;
        case LIR_OPCODE_VOR:
            code = R_ORR;
            break;
        default:
            assert(op->code == LIR_OPCODE_VXOR);
            code = R_EOR;
            break;
    }

    slice_push(operations, ARM64_INST(code, arm64_vector_operand(result, kind), first, second));
    return operations;
}

/**
 * op->result must reg
 * @param c
 * @param op
 * @param count
 * @return
 */
static slice_t *arm64_native_mov(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    // a vector, also VLD and VST
    if (lir_operand_vector_reg(op->first) || lir_operand_vector_reg(op->output)) {
        return arm64_native_vector_mov(c, op, operations);
    }

    // a float constant reloads from its symbol: the scratch register takes the address
    if (op->first->assert_type == LIR_OPERAND_SYMBOL_VAR) {
        lir_symbol_var_t *sym = op->first->value;
        if (sym->is_local && op->output->assert_type == LIR_OPERAND_REG && !arm64_is_integer_operand(op->output)) {
            // adrp scratch, sym; ldr d, [scratch, :lo12:sym]
            reg_t *scratch = arm64_scratch(c, LIR_FLAG_ALLOC_INT, QWORD);
            arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);
            slice_push(operations, ARM64_INST(R_ADRP, ARM64_REG(scratch), ARM64_SYM(sym->ident, true, 0, 0)));
            slice_push(operations, ARM64_INST(R_LDR, result,
                                              ARM64_INDIRECT_SYM(scratch, sym->ident, ASM_ARM64_RELOC_LO12, result->size)));
            return operations;
        }
        lir_operand_t *addr = lir_reg_operand(scratch_reg(c, LIR_FLAG_ALLOC_INT, 0)->index, type_kind_new(TYPE_ANYPTR));
        slice_concat(operations, arm64_native_lea(c, lir_op_lea(addr, op->first)));
        lir_operand_t *src = indirect_addr_operand(c->module, lir_operand_type(op->first), addr, 0);
        slice_concat(operations, arm64_native_mov(c, lir_op_move(op->output, src)));
        return operations;
    }

    // 必须存在一个寄存器操作数, reg 可能是浮点型
    // mov REG(first) -> REG(output)
    // mov REG -> MEM
    // mov IMM -> REG
    // mov MEM(stack/indirect_addr/symbol_var) -> REG

    assert(op->output->assert_type == LIR_OPERAND_REG || op->first->assert_type == LIR_OPERAND_REG);

    arm64_asm_operand_t *source = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    // 检查源操作数类型
    if (op->first->assert_type == LIR_OPERAND_REG) {
        if (arm64_is_integer_operand(op->first)) {
            if (op->output->assert_type == LIR_OPERAND_REG) {
                // REG -> REG. Widths differ when the move is a zero extension a load already did (see
                // peephole_loaded_uext): mov moves the 32 bits, writing a w register clears the bits above
                if (result->size != source->size) {
                    result = ARM64_REG(reg_select(result->reg.index, TYPE_UINT32));
                    source = ARM64_REG(reg_select(source->reg.index, TYPE_UINT32));
                }
                slice_push(operations, ARM64_INST(R_MOV, result, source));
            } else {
                // REG -> MEM
                if (result->size == BYTE) {
                    assert(source->type == ARM64_ASM_OPERAND_REG && source->size == DWORD);
                    slice_push(operations, ARM64_INST(R_STRB, source, result));
                } else if (result->size == WORD) {
                    assert(source->type == ARM64_ASM_OPERAND_REG && source->size == DWORD);
                    slice_push(operations, ARM64_INST(R_STRH, source, result));
                } else {
                    slice_push(operations, ARM64_INST(R_STR, source, result));
                }
            }
        } else {
            if (op->output->assert_type == LIR_OPERAND_REG) {
                // FREG -> FREG
                slice_push(operations, ARM64_INST(R_FMOV, result, source));
            } else {
                // FREG -> MEM
                slice_push(operations, ARM64_INST(R_STR, source, result));
            }
        }
    } else if (op->first->assert_type == LIR_OPERAND_IMM) {
        // move imm -> reg|freg
        lir_imm_t *imm = op->first->value;
        if (is_float(imm->kind)) {
            slice_push(operations, ARM64_INST(R_FMOV, result, source));
        } else {
            assert(is_integer(imm->kind) || imm->kind == TYPE_ANYPTR || imm->kind == TYPE_BOOL);
            int64_t value = imm->int_value;
            arm64_mov_imm(op, operations, result, value);
        }
    } else if (op->first->assert_type == LIR_OPERAND_STACK ||
               op->first->assert_type == LIR_OPERAND_INDIRECT_ADDR ||
               op->first->assert_type == LIR_OPERAND_SYMBOL_VAR) {
        // 内存到寄存器的移动
        // MEM -> REG
        if (source->size == BYTE) {
            // 检查是否为有符号类型
            if (is_signed(lir_operand_type(op->first).map_imm_kind)) {
                slice_push(operations, ARM64_INST(R_LDRSB, result, source)); // 有符号加载
            } else {
                slice_push(operations, ARM64_INST(R_LDRB, result, source)); // 无符号加载
            }
        } else if (source->size == WORD) {
            if (is_signed(lir_operand_type(op->first).map_imm_kind)) {
                slice_push(operations, ARM64_INST(R_LDRSH, result, source)); // 有符号加载
            } else {
                slice_push(operations, ARM64_INST(R_LDRH, result, source)); // 无符号加载
            }
        } else {
            slice_push(operations, ARM64_INST(R_LDR, result, source));
        }
    } else {
        assert(false && "Unsupported operand type for MOV");
    }

    return operations;
}

/**
 * The prologue and the epilogue run where only arguments or results are live, x9 holds neither of them, so the frame
 * code takes it for an offset beyond the reach of an immediate
 */
#define ARM64_FRAME_TMP x9
// the highest offset of a stp or ldp of two 8 byte registers
#define ARM64_PAIR_REACH 504

// the unwind codes of Windows, https://learn.microsoft.com/cpp/build/arm64-exception-handling#unwind-codes
#define ARM64_UNWIND_SAVE_FPLR(offset) (0x40 | (offset) / 8) // stp x29, x30, [sp, #offset]
#define ARM64_UNWIND_SAVE_FPLR_X 0x81 // stp x29, x30, [sp, #-16]!
#define ARM64_UNWIND_SET_FP 0xe1 // mov x29, sp
#define ARM64_UNWIND_ADD_FP(offset) (0xe200 | (offset) / 8) // add x29, sp, #offset
#define ARM64_UNWIND_NOP 0xe3
#define ARM64_UNWIND_END 0xe4

// sp moves by size
static uint32_t arm64_unwind_alloc(int64_t size) {
    int64_t units = size / 16;
    return units < 0x20 ? units : units < 0x800 ? 0xc000 | units
                                                : 0xe0000000 | units;
}

// reg, or the pair reg and the register after it, at [sp, #offset]
static uint32_t arm64_unwind_save(reg_t *reg, bool pair, int64_t offset) {
    bool is_float = reg->flag & FLAG(LIR_FLAG_ALLOC_FLOAT);
    uint32_t code = is_float ? (pair ? 0xd800 : 0xdc00) : (pair ? 0xc800 : 0xd000);
    return code | (reg->index - (is_float ? 8 : 19)) << 6 | offset / 8;
}

// an instruction of the prologue with its unwind code, arm64_native_return makes those of the epilogue
static arm64_asm_inst_t *arm64_frame_inst(arm64_asm_inst_t *inst, uint32_t unwind) {
    if (BUILD_OS == OS_WINDOWS) {
        inst->unwind = unwind;
    }
    return inst;
}

/**
 * Moves sp by size: down with R_SUB, up with R_ADD
 */
static void arm64_frame_move(lir_op_t *op, slice_t *operations, arm64_asm_raw_opcode_t code, int64_t size,
                             bool probe) {
    int start = operations->count;
    if (probe) {
        // __chkstk takes the size in units of 16 bytes in x15 and keeps every register but x16 and x17
        arm64_mov_imm(op, operations, ARM64_REG(x15), size / 16);
        slice_push(operations, ARM64_INST(R_BL, ARM64_SYM("__chkstk", false, 0, 0)));
        // 3 is lsl of the extended form, the one that takes sp
        slice_push(operations, ARM64_INST(R_SUB, ARM64_REG(sp), ARM64_REG(sp), ARM64_REG(x15), ARM64_EXTEND(3, 4)));
    } else {
        arm64_asm_operand_t *amount = arm64_imm_through(op, operations, size, ARM64_FRAME_TMP);
        slice_push(operations, ARM64_INST(code, ARM64_REG(sp), ARM64_REG(sp), amount));
    }
    for (int i = start; i < operations->count; ++i) {
        arm64_frame_inst(operations->take[i],
                         i == operations->count - 1 ? arm64_unwind_alloc(size) : ARM64_UNWIND_NOP);
    }
}

// Windows grows the stack a page at a time, so __chkstk touches the pages of a large frame first
static bool arm64_frame_probed(int64_t size) {
    return BUILD_OS == OS_WINDOWS && size >= 4096;
}

/**
 * The outgoing stack arguments, below the callee-saved registers, that sp moves past in an instruction of its own. An
 * unwind code of Windows holds the slot of a register up to ARM64_PAIR_REACH above sp, however many arguments there are
 */
static int64_t arm64_split_outgoing(closure_t *c, int64_t frame_size) {
    return BUILD_OS == OS_WINDOWS && frame_size > ARM64_PAIR_REACH ? c->call_stack_max_offset : 0;
}

/**
 * The slot of the i-th callee-saved register: above the outgoing stack arguments at sp, which a call
 * would overwrite, and below the locals
 */
static int64_t arm64_callee_saved_offset(closure_t *c, int i, int64_t outgoing) {
    return outgoing + (c->callee_saved->count - 1 - i) * QWORD;
}

static arm64_asm_operand_t *arm64_callee_saved_slot(lir_op_t *op, slice_t *operations, int64_t offset) {
    if (offset <= ARM64_PAIR_REACH) {
        return ARM64_INDIRECT(sp, offset, 0, QWORD);
    }

    arm64_asm_operand_t *offset_operand = arm64_imm_through(op, operations, offset, ARM64_FRAME_TMP);
    slice_push(operations, ARM64_INST(R_ADD, ARM64_REG(ARM64_FRAME_TMP), ARM64_REG(sp), offset_operand));
    return ARM64_INDIRECT(ARM64_FRAME_TMP, 0, 0, QWORD);
}

/**
 * Stores (STR/STP) or loads (LDR/LDP) the callee-saved registers. Register i+1 has the slot below register i, so two
 * neighbours of a kind within the reach of an stp offset go in one instruction
 */
static void arm64_callee_saved_move(closure_t *c, lir_op_t *op, slice_t *operations, bool store, int64_t outgoing) {
    slice_t *saved = c->callee_saved;
    for (int i = 0; i < saved->count;) {
        reg_t *reg = saved->take[i];
        if (i + 1 < saved->count) {
            reg_t *next = saved->take[i + 1];
            bool same_kind = (reg->flag & FLAG(LIR_FLAG_ALLOC_FLOAT)) == (next->flag & FLAG(LIR_FLAG_ALLOC_FLOAT));
            // an unwind code takes a pair of consecutive registers
            bool pairs = same_kind && (BUILD_OS != OS_WINDOWS || next->index + 1 == reg->index);
            int64_t low = arm64_callee_saved_offset(c, i + 1, outgoing);
            if (pairs && low <= ARM64_PAIR_REACH) {
                arm64_asm_inst_t *inst = ARM64_INST(store ? R_STP : R_LDP, ARM64_REG(next), ARM64_REG(reg),
                                                    ARM64_INDIRECT(sp, low, 0, OWORD));
                slice_push(operations, arm64_frame_inst(inst, arm64_unwind_save(next, true, low)));
                i += 2;
                continue;
            }
        }

        int64_t offset = arm64_callee_saved_offset(c, i, outgoing);
        arm64_asm_operand_t *slot = arm64_callee_saved_slot(op, operations, offset);
        arm64_asm_inst_t *inst = ARM64_INST(store ? R_STR : R_LDR, ARM64_REG(reg), slot);
        slice_push(operations, arm64_frame_inst(inst, arm64_unwind_save(reg, false, offset)));
        i += 1;
    }
}

/**
 * 核心问题是: 在结构体作为返回值时，当外部调用将函数的返回地址作为参数 rdi 传递给函数时，
 * 根据 ABI 规定，函数操作的第一步就是对 rdi 入栈，但是当 native return 时,我并不知道 rdi 被存储在了栈的什么位置？
 * 但是实际上是能够知道的，包括初始化时 sub rbp,n 的 n 也是可以在寄存器分配阶段就确定下来的。
 * n 的信息作为 closure_t 的属性存储在 closure_t 中，如何将相关信息传递给 native ?, 参数 1 改成 closure_t?
 * 在结构体中 temp_var 存储的是结构体的起始地址。不能直接 return 起始地址，大数据会随着函数栈帧消亡。 而是将结构体作为整个值传递。
 * 既然已经知道了结构体的起始位置，以及隐藏参数的所在栈帧。 就可以直接进行结构体返回值的构建。
 * @param c
 * @param ast
 * @return
 */
static slice_t *arm64_native_return(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    // #naked asm and a frameless leaf have no frame to take down
    if (c->fndef->is_naked || c->frameless) {
        // JMP f goes there instead
        slice_push(operations, op->output ? ARM64_INST(R_B, lir_operand_trans_arm64(c, op, op->output, operations))
                                          : ARM64_INST(R_RET));
        return operations;
    }

    // 恢复 callee-saved 寄存器
    int64_t outgoing = arm64_split_outgoing(c, c->stack_offset);
    if (outgoing) {
        arm64_frame_move(op, operations, R_ADD, outgoing, false);
    }
    arm64_callee_saved_move(c, op, operations, false, c->call_stack_max_offset - outgoing);

    // 恢复 fp(x29) 和 lr(x30)
    if (c->stack_offset > ARM64_PAIR_REACH) {
        // fp points at the two saved registers: ldp x29, x30, [sp], #16, whatever the size of the frame
        slice_push(operations, arm64_frame_inst(ARM64_INST(R_ADD, ARM64_REG(sp), ARM64_REG(fp), ARM64_IMM(0)),
                                                ARM64_UNWIND_SET_FP));
        slice_push(operations, arm64_frame_inst(ARM64_INST(R_LDP, ARM64_REG(fp), ARM64_REG(lr),
                                                           ARM64_INDIRECT(sp, 16, 2, OWORD)),
                                                ARM64_UNWIND_SAVE_FPLR_X));
    } else {
        slice_push(operations, arm64_frame_inst(ARM64_INST(R_LDP, ARM64_REG(fp), ARM64_REG(lr),
                                                           ARM64_INDIRECT(sp, c->stack_offset, 0, OWORD)),
                                                ARM64_UNWIND_SAVE_FPLR(c->stack_offset)));
        arm64_frame_move(op, operations, R_ADD, c->stack_offset + 16, false);
    }

    // 返回
    slice_push(operations, arm64_frame_inst(ARM64_INST(R_RET), ARM64_UNWIND_END));
    SLICE_FOR(operations) {
        ((arm64_asm_inst_t *) SLICE_VALUE(operations))->epilogue = true;
    }
    return operations;
}

static slice_t *arm64_native_nop(closure_t *c, lir_op_t *op) {
    return slice_new();
}

static slice_t *arm64_native_asm_nop(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    slice_push(operations, ARM64_INST(R_NOP));
    return operations;
}

// the assembler runs the inst once the layout is known, see macro_encode
static slice_t *arm64_native_raw_asm(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    arm64_asm_inst_t *inst = ARM64_INST(R_RAW);
    inst->raw = op;
    slice_push(operations, inst);
    return operations;
}

static slice_t *arm64_native_push(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    arm64_asm_operand_t *value = lir_operand_trans_arm64(c, op, op->first, operations);

    // 先减少 SP
    slice_push(operations, ARM64_INST(R_SUB, ARM64_REG(sp), ARM64_REG(sp), ARM64_IMM(value->size)));

    // 将值存储到栈上
    assert(value->size >= 4);
    slice_push(operations, ARM64_INST(R_STR, value, ARM64_INDIRECT(sp, 0, 0, value->size)));
    return operations;
}

static slice_t *arm64_native_bal(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    if (need_eliminate_bal_fn_end(c, op)) {
        return operations;
    }

    // 获取跳转目标标签
    arm64_asm_operand_t *target = lir_operand_trans_arm64(c, op, op->output, operations);

    // 使用 B 指令进行无条件跳转
    slice_push(operations, ARM64_INST(R_B, target));

    return operations;
}

/**
 * -0x18(%rbp) = indirect addr
 * @param op
 * @param count
 * @return
 */
static slice_t *arm64_native_clv(closure_t *c, lir_op_t *op) {
    lir_operand_t *output = op->output;
    assert(output->assert_type == LIR_OPERAND_REG ||
        output->assert_type == LIR_OPERAND_STACK ||
        output->assert_type == LIR_OPERAND_INDIRECT_ADDR);
    assert(output);

    slice_t *operations = slice_new();
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    // 对于寄存器类型，使用 EOR 指令将寄存器清零
    if (output->assert_type == LIR_OPERAND_REG) {
        if (result->type == ARM64_ASM_OPERAND_REG) {
            slice_push(operations, ARM64_INST(R_EOR, result, result, result));
        } else {
            if (result->size == QWORD) {
                slice_push(operations, ARM64_INST(R_FMOV, result, ARM64_REG(xzr)));
            } else {
                slice_push(operations, ARM64_INST(R_FMOV, result, ARM64_REG(wzr)));
            }
        }
        return operations;
    }

    if (result->type == ARM64_ASM_OPERAND_INDIRECT) {
        uint8_t size = result->size;
        assertf(size <= QWORD, "only can clv size <= %d, actual=%d", QWORD, size);

        if (size == BYTE) {
            slice_push(operations, ARM64_INST(R_STRB, ARM64_REG(wzr), result));
        } else if (size == WORD) {
            slice_push(operations, ARM64_INST(R_STRH, ARM64_REG(wzr), result));
        } else if (size == DWORD) {
            slice_push(operations, ARM64_INST(R_STR, ARM64_REG(wzr), result));
        } else {
            slice_push(operations, ARM64_INST(R_STR, ARM64_REG(xzr), result));
        }

        return operations;
    }

    assert(false);
    return operations;
}


static slice_t *arm64_native_clr(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    // movi vd.2d, #0
    if (lir_operand_vector_reg(op->output)) {
        arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);
        slice_push(operations, ARM64_INST(R_MOVI, result, ARM64_IMM(0)));
        return operations;
    }

    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);
    if (result->type == ARM64_ASM_OPERAND_REG) {
        slice_push(operations, ARM64_INST(R_EOR, result, result, result));
    } else {
        if (result->size == QWORD) {
            slice_push(operations, ARM64_INST(R_FMOV, result, ARM64_REG(xzr)));
        } else {
            slice_push(operations, ARM64_INST(R_FMOV, result, ARM64_REG(wzr)));
        }
    }
    return operations;
}


static slice_t *arm64_native_div(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    // 参数转换
    arm64_asm_operand_t *dividend = lir_operand_trans_arm64(c, op, op->first, operations); // 被除数
    arm64_asm_operand_t *divisor = lir_operand_trans_arm64(c, op, op->second, operations); // 除数
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations); // 结果

    // 判断是否为整数除法
    if (arm64_is_integer_operand(op->first)) {
        if (op->code == LIR_OPCODE_SDIV) {
            // 使用 SDIV 指令进行有符号整数除法
            slice_push(operations, ARM64_INST(R_SDIV, result, dividend, divisor));
        } else {
            slice_push(operations, ARM64_INST(R_UDIV, result, dividend, divisor));
        }
    } else {
        // 使用 FDIV 指令进行浮点数除法
        slice_push(operations, ARM64_INST(R_FDIV, result, dividend, divisor));
    }

    return operations;
}


static slice_t *arm64_native_mul(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    // 参数转换
    arm64_asm_operand_t *first = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *second = lir_operand_trans_arm64(c, op, op->second, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    // 判断是否为整数乘法
    if (arm64_is_integer_operand(op->output)) {
        // 使用 MUL 指令进行整数乘法
        slice_push(operations, ARM64_INST(R_MUL, result, first, second));
        arm64_extend_narrow(op, operations, result);
    } else {
        // 使用 FMUL 指令进行浮点数乘法
        slice_push(operations, ARM64_INST(R_FMUL, result, first, second));
    }

    return operations;
}

static slice_t *arm64_native_mulh(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    arm64_asm_operand_t *first = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *second = lir_operand_trans_arm64(c, op, op->second, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);
    slice_push(operations, ARM64_INST(op->code == LIR_OPCODE_UMULH ? R_UMULH : R_SMULH, result, first, second));
    return operations;
}

static slice_t *arm64_native_rem(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    assert(op->first->assert_type == LIR_OPERAND_REG);
    assert(op->second->assert_type == LIR_OPERAND_REG);
    assert(op->output->assert_type == LIR_OPERAND_REG);

    // 参数转换
    arm64_asm_operand_t *dividend = lir_operand_trans_arm64(c, op, op->first, operations); // 被除数
    arm64_asm_operand_t *divisor = lir_operand_trans_arm64(c, op, op->second, operations); // 除数
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations); // 结果

    // the scratch register takes the quotient
    arm64_asm_operand_t *temp_reg = ARM64_REG(arm64_scratch(c, LIR_FLAG_ALLOC_INT, dividend->size <= 4 ? DWORD : QWORD));
    temp_reg->size = dividend->size;

    // 1. 先做除法得到商: temp_reg = dividend / divisor
    if (op->code == LIR_OPCODE_SREM) {
        slice_push(operations, ARM64_INST(R_SDIV, temp_reg, dividend, divisor));
    } else {
        slice_push(operations, ARM64_INST(R_UDIV, temp_reg, dividend, divisor));
    }

    // 2. 用 MSUB 计算余数: result = dividend - (temp_reg * divisor)
    slice_push(operations, ARM64_INST(R_MSUB, result, temp_reg, divisor, dividend));

    return operations;
}

static slice_t *arm64_native_neg(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    // 参数转换
    arm64_asm_operand_t *source = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    // 判断是否为整数取负
    if (arm64_is_integer_operand(op->first)) {
        arm64_asm_operand_t *zero_reg = ARM64_REG(xzr);
        if (source->size <= 4) {
            zero_reg = ARM64_REG(wzr);
        }

        // 使用 SUB 指令实现整数取负：result = 0 - source
        slice_push(operations, ARM64_INST(R_SUB, result, zero_reg, source));
        arm64_extend_narrow(op, operations, result);
    } else {
        // 使用 FNEG 指令进行浮点数取负
        slice_push(operations, ARM64_INST(R_FNEG, result, source));
    }

    return operations;
}


static slice_t *arm64_native_fmath(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    arm64_asm_operand_t *source = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    int inst = R_FSQRT;
    switch (op->code) {
        case ARM64_OPCODE_FRINTM: inst = R_FRINTM; break;
        case ARM64_OPCODE_FRINTP: inst = R_FRINTP; break;
        case ARM64_OPCODE_FRINTZ: inst = R_FRINTZ; break;
        case ARM64_OPCODE_FRINTA: inst = R_FRINTA; break;
        default: break;
    }
    slice_push(operations, ARM64_INST(inst, result, source));
    return operations;
}

static slice_t *arm64_native_xor(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    assert(op->first->assert_type == LIR_OPERAND_REG);
    assert(op->output->assert_type == LIR_OPERAND_REG);

    // 参数转换
    arm64_asm_operand_t *first = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *second = lir_operand_trans_arm64(c, op, op->second, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    // 使用 EOR 指令实现异或操作
    slice_push(operations, ARM64_INST(R_EOR, result, first, second));

    return operations;
}

static slice_t *arm64_native_or(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    // 参数转换
    arm64_asm_operand_t *first = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *second = lir_operand_trans_arm64(c, op, op->second, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    assert(first->type == ARM64_ASM_OPERAND_REG);
    assert(result->type == ARM64_ASM_OPERAND_REG);

    // 使用 ORR 指令实现或操作
    slice_push(operations, ARM64_INST(R_ORR, result, first, second));

    return operations;
}

static slice_t *arm64_native_and(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    // 参数转换
    arm64_asm_operand_t *first = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *second = lir_operand_trans_arm64(c, op, op->second, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    // 使用 AND 指令实现与操作
    slice_push(operations, ARM64_INST(R_AND, result, first, second));

    return operations;
}

// add, sub, and, orr, eor with the second register shifted by an amount, one instruction
static slice_t *arm64_native_shifted(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    arm64_asm_operand_t *first = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *second = lir_operand_trans_arm64(c, op, op->second, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);
    assert(first->type == ARM64_ASM_OPERAND_REG && second->type == ARM64_ASM_OPERAND_REG);
    arm64_asm_raw_opcode_t code;
    switch (op->code) {
        case ARM64_OPCODE_ADD_SH: code = R_ADD; break;
        case ARM64_OPCODE_SUB_SH: code = R_SUB; break;
        case ARM64_OPCODE_AND_SH: code = R_AND; break;
        case ARM64_OPCODE_ORR_SH: code = R_ORR; break;
        default: code = R_EOR; break;
    }
    // option 8 + kind: the shifted register form, lsl, lsr or asr
    slice_push(operations, ARM64_INST(code, result, first, second, ARM64_EXTEND(8 + op->shift_kind, op->shift_amount)));
    return operations;
}

static slice_t *arm64_native_shift(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    arm64_asm_operand_t *source = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *shift_amount = lir_operand_trans_arm64(c, op, op->second, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    // the registers are of one width, and the shift reads only the low 5 or 6 bits of the amount
    if (shift_amount->type == ARM64_ASM_OPERAND_REG) {
        type_kind width = result->reg.size == QWORD ? TYPE_UINT64 : TYPE_UINT32;
        shift_amount = ARM64_REG(reg_select(shift_amount->reg.index, width));
    } else {
        shift_amount = ARM64_IMM(shift_amount->immediate & (result->reg.size == QWORD ? 63 : 31));
    }

    // 根据 op->code 选择合适的移位指令
    switch (op->code) {
        case LIR_OPCODE_USHL:
            slice_push(operations, ARM64_INST(R_LSL, result, source, shift_amount));
            arm64_extend_narrow(op, operations, result);
            break;
        case LIR_OPCODE_USHR:
            slice_push(operations, ARM64_INST(R_LSR, result, source, shift_amount));
            break;
        case LIR_OPCODE_SSHR:
            slice_push(operations, ARM64_INST(R_ASR, result, source, shift_amount));
            break;
        case ARM64_OPCODE_ROR:
            slice_push(operations, ARM64_INST(R_ROR, result, source, shift_amount));
            break;
        default:
            assert(false && "Unsupported shift operation");
    }

    return operations;
}

static slice_t *arm64_native_not(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    arm64_asm_operand_t *source = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    // 使用 EOR 指令实现 NOT 操作
    slice_push(operations, ARM64_INST(R_MVN, result, source));
    arm64_extend_narrow(op, operations, result);

    return operations;
}

static slice_t *arm64_native_add(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    arm64_asm_operand_t *left = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *right = lir_operand_trans_arm64(c, op, op->second, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    // 使用 ADD 指令进行加法
    if (arm64_is_integer_operand(op->output)) {
        slice_push(operations, ARM64_INST(R_ADD, result, left, right));
        arm64_extend_narrow(op, operations, result);
    } else {
        slice_push(operations, ARM64_INST(R_FADD, result, left, right));
    }

    return operations;
}

static slice_t *arm64_native_sub(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    arm64_asm_operand_t *left = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *right = lir_operand_trans_arm64(c, op, op->second, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    // 使用 SUB 指令进行减法
    if (arm64_is_integer_operand(op->output)) {
        slice_push(operations, ARM64_INST(R_SUB, result, left, right));
        arm64_extend_narrow(op, operations, result);
    } else {
        slice_push(operations, ARM64_INST(R_FSUB, result, left, right));
    }

    return operations;
}


static slice_t *arm64_native_call(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    // 获取函数地址操作数
    arm64_asm_operand_t *func_address = lir_operand_trans_arm64(c, op, op->first, operations);
    assert(func_address->type == ARM64_ASM_OPERAND_REG || func_address->type == ARM64_ASM_OPERAND_SYMBOL);

    // 使用 BL 指令进行函数调用, 需要根据 fn 的类型选择合适的调用指令
    if (func_address->type == ARM64_ASM_OPERAND_REG) {
        slice_push(operations, ARM64_INST(R_BLR, func_address));
    } else {
        slice_push(operations, ARM64_INST(R_BL, func_address));
    }


    return operations;
}


static slice_t *arm64_native_scc(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    assert(op->output->assert_type == LIR_OPERAND_REG);

    // 假设 op->first 和 op->second 是需要比较的操作数
    arm64_asm_operand_t *first = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *second = lir_operand_trans_arm64(c, op, op->second, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    // 进行比较
    arm64_gen_cmp(c, op, operations, second, first, arm64_is_integer_operand(op->first));


    // 根据 op->code 设置条件码
    arm64_asm_cond_type cond;
    switch (op->code) {
        case LIR_OPCODE_SGT:
            cond = ARM64_COND_GT;
            break;
        case LIR_OPCODE_SGE:
            cond = ARM64_COND_GE;
            break;
        case LIR_OPCODE_SLT:
            cond = ARM64_COND_LT;
            break;
        case LIR_OPCODE_USLT:
            cond = ARM64_COND_LO;
            break;
        case LIR_OPCODE_SLE:
            cond = ARM64_COND_LE;
            break;
        case LIR_OPCODE_USLE:
            cond = ARM64_COND_LS;
            break;
        case LIR_OPCODE_USGT:
            cond = ARM64_COND_HI;
            break;
        case LIR_OPCODE_USGE:
            cond = ARM64_COND_HS;
            break;
        case LIR_OPCODE_SEE:
            cond = ARM64_COND_EQ;
            break;
        case LIR_OPCODE_SNE:
            cond = ARM64_COND_NE;
            break;
        default:
            assert(false && "Unsupported SCC operation");
    }

    // 设置条件码
    slice_push(operations, ARM64_INST(R_CSET, result, ARM64_COND(cond)));

    return operations;
}


static slice_t *arm64_native_label(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    lir_symbol_label_t *label_operand = op->output->value;

    // 虚拟指令，接下来的汇编器实现会解析该指令
    slice_push(operations, ARM64_INST(R_LABEL, ARM64_SYM(label_operand->ident, label_operand->is_local, 0, 0)));

    return operations;
}

static slice_t *arm64_native_fn_end(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    if (lir_returns_at_end(c)) {
        operations = arm64_native_return(c, op);
    }

    if (!c->fndef->is_x) {
        // a stub for each safepoint
        for (int i = 0; i < c->safepoint_count; ++i) {
            char *preempt_ident = safepoint_sym_with_fn(c, ".preempt", i);
            slice_push(operations, ARM64_INST(R_LABEL, ARM64_SYM(preempt_ident, true, 0, 0)));
            slice_push(operations, ARM64_INST(R_BL, ARM64_SYM(ASSIST_PREEMPT_YIELD_IDENT, false, 0, 0)));

            char *safepoint_ident = safepoint_sym_with_fn(c, ".sp.end", i);
            slice_push(operations, ARM64_INST(R_B, ARM64_SYM(safepoint_ident, true, 0, 0)));
        }
    }


    return operations;
}


static slice_t *arm64_native_safepoint(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    reg_t *flag = op->output->value;
    slice_push(operations, ARM64_INST(R_LDR, ARM64_REG(flag), ARM64_INDIRECT(x27, 0, 0, QWORD)));

    int sp_index = c->safepoint_count++;
    char *preempt_ident = safepoint_sym_with_fn(c, ".preempt", sp_index);
    slice_push(operations, ARM64_INST(R_CBNZ, ARM64_REG(flag), ARM64_SYM(preempt_ident, true, 0, 0)));

    // 增加一个跳回 label, preempt.end
    char *safepoint_ident = safepoint_sym_with_fn(c, ".sp.end", sp_index);
    slice_push(operations, ARM64_INST(R_LABEL, ARM64_SYM(safepoint_ident, true, 0, 0)));

    return operations;
}

// the integer registers first, then the float ones, each from the highest down, so neighbours pair in stp/ldp
static int arm64_callee_saved_order(const void *a, const void *b) {
    reg_t *left = *(reg_t *const *) a;
    reg_t *right = *(reg_t *const *) b;
    bool left_float = left->flag & FLAG(LIR_FLAG_ALLOC_FLOAT);
    bool right_float = right->flag & FLAG(LIR_FLAG_ALLOC_FLOAT);
    return left_float != right_float ? left_float - right_float : right->index - left->index;
}

static slice_t *arm64_native_fn_begin(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    if (c->fndef->is_naked || c->frameless) {
        return operations;
    }

    int64_t offset = c->stack_offset;
    offset += c->call_stack_max_offset;

    // the returns, natived after fn_begin, read this order
    qsort(c->callee_saved->take, c->callee_saved->count, sizeof(void *), arm64_callee_saved_order);

    // callee-saved 寄存器占用的栈空间
    int64_t callee_saved_size = c->callee_saved->count * QWORD;
    offset += callee_saved_size;

    // 进行最终的对齐, linux arm64 中栈一般都是是按 16byte 对齐的
    offset = align_up(offset, ARM64_STACK_ALIGN_SIZE);

    int64_t outgoing = arm64_split_outgoing(c, offset);
    if (offset > ARM64_PAIR_REACH) {
        // stp x29, x30, [sp, #-16]!; mov x29, sp; sub sp, sp, #offset
        slice_push(operations, arm64_frame_inst(ARM64_INST(R_STP, ARM64_REG(fp), ARM64_REG(lr),
                                                           ARM64_INDIRECT(sp, -16, 1, OWORD)),
                                                ARM64_UNWIND_SAVE_FPLR_X));
        slice_push(operations, arm64_frame_inst(ARM64_INST(R_ADD, ARM64_REG(fp), ARM64_REG(sp), ARM64_IMM(0)),
                                                ARM64_UNWIND_SET_FP));
        arm64_frame_move(op, operations, R_SUB, offset - outgoing, arm64_frame_probed(offset));
    } else {
        // sp moves once, a call takes longer when it moves twice. +16: fp and lr
        arm64_frame_move(op, operations, R_SUB, offset + 16, false);
        slice_push(operations, arm64_frame_inst(ARM64_INST(R_STP, ARM64_REG(fp), ARM64_REG(lr),
                                                           ARM64_INDIRECT(sp, offset, 0, OWORD)),
                                                ARM64_UNWIND_SAVE_FPLR(offset)));
        slice_push(operations, arm64_frame_inst(ARM64_INST(R_ADD, ARM64_REG(fp), ARM64_REG(sp), ARM64_IMM(offset)),
                                                ARM64_UNWIND_ADD_FP(offset)));
    }

    // 保存 callee-saved 寄存器
    arm64_callee_saved_move(c, op, operations, true, c->call_stack_max_offset - outgoing);
    if (outgoing) {
        arm64_frame_move(op, operations, R_SUB, outgoing, arm64_frame_probed(outgoing));
    }

    // gc_bits 补 0
    if (c->call_stack_max_offset) {
        uint64_t bits_start = c->stack_offset / POINTER_SIZE;
        uint64_t bits_count = c->call_stack_max_offset / POINTER_SIZE;
        for (int i = 0; i < bits_count; ++i) {
            bitmap_grow_set(c->stack_gc_bits, bits_start + i, 0);
        }
    }

    c->stack_offset = offset;
    return operations;
}

static slice_t *arm64_native_lea(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    // 参数转换
    arm64_asm_operand_t *first = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    if (op->first->assert_type == LIR_OPERAND_SYMBOL_LABEL || op->first->assert_type == LIR_OPERAND_SYMBOL_VAR) {
        // the addresses of a COFF image are all its own, an import is one of a thunk in it
        if (!first->symbol.is_local && BUILD_OS != OS_WINDOWS) {
            // External symbol addresses are loaded through the GOT so imports
            // can be resolved by dyld instead of requiring a link-time address.
            arm64_asm_operand_t *got_page = ARM64_SYM(first->symbol.name, first->symbol.is_local,
                                                      first->symbol.offset, ASM_ARM64_RELOC_GOT_LOAD_PAGE21);
            arm64_asm_operand_t *got_offset = ARM64_INDIRECT_SYM(&result->reg, first->symbol.name,
                                                                 ASM_ARM64_RELOC_GOT_LOAD_PAGEOFF12, QWORD);
            slice_push(operations, ARM64_INST(R_ADRP, result, got_page));
            slice_push(operations, ARM64_INST(R_LDR, result, got_offset));
            return operations;
        }

        // Local symbols have a fixed address within the image and use ADRP+ADD.
        slice_push(operations, ARM64_INST(R_ADRP, result, first));

        arm64_asm_operand_t *lo12_symbol_operand = ARM64_SYM(first->symbol.name, first->symbol.is_local,
                                                             first->symbol.offset, ASM_ARM64_RELOC_LO12);
        slice_push(operations, ARM64_INST(R_ADD, result, result, lo12_symbol_operand));
    } else if (op->first->assert_type == LIR_OPERAND_STACK ||
               op->first->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
        reg_t *base = NULL;
        int64_t offset = 0;
        if (op->first->assert_type == LIR_OPERAND_STACK) {
            lir_stack_t *stack = op->first->value;
            base = x29;
            offset = stack->slot;
        } else {
            lir_indirect_addr_t *mem = op->first->value;
            assert(mem->base);
            assert(mem->base->assert_type == LIR_OPERAND_REG);
            base = mem->base->value;
            offset = mem->offset;

            // with an index, translating first already put base + index * scale in the result
            if (mem->index) {
                base = first->indirect.reg;
                offset = first->indirect.offset;
                if (offset == 0) {
                    return operations;
                }
            }
        }

        arm64_asm_operand_t *offset_operand = arm64_imm_operand(c, op, operations, offset);
        slice_push(operations, ARM64_INST(R_ADD, result, ARM64_REG(base), offset_operand));
    }
    return operations;
}

/**
 * FMA native code generation (MADD/MSUB/FMADD/FMSUB/FNMSUB)
 *
 * MADD: Rd = Ra + Rn * Rm  (integer)
 * MSUB: Rd = Ra - Rn * Rm  (integer)
 * FMADD: Rd = Ra + Rn * Rm (floating-point)
 * FMSUB: Rd = Ra - Rn * Rm (floating-point)
 * FNMSUB: Rd = Rn * Rm - Ra (floating-point)
 *
 * LIR operand format:
 *   first: Rn (mul operand 1)
 *   second: Rm (mul operand 2)
 *   addend: Ra (addend/minuend)
 *   output: Rd (result)
 */
static slice_t *arm64_native_fma(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    // 转换为 ARM64 操作数
    arm64_asm_operand_t *rn = lir_operand_trans_arm64(c, op, op->first, operations); // Rn
    arm64_asm_operand_t *rm = lir_operand_trans_arm64(c, op, op->second, operations); // Rm
    arm64_asm_operand_t *ra = lir_operand_trans_arm64(c, op, op->addend, operations); // Ra
    arm64_asm_operand_t *rd = lir_operand_trans_arm64(c, op, op->output, operations); // Rd
    assert(rn->type == ARM64_ASM_OPERAND_REG || rn->type == ARM64_ASM_OPERAND_FREG);
    assert(rm->type == ARM64_ASM_OPERAND_REG || rm->type == ARM64_ASM_OPERAND_FREG);
    assert(ra->type == ARM64_ASM_OPERAND_REG || ra->type == ARM64_ASM_OPERAND_FREG);
    assert(rd->type == ARM64_ASM_OPERAND_REG || rd->type == ARM64_ASM_OPERAND_FREG);

    // 根据 opcode 生成对应的指令
    arm64_asm_raw_opcode_t raw_opcode;
    switch (op->code) {
        case ARM64_OPCODE_MADD:
            raw_opcode = R_MADD;
            break;
        case ARM64_OPCODE_MSUB:
            raw_opcode = R_MSUB;
            break;
        case ARM64_OPCODE_FMADD:
            raw_opcode = R_FMADD;
            break;
        case ARM64_OPCODE_FMSUB:
            raw_opcode = R_FMSUB;
            break;
        case ARM64_OPCODE_FNMSUB:
            raw_opcode = R_FNMSUB;
            break;
        default:
            assert(false && "Unsupported FMA opcode");
            return operations;
    }

    // 生成 FMA 指令: rd = ra +/- rn * rm
    // ARM64 格式: MADD Rd, Rn, Rm, Ra
    slice_push(operations, ARM64_INST(raw_opcode, rd, rn, rm, ra));
    arm64_extend_narrow(op, operations, rd);

    return operations;
}


// the b.cc of a branch op, the cc after a cmp or an fcmp: a float BLT or BLE, the inverse of BGE or BGT, is true on a
// NaN as lt and le are
static arm64_asm_raw_opcode_t arm64_bcc_opcode(lir_opcode_t code) {
    switch (code) {
        case LIR_OPCODE_BGE:
            return R_BGE;
        case LIR_OPCODE_BGT:
            return R_BGT;
        case LIR_OPCODE_BLE:
            return R_BLE;
        case LIR_OPCODE_BLT:
            return R_BLT;
        case LIR_OPCODE_BNE:
            return R_BNE;
        case LIR_OPCODE_BEE:
            return R_BEQ;
        case LIR_OPCODE_BUGE:
            return R_BHS; // unsigned >=
        case LIR_OPCODE_BUGT:
            return R_BHI; // unsigned >
        case LIR_OPCODE_BULE:
            return R_BLS; // unsigned <=
        case LIR_OPCODE_BULT:
            return R_BLO; // unsigned <
        default:
            assert(false && "not a branch");
            return 0;
    }
}

static slice_t *arm64_native_bcc(closure_t *c, lir_op_t *op) {
    assert(op->output->assert_type == LIR_OPERAND_SYMBOL_LABEL);
    // arm64 lower 阶段必须确保所有的指令的第一个操作数是寄存器
    assert(op->first->assert_type == LIR_OPERAND_REG);

    slice_t *operations = slice_new();

    // 比较 first 是否等于 second，如果相等就跳转到 result label
    arm64_asm_operand_t *first = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *second = lir_operand_trans_arm64(c, op, op->second, operations);
    assert(
        second->type == ARM64_ASM_OPERAND_REG || second->type == ARM64_ASM_OPERAND_FREG || second->type ==
        ARM64_ASM_OPERAND_IMMEDIATE);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);

    // == 0 and != 0 are cbz and cbnz, so is == true of a bool, which holds 0 or 1
    if ((op->code == LIR_OPCODE_BEE || op->code == LIR_OPCODE_BNE) && arm64_is_integer_operand(op->first) &&
        first->type == ARM64_ASM_OPERAND_REG && second->type == ARM64_ASM_OPERAND_IMMEDIATE) {
        bool is_bool = op->first->ref_var && op->first->ref_var->type.kind == TYPE_BOOL;
        if (second->immediate == 0 || (second->immediate == 1 && is_bool)) {
            bool nonzero = (op->code == LIR_OPCODE_BNE) == (second->immediate == 0);
            slice_push(operations, ARM64_INST(nonzero ? R_CBNZ : R_CBZ, first, result));
            return operations;
        }
    }

    arm64_gen_cmp(c, op, operations, second, first, arm64_is_integer_operand(op->first));
    slice_push(operations, ARM64_INST(arm64_bcc_opcode(op->code), result));

    return operations;
}

// the register of o in the width of the select's output: csel takes registers of one width
static arm64_asm_operand_t *arm64_select_reg(lir_operand_t *o, uint8_t size) {
    return ARM64_REG(reg_select2(((reg_t *) o->value)->index, LIR_FLAG_ALLOC_INT, size));
}

/**
 * SELECT a, b, t, f -> out: cmp a, b; csel out, t, f, cc of the branch it replaced, which went where t comes from
 */
static slice_t *arm64_native_select(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    slice_t *args = op->first->value;
    arm64_asm_operand_t *a = lir_operand_trans_arm64(c, op, args->take[0], operations);
    arm64_asm_operand_t *b = lir_operand_trans_arm64(c, op, args->take[1], operations);
    arm64_gen_cmp(c, op, operations, b, a, arm64_is_integer_operand(args->take[0]));

    reg_t *out = op->output->value;
    slice_push(operations, ARM64_INST(R_CSEL, ARM64_REG(out), arm64_select_reg(args->take[2], out->size),
                                      arm64_select_reg(args->take[3], out->size),
                                      ARM64_COND(arm64_bcc_opcode(op->cond) - R_BEQ)));
    return operations;
}

/**
 * FMAX a, b -> out = a > b ? a : b and FMIN a, b -> out = a < b ? a : b, b on a NaN and on equal values as maxss and
 * minss: fcmp a, b; fcsel out, a, b, gt or mi (mi is a < b, which a NaN does not set and lt does)
 */
static slice_t *arm64_native_fminmax(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    arm64_asm_operand_t *first = lir_operand_trans_arm64(c, op, op->first, operations);
    arm64_asm_operand_t *second = lir_operand_trans_arm64(c, op, op->second, operations);
    arm64_asm_operand_t *result = lir_operand_trans_arm64(c, op, op->output, operations);
    arm64_asm_cond_type cond = op->code == LIR_OPCODE_FMAX ? ARM64_COND_GT : ARM64_COND_MI;
    slice_push(operations, ARM64_INST(R_FCMP, first, second));
    slice_push(operations, ARM64_INST(R_FCSEL, result, first, second, ARM64_COND(cond)));
    return operations;
}

/**
 * MEMCPY (dst, src[, count]) -> data, #n, flags untouched:
 *
 *   n <= 256:  ldr data, [src, #o]; str data, [dst, #o]           for each whole 16 bytes
 *   n > 256:   count = n / 16, set before the op
 *           L: ldr data, [src], #16; str data, [dst], #16; sub count, count, #1; cbnz count, L
 *              sub src, src, #done; sub dst, dst, #done          src and dst are inputs, give them back
 *
 * The 1..15 bytes left are one more 16 byte copy that ends at n. It overlaps bytes already copied, which is harmless
 * because the two areas are disjoint or the same (n > 64 here, so it never reaches before the start).
 */
static slice_t *arm64_native_memcpy(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    slice_t *inputs = op->first->value;
    reg_t *dst = reg_select(((reg_t *) ((lir_operand_t *) inputs->take[0])->value)->index, TYPE_UINT64);
    reg_t *src = reg_select(((reg_t *) ((lir_operand_t *) inputs->take[1])->value)->index, TYPE_UINT64);
    arm64_asm_operand_t *data = ARM64_REG(((reg_t *) op->output->value));
    int64_t size = (int64_t) ((lir_imm_t *) op->addend->value)->uint_value;
    assert(size >= 16);

    // copying an area onto itself changes nothing
    if (dst->index == src->index) {
        return operations;
    }

    int64_t done = 0; // bytes copied, counted from where src and dst point now
    if (size <= LIR_MEMCPY_UNROLL_MAX) {
        for (; done + 16 <= size; done += 16) {
            slice_push(operations, ARM64_INST(R_LDR, data, ARM64_INDIRECT(src, done, 0, OWORD)));
            slice_push(operations, ARM64_INST(R_STR, data, ARM64_INDIRECT(dst, done, 0, OWORD)));
        }
        if (done < size) {
            slice_push(operations, ARM64_INST(R_LDR, data, ARM64_INDIRECT(src, size - 16, 0, OWORD)));
            slice_push(operations, ARM64_INST(R_STR, data, ARM64_INDIRECT(dst, size - 16, 0, OWORD)));
        }
        return operations;
    }

    char *loop_ident = local_sym_with_fn(c, dsprintf(".memcpy.%d", c->memcpy_count++));
    arm64_asm_operand_t *count = ARM64_REG(((reg_t *) ((lir_operand_t *) inputs->take[2])->value));

    done = size & ~15;
    slice_push(operations, ARM64_INST(R_LABEL, ARM64_SYM(loop_ident, true, 0, 0)));
    slice_push(operations, ARM64_INST(R_LDR, data, ARM64_INDIRECT(src, 16, 2, OWORD)));
    slice_push(operations, ARM64_INST(R_STR, data, ARM64_INDIRECT(dst, 16, 2, OWORD)));
    slice_push(operations, ARM64_INST(R_SUB, count, count, ARM64_IMM(1)));
    slice_push(operations, ARM64_INST(R_CBNZ, count, ARM64_SYM(loop_ident, true, 0, 0)));

    // src and dst now point done bytes further
    if (done < size) {
        int64_t offset = size - done - 16; // -15..-1
        slice_push(operations, ARM64_INST(R_LDR, data, ARM64_INDIRECT(src, offset, 0, OWORD)));
        slice_push(operations, ARM64_INST(R_STR, data, ARM64_INDIRECT(dst, offset, 0, OWORD)));
    }

    arm64_asm_operand_t *done_operand = arm64_imm_operand(c, op, operations, done);
    slice_push(operations, ARM64_INST(R_SUB, ARM64_REG(src), ARM64_REG(src), done_operand));
    slice_push(operations, ARM64_INST(R_SUB, ARM64_REG(dst), ARM64_REG(dst), done_operand));
    return operations;
}

arm64_native_fn arm64_native_table[] = {
    [LIR_OPCODE_MEMCPY] = arm64_native_memcpy,
    [LIR_OPCODE_CLR] = arm64_native_clr,
    [LIR_OPCODE_VLOAD] = arm64_native_mov,
    [LIR_OPCODE_VSTORE] = arm64_native_mov,
    [LIR_OPCODE_VADD] = arm64_native_vector,
    [LIR_OPCODE_VSUB] = arm64_native_vector,
    [LIR_OPCODE_VMUL] = arm64_native_vector,
    [LIR_OPCODE_VDIV] = arm64_native_vector,
    [LIR_OPCODE_VAND] = arm64_native_vector,
    [LIR_OPCODE_VOR] = arm64_native_vector,
    [LIR_OPCODE_VXOR] = arm64_native_vector,
    [LIR_OPCODE_CLV] = arm64_native_clv,
    [LIR_OPCODE_NOP] = arm64_native_nop,
    [LIR_OPCODE_ASM_NOP] = arm64_native_asm_nop,
    [LIR_OPCODE_RAW_ASM] = arm64_native_raw_asm,
    [LIR_OPCODE_CALL] = arm64_native_call,
    [LIR_OPCODE_RT_CALL] = arm64_native_call,
    [LIR_OPCODE_LABEL] = arm64_native_label,
    [LIR_OPCODE_PUSH] = arm64_native_push,
    [LIR_OPCODE_RETURN] = arm64_native_return,
    [LIR_OPCODE_RET] = arm64_native_nop,
    [LIR_OPCODE_BAL] = arm64_native_bal,

    [LIR_OPCODE_BEE] = arm64_native_bcc,
    [LIR_OPCODE_SELECT] = arm64_native_select,
    [LIR_OPCODE_FMIN] = arm64_native_fminmax,
    [LIR_OPCODE_FMAX] = arm64_native_fminmax,
    [LIR_OPCODE_BNE] = arm64_native_bcc,
    [LIR_OPCODE_BGE] = arm64_native_bcc,
    [LIR_OPCODE_BGT] = arm64_native_bcc,
    [LIR_OPCODE_BLE] = arm64_native_bcc,
    [LIR_OPCODE_BLT] = arm64_native_bcc,
    [LIR_OPCODE_BUGE] = arm64_native_bcc,
    [LIR_OPCODE_BUGT] = arm64_native_bcc,
    [LIR_OPCODE_BULE] = arm64_native_bcc,
    [LIR_OPCODE_BULT] = arm64_native_bcc,

    // 一元运算符
    [LIR_OPCODE_NEG] = arm64_native_neg,

    // 位运算
    [LIR_OPCODE_XOR] = arm64_native_xor,
    [LIR_OPCODE_NOT] = arm64_native_not,
    [LIR_OPCODE_OR] = arm64_native_or,
    [LIR_OPCODE_AND] = arm64_native_and,
    [LIR_OPCODE_SSHR] = arm64_native_shift,
    [LIR_OPCODE_USHL] = arm64_native_shift,
    [LIR_OPCODE_USHR] = arm64_native_shift,
    [ARM64_OPCODE_ROR] = arm64_native_shift,
    [ARM64_OPCODE_ADD_SH] = arm64_native_shifted,
    [ARM64_OPCODE_SUB_SH] = arm64_native_shifted,
    [ARM64_OPCODE_AND_SH] = arm64_native_shifted,
    [ARM64_OPCODE_ORR_SH] = arm64_native_shifted,
    [ARM64_OPCODE_EOR_SH] = arm64_native_shifted,

    // 算数运算
    [LIR_OPCODE_ADD] = arm64_native_add,
    [LIR_OPCODE_SUB] = arm64_native_sub,
    [LIR_OPCODE_UDIV] = arm64_native_div,
    [LIR_OPCODE_SDIV] = arm64_native_div,
    [LIR_OPCODE_MUL] = arm64_native_mul,
    [LIR_OPCODE_UMULH] = arm64_native_mulh,
    [LIR_OPCODE_SMULH] = arm64_native_mulh,
    [LIR_OPCODE_UREM] = arm64_native_rem,
    [LIR_OPCODE_SREM] = arm64_native_rem,

    // FMA (Fused Multiply-Add/Subtract)
    [ARM64_OPCODE_MADD] = arm64_native_fma,
    [ARM64_OPCODE_MSUB] = arm64_native_fma,
    [ARM64_OPCODE_FMADD] = arm64_native_fma,
    [ARM64_OPCODE_FMSUB] = arm64_native_fma,
    [ARM64_OPCODE_FNMSUB] = arm64_native_fma,

    [ARM64_OPCODE_FRINTM] = arm64_native_fmath,
    [ARM64_OPCODE_FRINTP] = arm64_native_fmath,
    [ARM64_OPCODE_FRINTZ] = arm64_native_fmath,
    [ARM64_OPCODE_FRINTA] = arm64_native_fmath,
    [LIR_OPCODE_FSQRT] = arm64_native_fmath,

    // 逻辑相关运算符
    [LIR_OPCODE_SGT] = arm64_native_scc,
    [LIR_OPCODE_SGE] = arm64_native_scc,
    [LIR_OPCODE_SLT] = arm64_native_scc,
    [LIR_OPCODE_USLT] = arm64_native_scc,
    [LIR_OPCODE_SLE] = arm64_native_scc,
    [LIR_OPCODE_USLE] = arm64_native_scc,
    [LIR_OPCODE_USGT] = arm64_native_scc,
    [LIR_OPCODE_USGE] = arm64_native_scc,
    [LIR_OPCODE_SEE] = arm64_native_scc,
    [LIR_OPCODE_SNE] = arm64_native_scc,

    [LIR_OPCODE_MOVE] = arm64_native_mov,
    [LIR_OPCODE_LEA] = arm64_native_lea,
    [LIR_OPCODE_UEXT] = arm64_native_uext,
    [LIR_OPCODE_SEXT] = arm64_native_sext,
    [LIR_OPCODE_TRUNC] = arm64_native_trunc,
    [LIR_OPCODE_FTRUNC] = arm64_native_ftrunc,
    [LIR_OPCODE_FEXT] = arm64_native_fext,
    [LIR_OPCODE_FTOSI] = arm64_native_ftosi,
    [LIR_OPCODE_FTOUI] = arm64_native_ftoui,
    [LIR_OPCODE_SITOF] = arm64_native_sitof,
    [LIR_OPCODE_UITOF] = arm64_native_uitof,
    [LIR_OPCODE_BITCAST] = arm64_native_bitcast,

    [LIR_OPCODE_FN_BEGIN] = arm64_native_fn_begin,
    [LIR_OPCODE_FN_END] = arm64_native_fn_end,

    [LIR_OPCODE_SAFEPOINT] = arm64_native_safepoint,
};


slice_t *arm64_native_op(closure_t *c, lir_op_t *op) {
    arm64_native_fn fn = arm64_native_table[op->code];
    assert(fn && "arm64 native op not support");
    return fn(c, op);
}

/**
 * A scratch register the op borrowed holds what it held before the op again after it: its value waits in its lend
 * cell, the restore goes before the branch an op ends with. ldr leaves the flags of a compare alone
 */
static slice_t *arm64_native_lend(closure_t *c, lir_op_t *op, slice_t *operations) {
    slice_t *saves = slice_new();
    slice_t *restores = slice_new();
    for (int f = 0; f < 2; ++f) {
        for (int n = 0; n < 2; ++n) {
            if (!c->scratch_lent[f][n]) {
                continue;
            }
            reg_t *reg = c->scratch[f][n];
            int64_t offset = c->stack_offset + lend_cell(c, f, n);
            slice_push(saves, ARM64_INST(R_STR, ARM64_REG(reg), ARM64_INDIRECT(sp, offset, 0, reg->size)));
            slice_push(restores, ARM64_INST(R_LDR, ARM64_REG(reg), ARM64_INDIRECT(sp, offset, 0, reg->size)));
        }
    }
    if (!saves->count) {
        return operations;
    }

    int tail = lir_op_branch(op) ? operations->count - 1 : operations->count;
    for (int i = 0; i < tail; ++i) {
        slice_push(saves, operations->take[i]);
    }
    slice_concat(saves, restores);
    for (int i = tail; i < operations->count; ++i) {
        slice_push(saves, operations->take[i]);
    }
    return saves;
}

static slice_t *arm64_native_block(closure_t *c, basic_block_t *block) {
    slice_t *operations = slice_new();
    linked_node *current = linked_first(block->operations);
    while (current->value != NULL) {
        lir_op_t *op = current->value;
        scratch_begin(c, block, op);
        slice_concat(operations, arm64_native_lend(c, op, arm64_native_op(c, op)));
        current = current->succ;
    }
    SLICE_FOR(operations) {
        ((arm64_asm_inst_t *) SLICE_VALUE(operations))->is_asm = block->is_asm;
    }
    return operations;
}

static void arm64_native_blocks(closure_t *c) {
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        slice_concat(c->asm_operations, arm64_native_block(c, block));
    }
}

// a LDR/STR of an x, w, d or s register at [base, #offset], no writeback: its operands, else false
static bool arm64_pairable(arm64_asm_inst_t *inst, arm64_asm_operand_t **reg, arm64_asm_operand_t **mem) {
    // an unwind code is of one instruction
    if ((inst->raw_opcode != R_STR && inst->raw_opcode != R_LDR) || inst->count != 2 || inst->unwind) {
        return false;
    }
    arm64_asm_operand_t *r = inst->operands[0];
    arm64_asm_operand_t *m = inst->operands[1];
    if ((r->type != ARM64_ASM_OPERAND_REG && r->type != ARM64_ASM_OPERAND_FREG) || (r->reg.size != QWORD && r->reg.size != DWORD)) {
        return false;
    }
    if (m->type != ARM64_ASM_OPERAND_INDIRECT || m->indirect.prepost != 0 || m->indirect.indirect_sym ||
        !m->indirect.reg || m->indirect.reg->size != QWORD || m->size != r->reg.size) {
        return false;
    }
    *reg = r;
    *mem = m;
    return true;
}

static bool arm64_same_reg(arm64_asm_operand_t *a, arm64_asm_operand_t *b) {
    return a->type == b->type && a->reg.index == b->reg.index;
}

/**
 * Two neighbouring loads or stores of registers of one kind and size, side by side from one base, become one LDP/STP:
 * the zeroing of an aggregate word by word, the copy of its fields, a struct arg's two halves, the edges of a rectangle.
 */
static void arm64_pair_access(closure_t *c) {
    slice_t *ops = c->asm_operations;
    slice_t *out = slice_new();
    for (int i = 0; i < ops->count; ++i) {
        arm64_asm_inst_t *a = ops->take[i];
        arm64_asm_operand_t *ra, *ma, *rb, *mb;
        if (i + 1 < ops->count && !a->is_asm && arm64_pairable(a, &ra, &ma)) {
            arm64_asm_inst_t *b = ops->take[i + 1];
            if (arm64_pairable(b, &rb, &mb) && b->raw_opcode == a->raw_opcode && ra->type == rb->type &&
                ra->reg.size == rb->reg.size &&
                ma->indirect.reg->index == mb->indirect.reg->index &&
                str_equal(ma->indirect.reg->name, mb->indirect.reg->name)) {
                int64_t oa = ma->indirect.offset;
                int64_t ob = mb->indirect.offset;
                int64_t low = oa < ob ? oa : ob;
                int64_t size = ra->reg.size;
                bool ok = (oa - ob == size || ob - oa == size) && low % size == 0 && low >= -64 * size && low <= 63 * size;
                if (ok && a->raw_opcode == R_LDR) {
                    // the first load must leave the base alone, the second may take its register; never one register twice
                    bool base_a = ra->type == ARM64_ASM_OPERAND_REG && ra->reg.index == ma->indirect.reg->index;
                    ok = !base_a && !arm64_same_reg(ra, rb);
                }
                if (ok) {
                    arm64_asm_operand_t *first = oa < ob ? ra : rb;
                    arm64_asm_operand_t *second = oa < ob ? rb : ra;
                    arm64_asm_inst_t *pair = NEW(arm64_asm_inst_t);
                    *pair = *a;
                    pair->raw_opcode = a->raw_opcode == R_STR ? R_STP : R_LDP;
                    pair->count = 3;
                    pair->operands[0] = first;
                    pair->operands[1] = second;
                    pair->operands[2] = oa < ob ? ma : mb;
                    pair->operands[2]->size = 2 * size;
                    pair->operands[3] = NULL;
                    slice_push(out, pair);
                    i += 1;
                    continue;
                }
            }
        }
        slice_push(out, a);
    }
    c->asm_operations = out;
}

static arm64_asm_operand_t *arm64_branch_operand(arm64_asm_inst_t *a) {
    arm64_asm_operand_t *target = NULL;
    if ((a->raw_opcode == R_B || (a->raw_opcode >= R_BEQ && a->raw_opcode <= R_BLE)) && a->count >= 1) {
        target = a->operands[0];
    } else if ((a->raw_opcode == R_CBZ || a->raw_opcode == R_CBNZ) && a->count >= 2) {
        target = a->operands[1];
    }
    if (!target || target->type != ARM64_ASM_OPERAND_SYMBOL || target->symbol.offset != 0 ||
        target->symbol.reloc_type != 0) {
        return NULL;
    }
    return target;
}

// the label a b, a b.cc, a cbz or a cbnz goes to, NULL for any other instruction and one of an asm line
static char *arm64_branch_target(void *inst) {
    arm64_asm_inst_t *a = inst;
    arm64_asm_operand_t *target = a->is_asm ? NULL : arm64_branch_operand(a);
    return target ? target->symbol.name : NULL;
}

static char *arm64_label(void *inst, bool *local) {
    arm64_asm_inst_t *a = inst;
    if (a->raw_opcode != R_LABEL) {
        return NULL;
    }
    if (local) {
        *local = a->operands[0]->symbol.is_local;
    }
    return a->operands[0]->symbol.name;
}

static bool arm64_ends(void *inst) {
    arm64_asm_inst_t *a = inst;
    return a->raw_opcode == R_B || a->raw_opcode == R_RET || a->raw_opcode == R_BR;
}

// a cbz (cbnz) and a cbz (cbnz) of the same register: the register is the same on the way between them
static bool arm64_same_test(void *inst, void *to) {
    arm64_asm_inst_t *a = inst;
    arm64_asm_inst_t *t = to;
    return t->raw_opcode == a->raw_opcode && a->operands[0]->type == ARM64_ASM_OPERAND_REG &&
           t->operands[0]->type == ARM64_ASM_OPERAND_REG && t->operands[0]->reg.index == a->operands[0]->reg.index &&
           t->operands[0]->size == a->operands[0]->size;
}

// an operand of its own each: the encoder rewrites a symbol operand into its offset
static arm64_asm_inst_t *arm64_inst_copy(arm64_asm_inst_t *a) {
    arm64_asm_inst_t *copy = NEW(arm64_asm_inst_t);
    *copy = *a;
    for (int k = 0; k < a->count; ++k) {
        if (a->operands[k]) {
            copy->operands[k] = NEW(arm64_asm_operand_t);
            *copy->operands[k] = *a->operands[k];
        }
    }
    return copy;
}

static void *arm64_retarget(void *inst, void *to) {
    arm64_asm_inst_t *a = inst;
    arm64_asm_inst_t *t = to;
    arm64_asm_inst_t *copy = arm64_inst_copy(a);
    *copy->operands[a->raw_opcode == R_CBZ || a->raw_opcode == R_CBNZ ? 1 : 0] =
            t->raw_opcode == R_LABEL ? *t->operands[0] : *arm64_branch_operand(t);
    return copy;
}

// a run with a call is not copied: the jump a copy saves is little next to the call
static void *arm64_copy(void *inst) {
    arm64_asm_inst_t *a = inst;
    return a->is_asm || a->raw_opcode == R_BL || a->raw_opcode == R_BLR ? NULL : arm64_inst_copy(a);
}

// b.cc of the opposite cc (the conds pair up as eq and ne, hs and lo, ... gt and le), cbz of a cbnz
static void *arm64_invert(void *inst, void *jump) {
    arm64_asm_inst_t *a = inst;
    arm64_asm_raw_opcode_t inverse;
    if (a->raw_opcode >= R_BEQ && a->raw_opcode <= R_BLE) {
        inverse = R_BEQ + ((a->raw_opcode - R_BEQ) ^ 1);
    } else if (a->raw_opcode == R_CBZ || a->raw_opcode == R_CBNZ) {
        inverse = a->raw_opcode == R_CBZ ? R_CBNZ : R_CBZ;
    } else {
        return NULL;
    }
    arm64_asm_inst_t *copy = arm64_retarget(a, jump);
    copy->raw_opcode = inverse;
    return copy;
}

// a raw inst that takes a label names it
static void arm64_refs(void *inst, table_t *refs) {
    arm64_asm_inst_t *a = inst;
    if (a->raw_opcode == R_RAW) {
        char *label = a->raw ? lir_op_raw_label(a->raw) : NULL;
        if (label) {
            table_incr(refs, label);
        }
        return;
    }
    for (int k = 0; k < a->count; ++k) {
        arm64_asm_operand_t *o = a->operands[k];
        if (o && o->type == ARM64_ASM_OPERAND_SYMBOL && o->symbol.name) {
            table_incr(refs, o->symbol.name);
        }
    }
}

static bool arm64_plain_reg(arm64_asm_operand_t *o, int type) {
    return o && o->type == type && (o->reg.size == DWORD || o->reg.size == QWORD) &&
           (type == ARM64_ASM_OPERAND_FREG || o->reg.index != 31);
}

/**
 * b.cc L; mov rd, rm; L: -> csel rd, rd, rm, cc (an fmov fcsel)
 */
static void *arm64_select(void *inst, void *move) {
    arm64_asm_inst_t *a = inst;
    arm64_asm_inst_t *m = move;
    int type = m->raw_opcode == R_MOV ? ARM64_ASM_OPERAND_REG : ARM64_ASM_OPERAND_FREG;
    if (a->raw_opcode < R_BEQ || a->raw_opcode > R_BLE || m->is_asm || (m->raw_opcode != R_MOV && m->raw_opcode != R_FMOV) ||
        m->count != 2 || !arm64_plain_reg(m->operands[0], type) || !arm64_plain_reg(m->operands[1], type) ||
        m->operands[0]->reg.size != m->operands[1]->reg.size) {
        return NULL;
    }
    arm64_asm_operand_t *keep = NEW(arm64_asm_operand_t);
    *keep = *m->operands[0];
    arm64_asm_inst_t *sel = NEW(arm64_asm_inst_t);
    *sel = *a;
    sel->raw_opcode = type == ARM64_ASM_OPERAND_REG ? R_CSEL : R_FCSEL;
    sel->count = 4;
    sel->operands[0] = m->operands[0];
    sel->operands[1] = keep;
    sel->operands[2] = m->operands[1];
    sel->operands[3] = ARM64_COND(a->raw_opcode - R_BEQ);
    return sel;
}

static flow_arch_t arm64_flow = {
        .label = arm64_label,
        .target = arm64_branch_target,
        .ends = arm64_ends,
        .same_test = arm64_same_test,
        .retarget = arm64_retarget,
        .refs = arm64_refs,
        .select = arm64_select,
        .copy = arm64_copy,
        .invert = arm64_invert,
};

static bool arm64_stack_operand(lir_operand_t *o) {
    if (!o) {
        return false;
    }
    switch (o->assert_type) {
        case LIR_OPERAND_STACK:
            return true;
        case LIR_OPERAND_REG: {
            reg_t *reg = o->value;
            return reg->index == fp->index || reg->index == lr->index || reg == sp;
        }
        case LIR_OPERAND_INDIRECT_ADDR: {
            lir_indirect_addr_t *addr = o->value;
            return arm64_stack_operand(addr->base) || arm64_stack_operand(addr->index);
        }
        case LIR_OPERAND_ARGS: {
            slice_t *args = o->value;
            for (int i = 0; i < args->count; ++i) {
                if (arm64_stack_operand(args->take[i])) {
                    return true;
                }
            }
            return false;
        }
        default:
            return false;
    }
}

/**
 * A leaf, no call, no safepoint, no stack slot, no callee-saved register and nothing sent on the stack,
 * needs no frame: lr stays in its register to the ret, no frame chain passes through it because it calls nothing
 */
static bool arm64_frameless_candidate(closure_t *c) {
    if (!c->fndef || c->fndef->is_naked || c->fndef->is_asm || c->callee_saved->count > 0 ||
        c->call_stack_max_offset > 0) {
        return false;
    }
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        LINKED_FOR(block->operations) {
            lir_op_t *op = LINKED_VALUE();
            if (op->code == LIR_OPCODE_CALL || op->code == LIR_OPCODE_RT_CALL || op->code == LIR_OPCODE_SAFEPOINT) {
                return false;
            }
            if (arm64_stack_operand(op->output) || arm64_stack_operand(op->first) ||
                arm64_stack_operand(op->second) || arm64_stack_operand(op->addend)) {
                return false;
            }
        }
    }
    return true;
}

// the code made frameless calls nothing and reaches no frame: no bl, no fp, lr or sp access (a lent scratch is one)
static bool arm64_frameless_ok(closure_t *c) {
    for (int i = 0; i < c->asm_operations->count; ++i) {
        arm64_asm_inst_t *a = c->asm_operations->take[i];
        if (a->raw_opcode == R_BL || a->raw_opcode == R_BLR || a->raw_opcode == R_SVC) {
            return false;
        }
        for (int k = 0; k < a->count; ++k) {
            arm64_asm_operand_t *o = a->operands[k];
            if (!o) {
                continue;
            }
            if (o->type == ARM64_ASM_OPERAND_REG && (o->reg.index == fp->index || o->reg.index == lr->index)) {
                return false;
            }
            if (o->type == ARM64_ASM_OPERAND_INDIRECT && o->indirect.reg &&
                (o->indirect.reg->index == fp->index || o->indirect.reg->index == sp->index)) {
                return false;
            }
            if (o->type == ARM64_ASM_OPERAND_REG_OFFSET && o->reg_offset.base &&
                (o->reg_offset.base->index == fp->index || o->reg_offset.base->index == sp->index)) {
                return false;
            }
        }
    }
    return true;
}

static void arm64_native_body(closure_t *c, int64_t stack_offset) {
    c->stack_offset = stack_offset;
    c->safepoint_count = 0;
    c->asm_operations = slice_new();
    arm64_native_blocks(c);
    if (c->lend_missing) {
        c->stack_offset = stack_offset;
        lend_slot_new(c);
        c->lend_missing = false;
        c->safepoint_count = 0;
        c->asm_operations = slice_new();
        c->frameless = false;
        arm64_native_blocks(c);
        assert(!c->lend_missing);
    }
    if (!c->fndef || !(c->fndef->is_asm || c->fndef->is_naked)) {
        arm64_pair_access(c);
        flow_thread_branches(&arm64_flow, c->asm_operations);
        c->asm_operations = flow_drop_unreachable(&arm64_flow, c->asm_operations);
        c->asm_operations = flow_invert_branches(&arm64_flow, c->asm_operations);
        // the runs the copies replace go after them
        c->asm_operations = flow_tail_dup(&arm64_flow, c->asm_operations);
        c->asm_operations = flow_drop_unreachable(&arm64_flow, c->asm_operations);
        c->asm_operations = flow_select_moves(&arm64_flow, c->asm_operations);
    }
}

void arm64_native(closure_t *c) {
    assert(c->module);

    // a lend without its cells takes them as the last slot of the frame, and the function is generated again
    int64_t stack_offset = c->stack_offset;
    c->frameless = arm64_frameless_candidate(c);
    arm64_native_body(c, stack_offset);
    if (c->frameless && !arm64_frameless_ok(c)) {
        c->frameless = false;
        arm64_native_body(c, stack_offset);
    }
}
