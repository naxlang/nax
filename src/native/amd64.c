#include "amd64.h"
#include "flow.h"
#include "src/binary/encoding/amd64/opcode.h"
#include "src/debug/debug.h"
#include "src/register/arch/amd64.h"
#include <assert.h>

static char *asm_setcc_integer_trans[] = {
    [LIR_OPCODE_SLT] = "setl",
    [LIR_OPCODE_USLT] = "setb",
    [LIR_OPCODE_SLE] = "setle",
    [LIR_OPCODE_USLE] = "setbe",
    [LIR_OPCODE_SGT] = "setg",
    [LIR_OPCODE_USGT] = "seta",
    [LIR_OPCODE_SGE] = "setge",
    [LIR_OPCODE_USGE] = "setae",
    [LIR_OPCODE_SEE] = "sete",
    [LIR_OPCODE_SNE] = "setne",
};

static char *asm_setcc_float_trans[] = {
    [LIR_OPCODE_SLT] = "setb",
    [LIR_OPCODE_SLE] = "setbe",
    [LIR_OPCODE_SGT] = "seta",
    [LIR_OPCODE_SGE] = "setae",
    [LIR_OPCODE_SEE] = "sete",
    [LIR_OPCODE_SNE] = "setne",
};


static char *asm_bcc_integer_trans[] = {
    [LIR_OPCODE_BLT] = "jl",
    [LIR_OPCODE_BLE] = "jle",
    [LIR_OPCODE_BGT] = "jg",
    [LIR_OPCODE_BGE] = "jge",
    [LIR_OPCODE_BULT] = "jb",
    [LIR_OPCODE_BULE] = "jbe",
    [LIR_OPCODE_BUGT] = "ja",
    [LIR_OPCODE_BUGE] = "jae",
    [LIR_OPCODE_BEE] = "je",
    [LIR_OPCODE_BNE] = "jne",
};

static char *asm_bcc_float_trans[] = {
    [LIR_OPCODE_BLT] = "jb",
    [LIR_OPCODE_BLE] = "jbe",
    [LIR_OPCODE_BGT] = "ja",
    [LIR_OPCODE_BGE] = "jae",
    [LIR_OPCODE_BEE] = "je",
    [LIR_OPCODE_BNE] = "jne",
};

static slice_t *amd64_native_block(closure_t *c, basic_block_t *block);

typedef slice_t *(*amd64_native_fn)(closure_t *c, lir_op_t *op);

/**
 * 分发入口, 基于 op->code 做选择(包含 label code)
 * @param c
 * @param op
 * @return
 */
static slice_t *amd64_native_op(closure_t *c, lir_op_t *op);


static amd64_asm_operand_t *amd64_fit_number(uint8_t size, int64_t number) {
    if (size == BYTE) {
        return AMD64_UINT8(number);
    }
    if (size == WORD) {
        return AMD64_UINT16(number);
    }
    if (size == DWORD) {
        return AMD64_UINT32(number);
    }
    if (size == QWORD) {
        return AMD64_UINT64(number);
    }

    assert(false);
}

static bool amd64_is_integer_operand(lir_operand_t *operand) {
    if (operand->assert_type == LIR_OPERAND_REG) {
        reg_t *reg = operand->value;
        return reg->flag & FLAG(LIR_FLAG_ALLOC_INT);
    }

    return is_integer_or_anyptr(lir_operand_type(operand).map_imm_kind);
}

static bool asm_operand_equal(amd64_asm_operand_t *a, amd64_asm_operand_t *b) {
    if (a->type != b->type) {
        return false;
    }
    if (a->size != b->size) {
        return false;
    }

    if (a->type == AMD64_ASM_OPERAND_TYPE_REG || a->type == AMD64_ASM_OPERAND_TYPE_FREG) {
        reg_t *reg_a = a->value;
        reg_t *reg_b = b->value;
        return str_equal(reg_a->name, reg_b->name);
    }

    return false;
}

static void asm_mov(slice_t *operations, lir_op_t *op, amd64_asm_operand_t *dst, amd64_asm_operand_t *src) {
    if (asm_operand_equal(dst, src)) {
        return;
    }

    amd64_asm_inst_t *operation = AMD64_INST("mov", dst, src);
    slice_push(operations, operation);
}

/**
 * lir_operand 中不能直接转换为 asm_operand 的参数
 * type_string/lir_operand_memory
 * @param operand
 * @param asm_operand
 * @return
 */
static amd64_asm_operand_t *lir_operand_trans_amd64(closure_t *c, lir_op_t *op, lir_operand_t *operand) {
    if (operand->assert_type == LIR_OPERAND_REG) {
        reg_t *reg = operand->value;
        return AMD64_REG(reg);
    }

    // a slot is stack->slot from rbp, and rbp is rsp + stack_offset in the body of a fn with a frame: [rbp + d] needs
    // no sib byte, so it is taken unless only the rsp offset fits a byte
    if (operand->assert_type == LIR_OPERAND_STACK) {
        lir_stack_t *stack = operand->value;

        int64_t sp_offset = c->stack_offset - (-stack->slot);
        if (c->fndef->is_naked || (stack->slot < INT8_MIN && sp_offset <= INT8_MAX)) {
            return SIB_REG(rsp, NULL, 0, sp_offset, stack->size);
        }
        return DISP_REG(rbp, stack->slot, stack->size);
    }

    if (operand->assert_type == LIR_OPERAND_IMM) {
        lir_imm_t *v = operand->value;
        assert(v->kind != TYPE_RAW_STRING && v->kind != TYPE_FLOAT);
        if (v->kind == TYPE_INT || v->kind == TYPE_UINT || v->kind == TYPE_INT64 || v->kind == TYPE_UINT64 ||
            v->kind == TYPE_ANYPTR) {
            // mov r64,imm64 转换成 mov rm64,imm32
            if (v->int_value > INT32_MAX || v->int_value < INT32_MIN) {
                return AMD64_UINT64(v->uint_value);
            }
            return AMD64_UINT32(v->uint_value);
        } else if (v->kind == TYPE_INT8 || v->kind == TYPE_UINT8) {
            return AMD64_UINT8(v->uint_value);
        } else if (v->kind == TYPE_INT16 || v->kind == TYPE_UINT16) {
            return AMD64_UINT16(v->uint_value);
        } else if (v->kind == TYPE_INT32 || v->kind == TYPE_UINT32) {
            return AMD64_UINT32(v->uint_value);
        } else if (v->kind == TYPE_FLOAT32) {
            return AMD64_FLOAT32(v->f64_value);
        } else if (v->kind == TYPE_FLOAT || v->kind == TYPE_FLOAT64) {
            return AMD64_FLOAT64(v->f64_value);
        } else if (v->kind == TYPE_BOOL) {
            return AMD64_UINT8(v->bool_value);
        }
        assert(false && "code immediate not expected");
    }

    // mov $1, %rax 是将 $1 写入到 rax 寄存器
    // mov $1, (%rax)  // rax 中必须存储一个合法的虚拟地址，将 $1 写入到 rax 存储的地址处，最常用的地方就是 rbp 栈栈中的使用
    if (operand->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
        lir_indirect_addr_t *indirect = operand->value;
        lir_operand_t *base = indirect->base;

        // LEA 融合场景: base 为 NULL，只有 index 和 scale
        // 生成 [index*scale + disp]
        if (base == NULL && indirect->index) {
            assertf(indirect->index->assert_type == LIR_OPERAND_REG,
                    "indirect addr index must be reg for LEA fusion");
            reg_t *index_reg = indirect->index->value;
            return SIB_REG(NULL, index_reg, indirect->scale,
                           indirect->offset, type_kind_sizeof(indirect->type.map_imm_kind));
        }

        // rbp 特殊编码
        if (base->assert_type == LIR_OPERAND_STACK) {
            assert(op->code == LIR_OPCODE_LEA);
            lir_stack_t *stack = base->value;
            stack->slot += indirect->offset;
            return DISP_REG(rbp, stack->slot, stack->size);
        }

        assertf(base->assert_type == LIR_OPERAND_REG, "indirect addr base must be reg");

        // 虽然栈的增长方向是相反的，但是数据存储总是正向的
        reg_t *reg = base->value;
        amd64_asm_operand_t *asm_operand;

        // 如果有 index，使用 SIB 编码 [base + index*scale + disp]
        if (indirect->index) {
            assertf(indirect->index->assert_type == LIR_OPERAND_REG,
                    "indirect addr index must be reg");
            reg_t *index_reg = indirect->index->value;
            return SIB_REG(reg, index_reg, indirect->scale,
                           indirect->offset, type_kind_sizeof(indirect->type.map_imm_kind));
        }

        // r12/rsp 特殊编码
        if (reg->index == rsp->index || reg->index == r12->index) {
            // 对于 RSP 和 R12，总是使用 SIB 编码
            return SIB_REG(reg, NULL, 0, indirect->offset, type_kind_sizeof(indirect->type.map_imm_kind));
        }

        // TODO rbp/ebp 等寄存器不能使用 indirect_reg, 例如: 0:  4c 8b 45 00    mov    r8,QWORD PTR [rbp+0x0]
        if (indirect->offset == 0) {
            asm_operand = INDIRECT_REG(reg, type_kind_sizeof(indirect->type.map_imm_kind));
        } else {
            asm_operand = DISP_REG(reg, indirect->offset, type_kind_sizeof(indirect->type.map_imm_kind));
        }

        assert(asm_operand->size > 0);
        return asm_operand;
    }

    if (operand->assert_type == LIR_OPERAND_SYMBOL_VAR) {
        lir_symbol_var_t *v = operand->value;
        amd64_asm_operand_t *asm_operand = AMD64_SYMBOL(v->ident, false);
        // symbol 也要有 size, 不然无法选择合适的寄存器进行 mov!
        asm_operand->size = v->t.storage_size;
        return asm_operand;
    }

    if (operand->assert_type == LIR_OPERAND_SYMBOL_LABEL) {
        lir_symbol_label_t *v = operand->value;
        return AMD64_SYMBOL(v->ident, false);
    }

    assert(false && "operand type not expected");
}

/**
 * An alu instruction takes an immediate that fits a sign extended byte as 83 /r ib, 3 bytes shorter than 81 /r id.
 * The immediate of a 64 bit operand is a sign extended 32 bit value already, so both forms mean the same.
 * @param dst the destination operand, its size tells the width of the instruction
 * @param imm the immediate operand
 */
static amd64_asm_operand_t *amd64_alu_imm(amd64_asm_operand_t *dst, amd64_asm_operand_t *imm) {
    if (imm->type != AMD64_ASM_OPERAND_TYPE_UINT32 || (dst->size != DWORD && dst->size != QWORD)) {
        return imm;
    }

    int32_t value = (int32_t) ((asm_uint32_t *) imm->value)->value;
    if (value < INT8_MIN || value > INT8_MAX) {
        return imm;
    }

    return AMD64_UINT8((uint8_t) value);
}

/**
 * BITCAST: movd or movq between the register files, a plain move inside one
 */
static slice_t *amd64_native_bitcast(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *result = lir_operand_trans_amd64(c, op, op->output);
    if (first->type == result->type) {
        asm_mov(operations, op, result, first);
        return operations;
    }

    slice_push(operations, AMD64_INST(result->size == QWORD ? "movq" : "movd", result, first));
    return operations;
}

/**
 * The SSE instruction of a vector op by its lanes, the lower made it two address: output == first. From
 * x86-64-v3 on it is the VEX form with three operands, such as vaddpd ymm0, ymm1, ymm2
 */
static slice_t *amd64_native_vector(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *second = lir_operand_trans_amd64(c, op, op->second);
    amd64_asm_operand_t *result = lir_operand_trans_amd64(c, op, op->output);

    type_kind lane = vector_lane_kind(lir_operand_type(op->output).kind);
    int64_t bytes = type_kind_sizeof(lane);
    char *name;
    switch (op->code) {
        case LIR_OPCODE_VADD:
            name = lane == TYPE_FLOAT32 ? "addps" : lane == TYPE_FLOAT64 ? "addpd"
                 : bytes == 1 ? "paddb" : bytes == 2 ? "paddw" : bytes == 4 ? "paddd" : "paddq";
            break;
        case LIR_OPCODE_VSUB:
            name = lane == TYPE_FLOAT32 ? "subps" : lane == TYPE_FLOAT64 ? "subpd"
                 : bytes == 1 ? "psubb" : bytes == 2 ? "psubw" : bytes == 4 ? "psubd" : "psubq";
            break;
        case LIR_OPCODE_VMUL:
            name = lane == TYPE_FLOAT32 ? "mulps" : lane == TYPE_FLOAT64 ? "mulpd" : bytes == 2 ? "pmullw" : "pmulld";
            break;
        case LIR_OPCODE_VDIV:
            name = lane == TYPE_FLOAT32 ? "divps" : "divpd";
            break;
        case LIR_OPCODE_VAND:
            name = "pand";
            break;
        case LIR_OPCODE_VOR:
            name = "por";
            break;
        default:
            assert(op->code == LIR_OPCODE_VXOR);
            name = "pxor";
            break;
    }

    if (reg_vector_bytes(c->fndef) > OWORD) {
        slice_push(operations, AMD64_INST(dsprintf("v%s", name), result, first, second));
        return operations;
    }
    slice_push(operations, AMD64_INST(name, result, second));
    return operations;
}

// the unaligned move of a vector, the SSE one leaves the upper half of a ymm behind
static char *amd64_vector_mov(closure_t *c) {
    return reg_vector_bytes(c->fndef) > OWORD ? "vmovups" : "movups";
}

/**
 * op->result must reg
 * @param c
 * @param op
 * @param count
 * @return
 */
static slice_t *amd64_native_mov(closure_t *c, lir_op_t *op) {
    assert(op->output->assert_type != LIR_OPERAND_VAR && op->first->assert_type != LIR_OPERAND_VAR);
    //    assert(op->output->assert_type == LIR_OPERAND_REG || op->first->assert_type == LIR_OPERAND_REG);
    slice_t *operations = slice_new();
    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *output = lir_operand_trans_amd64(c, op, op->output);

    // the bytes of a vector, unaligned, also VLD and VST
    if (lir_operand_vector_reg(op->first) || lir_operand_vector_reg(op->output)) {
        slice_push(operations, AMD64_INST(amd64_vector_mov(c), output, first));
        return operations;
    }

    // a byte or a word goes into the whole register: a write of its low part waits for what the register held before
    if (!c->in_asm && op->output->assert_type == LIR_OPERAND_REG && output->size < DWORD &&
        !asm_operand_equal(output, first)) {
        amd64_asm_operand_t *whole = AMD64_REG(reg_select(((reg_t *) output->value)->index, TYPE_UINT32));
        if (op->first->assert_type == LIR_OPERAND_IMM) {
            uint64_t mask = output->size == BYTE ? UINT8_MAX : UINT16_MAX;
            lir_imm_t *imm = op->first->value;
            slice_push(operations, AMD64_INST("mov", whole, AMD64_UINT32(imm->uint_value & mask)));
            return operations;
        }
        if (op->first->assert_type != LIR_OPERAND_REG) {
            slice_push(operations, AMD64_INST("movzx", whole, first));
            return operations;
        }
        slice_push(operations, AMD64_INST("mov", whole, AMD64_REG(reg_select(((reg_t *) first->value)->index, TYPE_UINT32))));
        return operations;
    }

    asm_mov(operations, op, output, first);
    return operations;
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
//static slice_t *amd64_native_fn_end(closure_t *c, lir_op_t *op) {
//    // 编译时总是使用了一个 temp var 来作为 target, 所以这里进行简单转换即可
//    slice_t *operations = slice_new();
//
//    // compiler 阶段已经附加了 bal end fn 的指令
//    // lower 阶段已经将返回值放在了 rax/xmm0 中
//    // 所以这里什么都不用做
//
//    return operations;
//}

static slice_t *amd64_native_skip(closure_t *c, lir_op_t *op) {
    return slice_new();
}

static slice_t *amd64_native_push(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    slice_push(operations, AMD64_INST("push", first));
    return operations;
}

static slice_t *amd64_native_bal(closure_t *c, lir_op_t *op) {
    assert(op->output->assert_type == LIR_OPERAND_SYMBOL_LABEL);
    slice_t *operations = slice_new();

    if (need_eliminate_bal_fn_end(c, op)) {
        return operations;
    }

    amd64_asm_operand_t *result = lir_operand_trans_amd64(c, op, op->output);
    slice_push(operations, AMD64_INST("jmp", result)); // result is symbol label
    return operations;
}

/**
 * -0x18(%rbp) = indirect addr
 * @param op
 * @param count
 * @return
 */
static slice_t *amd64_native_clv(closure_t *c, lir_op_t *op) {
    lir_operand_t *output = op->output;
    assert(output->assert_type == LIR_OPERAND_REG ||
        output->assert_type == LIR_OPERAND_STACK ||
        output->assert_type == LIR_OPERAND_INDIRECT_ADDR);
    assert(output);

    slice_t *operations = slice_new();
    amd64_asm_operand_t *result = lir_operand_trans_amd64(c, op, op->output);

    if (output->assert_type == LIR_OPERAND_REG) {
        slice_push(operations, AMD64_INST("xor", result, result));
        return operations;
    }

    if (output->assert_type == LIR_OPERAND_STACK) {
        lir_stack_t *stack = output->value;
        assertf(stack->size <= QWORD, "only can clv size <= %d, actual=%d", QWORD, stack->size);
        // amd64 目前仅支持
        // MOV rm8, imm8
        // MOV rm8***, imm8
        // MOV rm16, imm16
        // MOV rm32, imm32
        // MOV rm64, imm32
        uint8_t size = stack->size > DWORD ? DWORD : stack->size;
        slice_push(operations, AMD64_INST("mov", result, amd64_fit_number(size, 0)));
        return operations;
    }

    if (output->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
        lir_indirect_addr_t *temp = output->value;
        uint64_t size = temp->type.storage_size;

        assertf(size <= QWORD, "only can clv size <= %d, actual=%d", QWORD, size);
        // amd64 目前仅支持
        // MOV rm8, imm8
        // MOV rm8***, imm8
        // MOV rm16, imm16
        // MOV rm32, imm32
        // MOV rm64, imm32
        size = size > DWORD ? DWORD : size;
        slice_push(operations, AMD64_INST("mov", result, amd64_fit_number(size, 0)));
        return operations;
    }


    assert(false);
}

static slice_t *amd64_native_nop(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    return operations;
}

static slice_t *amd64_native_asm_nop(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    slice_push(operations, AMD64_INST("nop"));
    return operations;
}

// the assembler runs the inst once the layout is known, see macro_encode
static slice_t *amd64_native_raw_asm(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    amd64_asm_inst_t *inst = AMD64_INST("raw");
    inst->raw = op;
    slice_push(operations, inst);
    return operations;
}

/**
 * -0x18(%rbp) = indirect addr
 * @param op
 * @param count
 * @return
 */
static slice_t *amd64_native_clr(closure_t *c, lir_op_t *op) {
    assert(op->output->assert_type == LIR_OPERAND_REG);

    slice_t *operations = slice_new();

    // 参数转换
    amd64_asm_operand_t *result = lir_operand_trans_amd64(c, op, op->output);
    if (lir_operand_vector_reg(op->output)) {
        if (reg_vector_bytes(c->fndef) > OWORD) {
            slice_push(operations, AMD64_INST("vpxor", result, result, result));
            return operations;
        }
        slice_push(operations, AMD64_INST("pxor", result, result));
        return operations;
    }
    slice_push(operations, AMD64_INST("xor", result, result));

    return operations;
}

/**
 * 经过 lower, 这里的指令是 div rax,operand -> rax
 * @param c
 * @param op
 * @return
 */
static slice_t *amd64_native_div(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    assertf(op->output->assert_type == LIR_OPERAND_REG, "div op output must reg");

    if (amd64_is_integer_operand(op->output)) {
        assertf(op->first->assert_type == LIR_OPERAND_REGS, "div op first must reg");
        assertf(op->second->assert_type != LIR_OPERAND_IMM, "div op second cannot imm");

        reg_t *output_reg = op->output->value;
        assertf(output_reg->index == rax->index || output_reg->index == rdx->index,
                "div op output reg must rax/rdx");

        amd64_asm_operand_t *second = lir_operand_trans_amd64(c, op, op->second);

        // the lower set the high half of the dividend
        slice_push(operations, AMD64_INST(op->code == LIR_OPCODE_SDIV ? "idiv" : "div", second));
        return operations;
    }

    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *second = lir_operand_trans_amd64(c, op, op->second);
    amd64_asm_operand_t *result = lir_operand_trans_amd64(c, op, op->output);

    assert(!asm_operand_equal(second, result));
    // 浮点数是 amd64 常见的双操作数指令 mulss rm -> reg
    asm_mov(operations, op, result, first);
    slice_push(operations, AMD64_INST("fdiv", result, second));
    return operations;
}

static slice_t *amd64_native_cqo(closure_t *c, lir_op_t *op) {
    static char *names[] = {[WORD] = "cwd", [DWORD] = "cdq", [QWORD] = "cqo"};
    slice_t *operations = slice_new();
    slice_push(operations, AMD64_INST(names[((reg_t *) op->output->value)->size]));
    return operations;
}

// the lower put first in rax and takes the output from rdx
static slice_t *amd64_native_mulh(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    assertf(op->output->assert_type == LIR_OPERAND_REG && ((reg_t *) op->output->value)->index == rdx->index,
            "mulh op output reg must rdx");
    amd64_asm_operand_t *second = lir_operand_trans_amd64(c, op, op->second);
    slice_push(operations, AMD64_INST(op->code == LIR_OPCODE_UMULH ? "mul" : "imul", second));
    return operations;
}

/**
 * 经过 lower, 这里处理简单乘法 (只需低位结果):
 * 1. 如果是浮点数, 使用 fmul
 * 2. 如果是整数 + IMM, 使用三操作数 IMUL
 * 3. 如果是整数 + var, 使用双操作数 IMUL
 * @param c
 * @param op
 * @return
 */
static slice_t *amd64_native_mul(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    assertf(op->output->assert_type == LIR_OPERAND_REG, "mul op output must reg");

    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *second = lir_operand_trans_amd64(c, op, op->second);
    amd64_asm_operand_t *result = lir_operand_trans_amd64(c, op, op->output);

    // 浮点数乘法
    if (!amd64_is_integer_operand(op->output)) {
        assert(!asm_operand_equal(second, result));
        asm_mov(operations, op, result, first);
        slice_push(operations, AMD64_INST("fmul", result, second));
        return operations;
    }

    // byte 类型: imul 不支持 8 位操作数，使用单操作数 mul
    // lower 阶段已保证 first 在 al 寄存器中
    if (result->size == BYTE) {
        assert(asm_operand_equal(first, result));
        slice_push(operations, AMD64_INST("imul", second));
        return operations;
    }


    // 整数乘法: 三操作数形式 IMUL dst, src, imm
    if (op->second->assert_type == LIR_OPERAND_IMM) {
        slice_push(operations, AMD64_INST("imul", result, first, second));
        return operations;
    }

    // 整数乘法: 双操作数形式 IMUL dst, src (dst = dst * src)
    // lower 阶段已保证 first == output
    assert(asm_operand_equal(first, result));
    slice_push(operations, AMD64_INST("imul", result, second));

    return operations;
}

/**
 * @param c
 * @param op
 * @return
 */
static slice_t *amd64_native_neg(closure_t *c, lir_op_t *op) {
    // 由于存在 mov 操作，所以必须有一个操作数分配到寄存器
    assert(op->output->assert_type == LIR_OPERAND_REG || op->first->assert_type == LIR_OPERAND_REG);

    slice_t *operations = slice_new();

    // 参数转换
    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *result = lir_operand_trans_amd64(c, op, op->output);

    // 必须先将 result 中存储目标值，在基于 result 做 neg, 这样才不会破坏 first 中的值
    asm_mov(operations, op, result, first);
    slice_push(operations, AMD64_INST("neg", result));

    return operations;
}


/**
 * @param c
 * @param op
 * @return
 */
static slice_t *amd64_native_xor(closure_t *c, lir_op_t *op) {
    // 由于存在 mov 操作，所以必须有一个操作数分配到寄存器
    slice_t *operations = slice_new();

    // 参数转换
    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *second = lir_operand_trans_amd64(c, op, op->second); // float mask
    amd64_asm_operand_t *result = lir_operand_trans_amd64(c, op, op->output);

    // 必须先将 result 中存储目标值，在基于 result 做 neg, 这样才不会破坏 first 中的值
    assert(asm_operand_equal(first, result));

    slice_push(operations, AMD64_INST("xor", result, amd64_alu_imm(result, second)));

    return operations;
}

/**
 * @param c
 * @param op
 * @return
 */
static slice_t *amd64_native_or(closure_t *c, lir_op_t *op) {
    // 由于存在 mov 操作，所以必须有一个操作数分配到寄存器
    slice_t *operations = slice_new();

    // 参数转换
    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *second = lir_operand_trans_amd64(c, op, op->second); // float mask
    amd64_asm_operand_t *result = lir_operand_trans_amd64(c, op, op->output);

    // 必须先将 result 中存储目标值，在基于 result 做 neg, 这样才不会破坏 first 中的值
    assert(asm_operand_equal(first, result));

    slice_push(operations, AMD64_INST("or", result, amd64_alu_imm(result, second)));

    return operations;
}

/**
 * @param c
 * @param op
 * @return
 */
static slice_t *amd64_native_and(closure_t *c, lir_op_t *op) {
    // 由于存在 mov 操作，所以必须有一个操作数分配到寄存器
    slice_t *operations = slice_new();

    // 参数转换
    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *second = lir_operand_trans_amd64(c, op, op->second); // float mask
    amd64_asm_operand_t *result = lir_operand_trans_amd64(c, op, op->output);

    // 必须先将 result 中存储目标值，在基于 result 做 neg, 这样才不会破坏 first 中的值
    assert(asm_operand_equal(first, result));

    slice_push(operations, AMD64_INST("and", result, amd64_alu_imm(result, second)));

    return operations;
}

/**
 * @param c
 * @param op
 * @return
 */
static slice_t *amd64_native_shift(closure_t *c, lir_op_t *op) {
    // the count is cl, or an immediate
    assert(op->second->assert_type == LIR_OPERAND_REG || op->second->assert_type == LIR_OPERAND_IMM);
    assert(op->second->assert_type == LIR_OPERAND_IMM || str_equal(((reg_t *) op->second->value)->name, "cl"));

    // 由于存在 mov 操作，所以必须有一个操作数分配到寄存器
    slice_t *operations = slice_new();

    // 参数转换
    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *second = lir_operand_trans_amd64(c, op, op->second); // float mask
    amd64_asm_operand_t *result = lir_operand_trans_amd64(c, op, op->output);
    if (op->second->assert_type == LIR_OPERAND_IMM) {
        second = AMD64_UINT8(((lir_imm_t *) op->second->value)->uint_value & 0x3f);
    }

    assert(asm_operand_equal(first, result));

    char *opcode;
    if (op->code == LIR_OPCODE_USHR) {
        opcode = "shr";
    } else if (op->code == LIR_OPCODE_SSHR) {
        opcode = "sar";
    } else {
        opcode = "sal";
    }

    slice_push(operations, AMD64_INST(opcode, result, second));

    return operations;
}

/**
 * not first ->  output
 * @param c
 * @param op
 * @return
 */
static slice_t *amd64_native_not(closure_t *c, lir_op_t *op) {
    assert(op->first->assert_type == LIR_OPERAND_REG || op->output->assert_type == LIR_OPERAND_REG);

    // 由于存在 mov 操作，所以必须有一个操作数分配到寄存器
    slice_t *operations = slice_new();

    // 参数转换
    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *result = lir_operand_trans_amd64(c, op, op->output);

    // 必须先将 result 中存储目标值，在基于 result 做 neg, 这样才不会破坏 first 中的值
    asm_mov(operations, op, result, first);

    slice_push(operations, AMD64_INST("not", result));

    return operations;
}


/**
 * -0x18(%rbp) = indirect addr
 * @param op
 * @param count
 * @return
 */
static slice_t *amd64_native_add(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    // 参数转换
    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *second = lir_operand_trans_amd64(c, op, op->second);
    amd64_asm_operand_t *result = lir_operand_trans_amd64(c, op, op->output);

    // 由于需要 first -> result 进行覆盖，所以 second 和 result 不允许是统一地址或者 reg
    assert(asm_operand_equal(first, result));

    // 优化: add $1, %reg -> inc %reg
    if (op->second->assert_type == LIR_OPERAND_IMM) {
        lir_imm_t *imm = op->second->value;
        if (imm->uint_value == 1) {
            slice_push(operations, AMD64_INST("inc", result));
            return operations;
        }
    }

    slice_push(operations, AMD64_INST("add", result, amd64_alu_imm(result, second)));

    return operations;
}

/**
 * // sub rax, 1 -> rcx
 * // ↓
 * // mov rax -> rcx
 * // sub 1 -> rcx = sub rcx - 1 -> rcx
 * @param op
 * @param count
 * @return
 */
static slice_t *amd64_native_sub(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    // 参数转换
    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first); // rcx
    amd64_asm_operand_t *second = lir_operand_trans_amd64(c, op, op->second); // rax
    amd64_asm_operand_t *result = lir_operand_trans_amd64(c, op, op->output); // rax


    assert(asm_operand_equal(first, result));

    // 优化: sub $1, %reg -> dec %reg
    if (op->second->assert_type == LIR_OPERAND_IMM) {
        lir_imm_t *imm = op->second->value;
        if (imm->uint_value == 1) {
            slice_push(operations, AMD64_INST("dec", result));
            return operations;
        }
    }

    //  sub imm -> result
    slice_push(operations, AMD64_INST("sub", result, amd64_alu_imm(result, second)));

    return operations;
}


/**
 * 经过寄存器分配，call 阶段，所有的物理寄存器都可以任意使用
 * LIR_OPCODE_CALL base, param => result
 * base 有哪些形态？
 * http.get() // 外部符号引用,无非就是是否在符号表中
 * sum.n() // 内部符号引用, sum.n 是否属于 var? 所有的符号都被记录为 var
 * test[0]() // 经过计算后的左值，其值最终存储在了一个临时变量中 => temp var
 * 所以 base 最终只有一个形态，那就是 var, 如果 var 在当前 closure_t 有定义，那其至少会被
 * - 会被堆栈分配,此时如何调用 call 指令？
 * asm call + stack[1]([indirect addr]) or asm call + reg ?
 * 没啥可以担心的，这都是被支持的
 *
 * - 但是如果其如果没有被寄存器分配，就属于外部符号(label)
 * asm call + SYMBOL 即可
 * 所以最终
 * @param op
 * @param count
 * @return
 */
static slice_t *amd64_native_call(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);

    // the callee may run SSE code, the upper halves a ymm or zmm left are cleared first, a raw call is the call alone
    if (c->asm_wide_vector && !op->raw_call) {
        slice_push(operations, AMD64_INST("vzeroupper"));
    }

    slice_push(operations, AMD64_INST("call", first));

    return operations;
}

static slice_t *amd64_native_trunc(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    assert(op->output->assert_type == LIR_OPERAND_REG && op->first->assert_type == LIR_OPERAND_REG);

    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *output = lir_operand_trans_amd64(c, op, op->output);
    int64_t output_size = op->output->size;
    int64_t first_size = op->first->size;
    assert(output_size < first_size); // 截断操作，输出尺寸应该小于输入尺寸

    type_kind output_kind;
    if (output_size == WORD) {
        output_kind = TYPE_UINT16;
    } else if (output_size == BYTE) {
        output_kind = TYPE_UINT8;
    } else {
        output_kind = TYPE_UINT32;
    }

    reg_t *first_reg = first->value;
    amd64_asm_operand_t *fit_first = AMD64_REG(reg_select(first_reg->index, output_kind));


    asm_mov(operations, op, output, fit_first);

    return operations;
}


/**
 * 浮点数截断 (double -> float)
 * @param c
 * @param op
 * @return
 */
static slice_t *amd64_native_ftrunc(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    assert(op->first->assert_type == LIR_OPERAND_REG);
    assert(op->output->assert_type == LIR_OPERAND_REG);

    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *output = lir_operand_trans_amd64(c, op, op->output);

    // cvtsd2ss xmm_dst, xmm_src (double to float)
    slice_push(operations, AMD64_INST("cvtsd2ss", output, first));

    return operations;
}

/**
 * 浮点数扩展 (float -> double)
 * @param c
 * @param op
 * @return
 */
static slice_t *amd64_native_fext(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    assert(op->first->assert_type == LIR_OPERAND_REG);
    assert(op->output->assert_type == LIR_OPERAND_REG);

    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *output = lir_operand_trans_amd64(c, op, op->output);

    // cvtss2sd xmm_dst, xmm_src (float to double)
    slice_push(operations, AMD64_INST("cvtss2sd", output, first));

    return operations;
}

/**
 * 浮点数转有符号整数
 * @param c
 * @param op
 * @return
 */
static slice_t *amd64_native_ftosi(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    assert(op->first->assert_type == LIR_OPERAND_REG);
    assert(op->output->assert_type == LIR_OPERAND_REG);

    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *output = lir_operand_trans_amd64(c, op, op->output);


    if (output->size < DWORD) {
        reg_t *output_reg = output->value;
        amd64_asm_operand_t *new_output = AMD64_REG(reg_select(output_reg->index, TYPE_UINT32));
        slice_push(operations, AMD64_INST("movzx", new_output, output));
        output = new_output;
    }

    if (first->size == QWORD) {
        // cvttsd2si reg64, xmm (double to int64)
        slice_push(operations, AMD64_INST("cvttsd2si", output, first));
    } else {
        // cvttss2si reg32, xmm (float to int32)
        slice_push(operations, AMD64_INST("cvttss2si", output, first));
    }

    return operations;
}

/**
 * 浮点数转无符号整数
 * @param c
 * @param op
 * @return
 */
static slice_t *amd64_native_ftoui(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    assert(op->first->assert_type == LIR_OPERAND_REG);
    assert(op->output->assert_type == LIR_OPERAND_REG);

    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *output = lir_operand_trans_amd64(c, op, op->output);

    int first_size = first->size;
    int output_size = output->size;

    reg_t *output_reg = output->value;
    if (output_size < DWORD) {
        amd64_asm_operand_t *new_output = AMD64_REG(reg_select(output_reg->index, TYPE_UINT32));
        slice_push(operations, AMD64_INST("movzx", new_output, output));
        output = new_output;
    } else if (output_size == DWORD) {
        amd64_asm_operand_t *new_output = AMD64_REG(reg_select(output_reg->index, TYPE_UINT64));
        slice_push(operations, AMD64_INST("movzx", new_output, output));
        output = new_output;
    }

    if (first_size == DWORD) {
        slice_push(operations, AMD64_INST("cvttss2si", output, first));
    } else {
        slice_push(operations, AMD64_INST("cvttsd2si", output, first));
    }

    return operations;
}

/**
 * 有符号整数转浮点数
 * @param c
 * @param op
 * @return
 */
static slice_t *amd64_native_sitof(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    assert(op->output->assert_type == LIR_OPERAND_REG);
    assert(op->first->assert_type == LIR_OPERAND_REG);

    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *output = lir_operand_trans_amd64(c, op, op->output);

    if (first->size < DWORD) {
        reg_t *first_reg = first->value;
        amd64_asm_operand_t *new_first = AMD64_REG(reg_select(first_reg->index, TYPE_UINT32));

        // a signed i8 or i16 is widened with its sign: movzx would make -1234 into 64302
        slice_push(operations, AMD64_INST("movsx", new_first, first));
        first = new_first;
    }

    // 根据输出类型选择指令
    // 先清零目标寄存器，消除 cvtsi2ss/cvtsi2sd 对旧值高位的假依赖
    slice_push(operations, AMD64_INST("xor", output, output));
    if (output->size == DWORD) {
        // cvtsi2ss xmm, reg (int to float)
        slice_push(operations, AMD64_INST("cvtsi2ss", output, first));
    } else {
        // cvtsi2sd xmm, reg (int to double)
        slice_push(operations, AMD64_INST("cvtsi2sd", output, first));
    }

    return operations;
}

/**
 * 无符号整数转浮点数
 * @param c
 * @param op
 * @return
 */
static slice_t *amd64_native_uitof(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    assert(op->first->assert_type == LIR_OPERAND_REG);
    assert(op->output->assert_type == LIR_OPERAND_REG);

    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *output = lir_operand_trans_amd64(c, op, op->output);
    reg_t *first_reg = first->value;
    int first_size = first->size;

    if (first_size < DWORD) {
        amd64_asm_operand_t *new_first = AMD64_REG(reg_select(first_reg->index, TYPE_UINT32));
        slice_push(operations, AMD64_INST("movzx", new_first, first));
        first = new_first;
    } else if (first_size == DWORD) {
        amd64_asm_operand_t *new_first = AMD64_REG(reg_select(first_reg->index, TYPE_UINT64));
        slice_push(operations, AMD64_INST("movzx", new_first, first));
        first = new_first;
    }

    // 先清零目标寄存器，消除 cvtsi2ss/cvtsi2sd 对旧值高位的假依赖
    slice_push(operations, AMD64_INST("xor", output, output));

    if (first_size <= DWORD) {
        // 32位及以下直接转换
        if (output->size == DWORD) {
            slice_push(operations, AMD64_INST("cvtsi2ss", output, first));
        } else {
            slice_push(operations, AMD64_INST("cvtsi2sd", output, first));
        }
    } else {
        // cvtsi2sd takes a signed number, so one from 2^63 on is converted as its half, and doubled. The bit that the
        // half loses goes into its lowest one, which only the rounding sees
        char *cvt = output->size == DWORD ? "cvtsi2ss" : "cvtsi2sd";
        char *name = dsprintf(".uitof.%d", c->label_count++);
        char *high_ident = local_sym_with_fn(c, dsprintf("%s.high", name));
        char *even_ident = local_sym_with_fn(c, dsprintf("%s.even", name));
        char *end_ident = local_sym_with_fn(c, dsprintf("%s.end", name));

        slice_push(operations, AMD64_INST("test", first, first));
        slice_push(operations, AMD64_INST("jl", AMD64_SYMBOL(high_ident, true)));
        slice_push(operations, AMD64_INST(cvt, output, first));
        slice_push(operations, AMD64_INST("jmp", AMD64_SYMBOL(end_ident, true)));
        slice_push(operations, AMD64_INST("label", AMD64_SYMBOL(high_ident, true)));
        slice_push(operations, AMD64_INST("shr", first, AMD64_UINT8(1)));
        slice_push(operations, AMD64_INST("jae", AMD64_SYMBOL(even_ident, true)));
        slice_push(operations, AMD64_INST("or", first, amd64_alu_imm(first, AMD64_UINT32(1))));
        slice_push(operations, AMD64_INST("label", AMD64_SYMBOL(even_ident, true)));
        slice_push(operations, AMD64_INST(cvt, output, first));
        slice_push(operations, AMD64_INST("add", output, output));
        slice_push(operations, AMD64_INST("label", AMD64_SYMBOL(end_ident, true)));
    }

    return operations;
}

static slice_t *amd64_native_sext(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    assert(op->output->assert_type == LIR_OPERAND_REG);

    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *output = lir_operand_trans_amd64(c, op, op->output);

    slice_push(operations, AMD64_INST("movsx", output, first));
    return operations;
}

static slice_t *amd64_native_zext(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    assert(op->output->assert_type == LIR_OPERAND_REG);

    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *output = lir_operand_trans_amd64(c, op, op->output);

    slice_push(operations, AMD64_INST("movzx", output, first));

    return operations;
}


// o is the integer register reg, or memory at an address it makes
static bool amd64_names_reg(lir_operand_t *o, reg_t *reg) {
    if (o->assert_type == LIR_OPERAND_REG) {
        reg_t *r = o->value;
        return (r->flag & FLAG(LIR_FLAG_ALLOC_INT)) && r->index == reg->index;
    }
    if (o->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
        lir_indirect_addr_t *addr = o->value;
        return (addr->base && amd64_names_reg(addr->base, reg)) || (addr->index && amd64_names_reg(addr->index, reg));
    }
    return false;
}

// result = foo > bar
// lir GT foo,bar => result // foo GT bar // foo > bar // foo - bar > 0
//  foo(dst) - bar(src)
static slice_t *amd64_native_scc(closure_t *c, lir_op_t *op) {
    assert(op->first->assert_type == LIR_OPERAND_REG || op->second->assert_type == LIR_OPERAND_REG ||
           op->second->assert_type == LIR_OPERAND_IMM);
    slice_t *operations = slice_new();

    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *second = lir_operand_trans_amd64(c, op, op->second);
    amd64_asm_operand_t *result = lir_operand_trans_amd64(c, op, op->output);
    assert(result->size == BYTE);

    // setcc writes a byte: the register is cleared first, not to wait for what it held before
    reg_t *out = op->output->assert_type == LIR_OPERAND_REG ? op->output->value : NULL;
    if (out && !c->in_asm && !amd64_names_reg(op->first, out) && !amd64_names_reg(op->second, out)) {
        amd64_asm_operand_t *whole = AMD64_REG(reg_select(out->index, TYPE_UINT32));
        slice_push(operations, AMD64_INST("xor", whole, whole));
    }

    // cmp dst, src 也就是 dst - src 的结果
    slice_push(operations, AMD64_INST("cmp", first, amd64_alu_imm(first, second)));

    char *asm_code;
    if (amd64_is_integer_operand(op->first)) {
        asm_code = asm_setcc_integer_trans[op->code];
    } else {
        asm_code = asm_setcc_float_trans[op->code];
    }

    assertf(asm_code, "not found op_code map asm_code");
    slice_push(operations, AMD64_INST(asm_code, result));

    // a NaN sets ZF as equal operands do, and PF, which only a NaN sets. A mov leaves the flags alone
    if (!amd64_is_integer_operand(op->first) && (op->code == LIR_OPCODE_SEE || op->code == LIR_OPCODE_SNE)) {
        char *ordered = local_sym_with_fn(c, dsprintf(".ordered.%d", c->float_eq_count++));
        slice_push(operations, AMD64_INST("jnp", AMD64_SYMBOL(ordered, true)));
        slice_push(operations, AMD64_INST("mov", result, AMD64_UINT8(op->code == LIR_OPCODE_SNE)));
        slice_push(operations, AMD64_INST("label", AMD64_SYMBOL(ordered, true)));
    }

    return operations;
}


// sqrtss or sqrtsd, by the size of the registers
static slice_t *amd64_native_fmath(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *result = lir_operand_trans_amd64(c, op, op->output);
    slice_push(operations, AMD64_INST("fsqrt", result, first));
    return operations;
}

// minss or maxss, minsd or maxsd by the size of the registers, out = first < second (>) ? first : second
// first is the output, amd64_lower_ternary made it so
static slice_t *amd64_native_fminmax(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    amd64_asm_operand_t *second = lir_operand_trans_amd64(c, op, op->second);
    amd64_asm_operand_t *result = lir_operand_trans_amd64(c, op, op->output);
    assert(!asm_operand_equal(second, result));
    slice_push(operations, AMD64_INST(op->code == LIR_OPCODE_FMIN ? "fmin" : "fmax", result, second));
    return operations;
}

static char *amd64_jcc_inverse(char *name);

// the register of the same index that cmov takes: cmov has no byte form, a narrower value moves in 4 bytes
static amd64_asm_operand_t *amd64_cmov_reg(lir_operand_t *o, uint8_t size) {
    return AMD64_REG(reg_select(((reg_t *) o->value)->index, size == QWORD ? TYPE_UINT64 : TYPE_UINT32));
}

/**
 * SELECT a, b, t, f -> out: cmp a, b; mov out, f; cmovcc out, t, cc the jump of the branch it replaced. The compare
 * comes first, out may have the register of a or b; out in the register of t takes f where the jump would not go
 */
static slice_t *amd64_native_select(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    slice_t *args = op->first->value;
    amd64_asm_operand_t *a = lir_operand_trans_amd64(c, op, args->take[0]);
    amd64_asm_operand_t *b = lir_operand_trans_amd64(c, op, args->take[1]);
    char *jump = amd64_is_integer_operand(args->take[0]) ? asm_bcc_integer_trans[op->cond]
                                                         : asm_bcc_float_trans[op->cond];
    assert(jump);
    slice_push(operations, AMD64_INST("cmp", a, amd64_alu_imm(a, b)));

    reg_t *out = op->output->value;
    amd64_asm_operand_t *dst = amd64_cmov_reg(op->output, out->size);
    amd64_asm_operand_t *t = amd64_cmov_reg(args->take[2], out->size);
    amd64_asm_operand_t *f = amd64_cmov_reg(args->take[3], out->size);
    if (asm_operand_equal(dst, t)) {
        slice_push(operations, AMD64_INST(str_connect("cmov", amd64_jcc_inverse(jump) + 1), dst, f));
        return operations;
    }
    asm_mov(operations, op, dst, f);
    slice_push(operations, AMD64_INST(str_connect("cmov", jump + 1), dst, t));
    return operations;
}

static slice_t *amd64_native_label(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    lir_symbol_label_t *label_operand = op->output->value;
    slice_push(operations, AMD64_INST("label", AMD64_SYMBOL(label_operand->ident, label_operand->is_local)));
    return operations;
}

/**
 * 形参的处理已经在 lower 阶段完成，这里只需要做一下 rsp 保存等栈帧工作即可
 * @param c
 * @param op
 * @return
 */
static bool amd64_reg_is_float(reg_t *reg) {
    return (reg->flag & FLAG(LIR_FLAG_ALLOC_FLOAT)) != 0;
}

// the Microsoft x64 nonvolatile registers the allocator hands out: rbx, rsi, rdi, r12-r15 and xmm6-xmm15
static bool amd64_windows_gp_is_nonvolatile(uint8_t index) {
    return index == rbx->index || index == rsi->index || index == rdi->index ||
           (index >= r12->index && index <= r15->index);
}

/*
 * linear_posthandle discovers callee-saved registers through DEF flags on
 * physical-register descriptors. Variables acquire their physical registers
 * after those flags were attached, so allocator-selected registers can be
 * absent from c->callee_saved. Rebuild the Win64 save set from final LIR.
 *
 * This is an ABI save/restore requirement, not GC root discovery: a function
 * that modifies a Microsoft x64 nonvolatile register must restore its caller's
 * value even when that register does not contain a managed pointer.
 */
static void amd64_windows_collect_callee_saved(closure_t *c) {
    bool gp_seen[16] = {false};
    bool xmm_seen[16] = {false};
    slice_t *saved = slice_new();

    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        linked_node *current = linked_first(block->operations);
        while (current->value != NULL) {
            lir_op_t *op = current->value;
            slice_t *operands = extract_all_operands(op, FLAG(LIR_OPERAND_REG));
            for (int j = 0; j < operands->count; ++j) {
                lir_operand_t *operand = operands->take[j];
                reg_t *reg = operand->value;
                // zmm16..zmm31 of x86-64-v4 are volatile
                if (reg->index > 15) {
                    continue;
                }

                if (amd64_reg_is_float(reg)) {
                    if (reg->index >= xmm6->index && reg->index <= xmm15->index &&
                        !xmm_seen[reg->index]) {
                        xmm_seen[reg->index] = true;
                        slice_push(saved, reg_select(reg->index, TYPE_FLOAT64));
                    }
                } else if (amd64_windows_gp_is_nonvolatile(reg->index) &&
                           !gp_seen[reg->index]) {
                    gp_seen[reg->index] = true;
                    slice_push(saved, reg_select(reg->index, TYPE_UINT64));
                }
            }
            slice_free(operands);
            current = current->succ;
        }
    }

    slice_free(c->callee_saved);
    c->callee_saved = saved;
}

static reg_t *amd64_windows_saved_reg(reg_t *reg) {
    if (amd64_reg_is_float(reg)) {
        return reg_select(reg->index, TYPE_FLOAT64);
    }
    return reg_select(reg->index, TYPE_UINT64);
}

static int64_t amd64_windows_discovered_save_offset(closure_t *c, int target_index) {
    int64_t offset = c->call_stack_max_offset;
    for (int i = 0; i < c->callee_saved->count; ++i) {
        reg_t *reg = c->callee_saved->take[i];
        if (amd64_reg_is_float(reg)) {
            offset = align_up(offset, OWORD);
        }
        if (i == target_index) {
            return offset;
        }
        offset += amd64_reg_is_float(reg) ? OWORD : QWORD;
    }
    return offset;
}

static int64_t amd64_windows_save_end(closure_t *c) {
    if (c->callee_saved->count == 0) {
        return c->call_stack_max_offset;
    }
    int last = c->callee_saved->count - 1;
    reg_t *reg = c->callee_saved->take[last];
    return amd64_windows_discovered_save_offset(c, last) +
           (amd64_reg_is_float(reg) ? OWORD : QWORD);
}

static int64_t amd64_windows_tls_scratch_offset(closure_t *c) {
    return amd64_windows_save_end(c);
}

static void amd64_windows_plan_u16(uint8_t *dst, uint16_t value) {
    dst[0] = (uint8_t) value;
    dst[1] = (uint8_t) (value >> 8);
}

static void amd64_windows_plan_u32(uint8_t *dst, uint32_t value) {
    dst[0] = (uint8_t) value;
    dst[1] = (uint8_t) (value >> 8);
    dst[2] = (uint8_t) (value >> 16);
    dst[3] = (uint8_t) (value >> 24);
}

static void amd64_windows_plan_entry(amd64_windows_unwind_plan_action_t *entry,
                                     uint8_t kind, uint8_t reg, uint16_t flags,
                                     uint32_t stack_offset) {
    entry->kind = kind;
    entry->reg = reg;
    amd64_windows_plan_u16(entry->flags_le, flags);
    amd64_windows_plan_u32(entry->stack_offset_or_allocation_size_le, stack_offset);
}

/**
 * Publish an abstract unwind plan as a compiler-private COFF data symbol.
 * The Windows object writer consumes symbols named
 * `__nax_unwind_plan$<function>` and emits the corresponding associative
 * .xdata/.pdata records instead of copying the plan into ordinary .data.
 *
 * Wire format (little endian), version 1:
 *   0  char[4] "NWU1"
 *   4  u16 header_size (=20)
 *   6  u16 action_count
 *   8  u32 frame_size
 *  12  u32 outgoing_call_area_size
 *  16  u8  frame_register (RBP=5)
 *  17  u8  flags (bit 0: allocation uses __chkstk)
 *  18  u16 reserved
 *  20  action[action_count]
 *
 * Each eight-byte action is {u8 kind, u8 register, u16 flags,
 * u32 stack_offset_or_allocation_size}. Code offsets are deliberately filled
 * by the COFF writer after instruction encoding; this plan supplies the
 * semantic operations and fixed stack offsets which cannot be reconstructed
 * reliably from bytes alone.
 */
static void amd64_windows_emit_unwind_plan(closure_t *c, uint32_t frame_size) {
    assertf(c->callee_saved->count <= UINT16_MAX - 5,
            "too many windows unwind actions: %d", c->callee_saved->count);
    assertf(c->call_stack_max_offset >= 0 &&
                    (uint64_t) c->call_stack_max_offset <= UINT32_MAX,
            "windows outgoing call area is too large: %ld", c->call_stack_max_offset);
    uint16_t action_count = (uint16_t) (3 + c->callee_saved->count);
    size_t plan_size = AMD64_WINDOWS_UNWIND_PLAN_HEADER_SIZE +
                       (size_t) action_count * AMD64_WINDOWS_UNWIND_PLAN_ACTION_SIZE;
    uint8_t *plan = mallocz(plan_size);
    amd64_windows_unwind_plan_header_t *header =
            (amd64_windows_unwind_plan_header_t *) plan;
    memcpy(header->magic, AMD64_WINDOWS_UNWIND_PLAN_MAGIC,
           AMD64_WINDOWS_UNWIND_PLAN_MAGIC_SIZE);
    amd64_windows_plan_u16(header->header_size_le,
                           AMD64_WINDOWS_UNWIND_PLAN_HEADER_SIZE);
    amd64_windows_plan_u16(header->action_count_le, action_count);
    amd64_windows_plan_u32(header->frame_size_le, frame_size);
    amd64_windows_plan_u32(header->outgoing_call_area_size_le,
                           (uint32_t) c->call_stack_max_offset);
    header->frame_register = rbp->index;
    header->flags = frame_size >= 4096 ? AMD64_WINDOWS_UNWIND_PLAN_FLAG_CHKSTK : 0;

    amd64_windows_unwind_plan_action_t *entry =
            (amd64_windows_unwind_plan_action_t *) (plan + AMD64_WINDOWS_UNWIND_PLAN_HEADER_SIZE);
    amd64_windows_plan_entry(entry, AMD64_WINDOWS_UNWIND_PUSH_NONVOL, rbp->index, 0, 0);
    ++entry;
    amd64_windows_plan_entry(entry, AMD64_WINDOWS_UNWIND_ALLOC, 0,
                             frame_size >= 4096
                                     ? AMD64_WINDOWS_UNWIND_ACTION_FLAG_CHKSTK
                                     : 0,
                             frame_size);
    ++entry;
    amd64_windows_plan_entry(entry, AMD64_WINDOWS_UNWIND_SET_FPREG, rbp->index, 0,
                             frame_size);
    ++entry;
    for (int i = 0; i < c->callee_saved->count; ++i) {
        reg_t *reg = c->callee_saved->take[i];
        uint8_t kind = amd64_reg_is_float(reg) ? AMD64_WINDOWS_UNWIND_SAVE_XMM128
                                               : AMD64_WINDOWS_UNWIND_SAVE_NONVOL;
        amd64_windows_plan_entry(entry, kind, reg->index, 0,
                                 (uint32_t) amd64_windows_discovered_save_offset(c, i));
        ++entry;
    }

    asm_global_symbol_t *symbol = NEW(asm_global_symbol_t);
    symbol->name = dsprintf(AMD64_WINDOWS_UNWIND_PLAN_PREFIX "%s", c->linkident);
    symbol->size = plan_size;
    symbol->value = plan;
    slice_push(c->asm_symbols, symbol);
}

static slice_t *amd64_windows_native_fn_begin(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    int64_t local_size = c->stack_offset;
    if (c->call_stack_max_offset < 32) {
        // Every emitted function contains the safepoint slow-path call, so it
        // needs a home area even if the source function is otherwise a leaf.
        c->call_stack_max_offset = 32;
    }

    /* The COFF adapter expands a Windows TLS memory operand into the implicit
       TLS lookup sequence. It uses two fixed spill slots to preserve the
       selected scratch registers without changing RSP in the function body,
       which keeps the normal Windows unwind recipe valid at every PC. */
    int64_t frame_size = align_up(
            local_size + amd64_windows_tls_scratch_offset(c) + 2 * QWORD,
            AMD64_STACK_ALIGN_SIZE);
    assertf(frame_size >= 0 && (uint64_t) frame_size <= UINT32_MAX,
            "windows x64 stack frame is too large: %ld", frame_size);

    // This deliberately uses one contiguous, fixed-size prologue. A PE
    // backend can describe PUSH_NONVOL(RBP), ALLOC_*, SET_FPREG and the fixed
    // register-save offsets directly in UNWIND_INFO. Keep any future prologue
    // changes synchronized with the .xdata emitter.
    slice_push(operations, AMD64_INST("push", AMD64_REG(rbp)));
    if (frame_size >= 4096) {
        // __chkstk is a compiler-runtime helper with a special prologue ABI:
        // RAX carries the allocation size and the helper probes each guard
        // page without changing RSP. It is intentionally called before the
        // final allocation and does not require a normal shadow area.
        slice_push(operations, AMD64_INST("mov", AMD64_REG(rax), AMD64_UINT64(frame_size)));
        slice_push(operations, AMD64_INST("call", AMD64_SYMBOL("__chkstk", false)));
        slice_push(operations, AMD64_INST("sub", AMD64_REG(rsp), AMD64_REG(rax)));
    } else if (frame_size != 0) {
        amd64_asm_operand_t *rsp_operand = AMD64_REG(rsp);
        slice_push(operations, AMD64_INST("sub", rsp_operand, amd64_alu_imm(rsp_operand, AMD64_UINT32(frame_size))));
    }
    slice_push(operations,
               AMD64_INST("lea", AMD64_REG(rbp),
                          SIB_REG(rsp, NULL, 0, frame_size, QWORD)));

    for (int i = 0; i < c->callee_saved->count; ++i) {
        reg_t *reg = amd64_windows_saved_reg(c->callee_saved->take[i]);
        int64_t save_offset = amd64_windows_discovered_save_offset(c, i);
        if (amd64_reg_is_float(reg)) {
            slice_push(operations,
                       AMD64_INST("movxmm128", SIB_REG(rsp, NULL, 0, save_offset, QWORD),
                                  AMD64_REG(reg)));
        } else {
            slice_push(operations,
                       AMD64_INST("mov", SIB_REG(rsp, NULL, 0, save_offset, QWORD), AMD64_REG(reg)));
        }
    }

    // GC metadata describes local stack slots from RBP downwards. Explicitly
    // grow zero bits for outgoing arguments, non-pointer saves, and padding.
    uint64_t bits_start = (uint64_t) local_size / POINTER_SIZE;
    uint64_t bits_end = (uint64_t) frame_size / POINTER_SIZE;
    for (uint64_t i = bits_start; i < bits_end; ++i) {
        bitmap_grow_set(c->stack_gc_bits, i, 0);
    }

    amd64_windows_emit_unwind_plan(c, (uint32_t) frame_size);
    c->stack_offset = frame_size;
    return operations;
}

static slice_t *amd64_native_fn_begin(closure_t *c, lir_op_t *op) {
    if (c->fndef->is_naked) {
        return slice_new();
    }

    if (BUILD_OS == OS_WINDOWS) {
        return amd64_windows_native_fn_begin(c, op);
    }

    slice_t *operations = slice_new();

    int64_t offset = c->stack_offset;
    offset += c->call_stack_max_offset;

    // callee-saved 寄存器占用的栈空间
    int64_t callee_saved_size = c->callee_saved->count * QWORD;
    offset += callee_saved_size;

    // 进行最终的对齐, linux amd64 中栈一般都是是按 16byte 对齐的
    offset = align_up(offset, AMD64_STACK_ALIGN_SIZE);

    slice_push(operations, AMD64_INST("push", AMD64_REG(rbp))); // push 会移动 rsp 至臻，所以不需要再次处理
    slice_push(operations, AMD64_INST("mov", AMD64_REG(rbp), AMD64_REG(rsp))); // 保存栈指针
    if (offset != 0) {
        // offset 范围处理
        amd64_asm_operand_t *rsp_operand = AMD64_REG(rsp);
        slice_push(operations, AMD64_INST("sub", rsp_operand, amd64_alu_imm(rsp_operand, AMD64_UINT32(offset))));
    }

    // 保存 callee-saved 寄存器
    // into the frame above the outgoing arguments, the offset counts them already: rsp stays where every
    // slot expects it and stays 16 byte aligned
    for (int i = 0; i < c->callee_saved->count; ++i) {
        reg_t *saved = c->callee_saved->take[i];
        assertf(!amd64_reg_is_float(saved),
                "SysV AMD64 does not preserve scalar XMM registers");
        reg_t *reg = reg_select(saved->index, TYPE_UINT64);
        int64_t save_offset = c->call_stack_max_offset + i * QWORD;
        slice_push(operations, AMD64_INST("mov", SIB_REG(rsp, NULL, 0, save_offset, QWORD), AMD64_REG(reg)));
    }

    //    c->stack_offset = offset;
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


/**
 * 拼接在函数尾部，实现结尾块自然退出。
 * 齐操作和 fn begin 相反
 * @param c
 * @return
 */
slice_t *amd64_native_return(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    // #naked asm has no frame to take down, JMP f goes there instead
    if (c->fndef->is_naked) {
        slice_push(operations, op->output ? AMD64_INST("jmp", lir_operand_trans_amd64(c, op, op->output))
                                          : AMD64_INST("ret"));
        return operations;
    }

    // the caller may run SSE code, the upper halves a ymm or zmm left are cleared first
    if (c->asm_wide_vector) {
        slice_push(operations, AMD64_INST("vzeroupper"));
    }

    if (BUILD_OS == OS_WINDOWS) {
        for (int i = c->callee_saved->count - 1; i >= 0; --i) {
            int64_t save_offset = amd64_windows_discovered_save_offset(c, i);
            reg_t *reg = amd64_windows_saved_reg(c->callee_saved->take[i]);
            if (amd64_reg_is_float(reg)) {
                slice_push(operations,
                           AMD64_INST("movxmm128", AMD64_REG(reg),
                                      SIB_REG(rsp, NULL, 0, save_offset, QWORD)));
            } else {
                slice_push(operations,
                           AMD64_INST("mov", AMD64_REG(reg),
                                      SIB_REG(rsp, NULL, 0, save_offset, QWORD)));
            }
        }

        if (c->stack_offset != 0) {
            amd64_asm_operand_t *rsp_operand = AMD64_REG(rsp);
            slice_push(operations, AMD64_INST("add", rsp_operand, amd64_alu_imm(rsp_operand, AMD64_UINT32(c->stack_offset))));
        }
        slice_push(operations, AMD64_INST("pop", AMD64_REG(rbp)));
        slice_push(operations, AMD64_INST("ret"));
        return operations;
    }

    // 恢复 callee-saved 寄存器
    for (int i = 0; i < c->callee_saved->count; ++i) {
        reg_t *saved = c->callee_saved->take[i];
        assertf(!amd64_reg_is_float(saved),
                "SysV AMD64 does not preserve scalar XMM registers");
        reg_t *reg = reg_select(saved->index, TYPE_UINT64);
        int64_t save_offset = c->call_stack_max_offset + i * QWORD;
        slice_push(operations, AMD64_INST("mov", AMD64_REG(reg), SIB_REG(rsp, NULL, 0, save_offset, QWORD)));
    }

    //    slice_push(operations, AMD64_INST("mov", AMD64_REG(rsp), AMD64_REG(rbp)));
    if (c->stack_offset != 0) {
        amd64_asm_operand_t *rsp_operand = AMD64_REG(rsp);
        slice_push(operations, AMD64_INST("add", rsp_operand, amd64_alu_imm(rsp_operand, AMD64_UINT32(c->stack_offset))));
    }
    slice_push(operations, AMD64_INST("pop", AMD64_REG(rbp)));
    slice_push(operations, AMD64_INST("ret"));
    return operations;
}


static slice_t *amd64_native_fn_end(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    if (lir_returns_at_end(c)) {
        operations = amd64_native_return(c, op);
    }

    if (!c->fndef->is_x) {
        // a stub for each safepoint
        for (int i = 0; i < c->safepoint_count; ++i) {
            char *preempt_ident = safepoint_sym_with_fn(c, ".preempt", i);
            slice_push(operations, AMD64_INST("label", AMD64_SYMBOL(preempt_ident, true)));
            slice_push(operations, AMD64_INST("call", AMD64_SYMBOL(ASSIST_PREEMPT_YIELD_IDENT, false)));

            char *safepoint_ident = safepoint_sym_with_fn(c, ".sp.end", i);
            slice_push(operations, AMD64_INST("jmp", AMD64_SYMBOL(safepoint_ident, true)));
        }
    }


    return operations;
}

/**
 * examples:
 * lea imm(string_ref), reg
 * lea var,  reg
 * @param c
 * @param op
 * @return
 */
static slice_t *amd64_native_lea(closure_t *c, lir_op_t *op) {
    assert(op->output->assert_type == LIR_OPERAND_REG);

    slice_t *operations = slice_new();

    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);
    amd64_asm_operand_t *result = lir_operand_trans_amd64(c, op, op->output);

    // lea 取的是 first 的地址，amd64 下一定是 8byte
    first->size = QWORD;

    // a * 8 + 1 of a smaller integer is a lea too (peephole_lea_fusion). There is none to 1 or 2 bytes, whose register
    // may hold anything above them
    if (result->size < DWORD) {
        result = AMD64_REG(reg_select(((reg_t *) result->value)->index, TYPE_UINT32));
    }

    slice_push(operations, AMD64_INST("lea", result, first));
    return operations;
}

/**
 * 通用的条件分支指令处理函数
 * @param c
 * @param op
 * @return
 */
static slice_t *amd64_native_bcc(closure_t *c, lir_op_t *op) {
    assert(op->output->assert_type == LIR_OPERAND_SYMBOL_LABEL);
    assert(op->first->assert_type == LIR_OPERAND_REG || op->second->assert_type == LIR_OPERAND_REG ||
           op->second->assert_type == LIR_OPERAND_IMM);

    slice_t *operations = slice_new();

    // 比较 first 是否等于 second，如果相等就跳转到 result label
    amd64_asm_operand_t *first = lir_operand_trans_amd64(c, op, op->first);

    amd64_asm_operand_t *second = lir_operand_trans_amd64(c, op, op->second);

    amd64_asm_operand_t *result = lir_operand_trans_amd64(c, op, op->output);

    // cmp 指令比较
    slice_push(operations, AMD64_INST("cmp", first, amd64_alu_imm(first, second)));

    char *asm_code = NULL;
    if (amd64_is_integer_operand(op->first)) {
        asm_code = asm_bcc_integer_trans[op->code];
    } else {
        asm_code = asm_bcc_float_trans[op->code];
    }
    assert(asm_code);

    // a NaN sets ZF as equal operands do, and PF, which only a NaN sets: it is not equal
    bool float_cmp = !amd64_is_integer_operand(op->first);
    if (float_cmp && op->code == LIR_OPCODE_BEE) {
        char *unordered = local_sym_with_fn(c, dsprintf(".unordered.%d", c->float_eq_count++));
        slice_push(operations, AMD64_INST("jp", AMD64_SYMBOL(unordered, true)));
        slice_push(operations, AMD64_INST(asm_code, result));
        slice_push(operations, AMD64_INST("label", AMD64_SYMBOL(unordered, true)));
        return operations;
    }

    // 添加条件跳转指令
    slice_push(operations, AMD64_INST(asm_code, result));
    if (float_cmp && op->code == LIR_OPCODE_BNE) {
        slice_push(operations, AMD64_INST("jp", lir_operand_trans_amd64(c, op, op->output)));
    }

    return operations;
}


static slice_t *amd64_native_safepoint(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();

    slice_push(operations,
               AMD64_INST("cmp", SIB_REG(r14, NULL, 0, 0, QWORD), AMD64_UINT8(0)));

    int sp_index = c->safepoint_count++;
    char *preempt_ident = safepoint_sym_with_fn(c, ".preempt", sp_index);
    slice_push(operations, AMD64_INST("jne", AMD64_SYMBOL(preempt_ident, true)));

    char *safepoint_ident = safepoint_sym_with_fn(c, ".sp.end", sp_index);
    slice_push(operations, AMD64_INST("label", AMD64_SYMBOL(safepoint_ident, true)));

    // je 如何跳过 当前指令 和 call rel32 指令
    // je 跳过 call rel32 指令
    //    slice_push(operations, AMD64_INST("je", AMD64_UINT8(5))); // 5字节(call)
    //    slice_push(operations, AMD64_INST("call", AMD64_SYMBOL(ASSIST_PREEMPT_YIELD_IDENT, false)));

    return operations;
}


// [base + disp] of 16 bytes, rsp and r12 as a base need a sib byte (see lir_operand_trans_amd64)
static amd64_asm_operand_t *amd64_memcpy_mem(reg_t *base, int64_t disp) {
    if (base->index == rsp->index || base->index == r12->index) {
        return SIB_REG(base, NULL, 0, disp, OWORD);
    }
    return DISP_REG(base, disp, OWORD);
}

/**
 * MEMCPY (dst, src[, count]) -> data, #n, the same shape as arm64_native_memcpy:
 *
 *   n <= 256:  movups data, [src + o]; movups [dst + o], data     for each whole 16 bytes
 *   n > 256:   count = n / 64, set before the op
 *           L: movups data, [src + o]; movups [dst + o], data     o = 0, 16, 32, 48
 *              add src, 64; add dst, 64; sub count, 1; jne L      a taken jump each 64 bytes, as glibc's memcpy
 *              the 0..63 bytes left as n <= 256 copies them
 *              sub src, done; sub dst, done                         src and dst are inputs, give them back
 *
 * The 1..15 bytes left are one more 16 byte copy that ends at n, overlapping bytes already copied. The flags are
 * clobbered, which is fine: no flags live across two lir ops on amd64 (a compare and its jcc/setcc are one op).
 */
static slice_t *amd64_native_memcpy(closure_t *c, lir_op_t *op) {
    slice_t *operations = slice_new();
    slice_t *inputs = op->first->value;
    reg_t *dst = reg_select(((reg_t *) ((lir_operand_t *) inputs->take[0])->value)->index, TYPE_UINT64);
    reg_t *src = reg_select(((reg_t *) ((lir_operand_t *) inputs->take[1])->value)->index, TYPE_UINT64);
    amd64_asm_operand_t *data = AMD64_REG(((reg_t *) op->output->value));
    int64_t size = (int64_t) ((lir_imm_t *) op->addend->value)->uint_value;
    assert(size >= 16);
    char *mov = amd64_vector_mov(c);

    if (dst->index == src->index) {
        return operations;
    }

    int64_t done = 0;
    if (size <= LIR_MEMCPY_UNROLL_MAX) {
        for (; done + 16 <= size; done += 16) {
            slice_push(operations, AMD64_INST(mov, data, amd64_memcpy_mem(src, done)));
            slice_push(operations, AMD64_INST(mov, amd64_memcpy_mem(dst, done), data));
        }
        if (done < size) {
            slice_push(operations, AMD64_INST(mov, data, amd64_memcpy_mem(src, size - 16)));
            slice_push(operations, AMD64_INST(mov, amd64_memcpy_mem(dst, size - 16), data));
        }
        return operations;
    }

    char *loop_ident = local_sym_with_fn(c, dsprintf(".memcpy.%d", c->memcpy_count++));
    amd64_asm_operand_t *count = AMD64_REG(reg_select(((reg_t *) ((lir_operand_t *) inputs->take[2])->value)->index, TYPE_UINT64));
    amd64_asm_operand_t *src_operand = AMD64_REG(src);
    amd64_asm_operand_t *dst_operand = AMD64_REG(dst);

    int64_t step = lir_memcpy_step();
    done = size / step * step;
    slice_push(operations, AMD64_INST("label", AMD64_SYMBOL(loop_ident, true)));
    for (int64_t o = 0; o < step; o += 16) {
        slice_push(operations, AMD64_INST(mov, data, amd64_memcpy_mem(src, o)));
        slice_push(operations, AMD64_INST(mov, amd64_memcpy_mem(dst, o), data));
    }
    slice_push(operations, AMD64_INST("add", src_operand, amd64_alu_imm(src_operand, AMD64_UINT32(step))));
    slice_push(operations, AMD64_INST("add", dst_operand, amd64_alu_imm(dst_operand, AMD64_UINT32(step))));
    slice_push(operations, AMD64_INST("sub", count, amd64_alu_imm(count, AMD64_UINT32(1))));
    slice_push(operations, AMD64_INST("jne", AMD64_SYMBOL(loop_ident, true)));

    // the bytes left, counted from where src and dst point now
    int64_t left = size - done;
    int64_t o = 0;
    for (; o + 16 <= left; o += 16) {
        slice_push(operations, AMD64_INST(mov, data, amd64_memcpy_mem(src, o)));
        slice_push(operations, AMD64_INST(mov, amd64_memcpy_mem(dst, o), data));
    }
    if (o < left) {
        slice_push(operations, AMD64_INST(mov, data, amd64_memcpy_mem(src, left - 16)));
        slice_push(operations, AMD64_INST(mov, amd64_memcpy_mem(dst, left - 16), data));
    }

    slice_push(operations, AMD64_INST("sub", src_operand, amd64_alu_imm(src_operand, AMD64_UINT32(done))));
    slice_push(operations, AMD64_INST("sub", dst_operand, amd64_alu_imm(dst_operand, AMD64_UINT32(done))));
    return operations;
}

amd64_native_fn amd64_native_table[] = {
    [LIR_OPCODE_MEMCPY] = amd64_native_memcpy,
    [LIR_OPCODE_CLR] = amd64_native_clr,
    [LIR_OPCODE_VLOAD] = amd64_native_mov,
    [LIR_OPCODE_VSTORE] = amd64_native_mov,
    [LIR_OPCODE_VADD] = amd64_native_vector,
    [LIR_OPCODE_VSUB] = amd64_native_vector,
    [LIR_OPCODE_VMUL] = amd64_native_vector,
    [LIR_OPCODE_VDIV] = amd64_native_vector,
    [LIR_OPCODE_VAND] = amd64_native_vector,
    [LIR_OPCODE_VOR] = amd64_native_vector,
    [LIR_OPCODE_VXOR] = amd64_native_vector,
    [LIR_OPCODE_CLV] = amd64_native_clv,
    [LIR_OPCODE_NOP] = amd64_native_nop,
    [LIR_OPCODE_ASM_NOP] = amd64_native_asm_nop,
    [LIR_OPCODE_RAW_ASM] = amd64_native_raw_asm,
    [LIR_OPCODE_CALL] = amd64_native_call,
    [LIR_OPCODE_RT_CALL] = amd64_native_call,
    [LIR_OPCODE_LABEL] = amd64_native_label,
    [LIR_OPCODE_PUSH] = amd64_native_push,
    [LIR_OPCODE_RETURN] = amd64_native_return,
    [LIR_OPCODE_RET] = amd64_native_nop,
    [LIR_OPCODE_BEE] = amd64_native_bcc,
    [LIR_OPCODE_BNE] = amd64_native_bcc,
    [LIR_OPCODE_BLT] = amd64_native_bcc,
    [LIR_OPCODE_BLE] = amd64_native_bcc,
    [LIR_OPCODE_BGT] = amd64_native_bcc,
    [LIR_OPCODE_BGE] = amd64_native_bcc,
    [LIR_OPCODE_BULT] = amd64_native_bcc,
    [LIR_OPCODE_BULE] = amd64_native_bcc,
    [LIR_OPCODE_BUGT] = amd64_native_bcc,
    [LIR_OPCODE_BUGE] = amd64_native_bcc,
    [LIR_OPCODE_BAL] = amd64_native_bal,

    // 类型扩展
    [LIR_OPCODE_UEXT] = amd64_native_zext,
    [LIR_OPCODE_SEXT] = amd64_native_sext,
    [LIR_OPCODE_TRUNC] = amd64_native_trunc,
    [LIR_OPCODE_FTRUNC] = amd64_native_ftrunc,
    [LIR_OPCODE_FEXT] = amd64_native_fext,
    [LIR_OPCODE_FTOSI] = amd64_native_ftosi,
    [LIR_OPCODE_FTOUI] = amd64_native_ftoui,
    [LIR_OPCODE_SITOF] = amd64_native_sitof,
    [LIR_OPCODE_UITOF] = amd64_native_uitof,
    [LIR_OPCODE_BITCAST] = amd64_native_bitcast,
    [LIR_OPCODE_FSQRT] = amd64_native_fmath,
    [LIR_OPCODE_FMIN] = amd64_native_fminmax,
    [LIR_OPCODE_FMAX] = amd64_native_fminmax,
    [LIR_OPCODE_SELECT] = amd64_native_select,

    [LIR_OPCODE_SAFEPOINT] = amd64_native_safepoint,

    // 一元运算符
    [LIR_OPCODE_NEG] = amd64_native_neg,

    // 位运算
    [LIR_OPCODE_XOR] = amd64_native_xor,
    [LIR_OPCODE_NOT] = amd64_native_not,
    [LIR_OPCODE_OR] = amd64_native_or,
    [LIR_OPCODE_AND] = amd64_native_and,
    [LIR_OPCODE_USHR] = amd64_native_shift,
    [LIR_OPCODE_SSHR] = amd64_native_shift,
    [LIR_OPCODE_USHL] = amd64_native_shift,

    // 算数运算
    [LIR_OPCODE_ADD] = amd64_native_add,
    [LIR_OPCODE_SUB] = amd64_native_sub,
    [LIR_OPCODE_UDIV] = amd64_native_div,
    [LIR_OPCODE_SDIV] = amd64_native_div,
    [AMD64_OPCODE_CQO] = amd64_native_cqo,
    [LIR_OPCODE_MUL] = amd64_native_mul,
    [LIR_OPCODE_UMULH] = amd64_native_mulh,
    [LIR_OPCODE_SMULH] = amd64_native_mulh,
    // 逻辑相关运算符
    [LIR_OPCODE_SGT] = amd64_native_scc,
    [LIR_OPCODE_SGE] = amd64_native_scc,
    [LIR_OPCODE_SLT] = amd64_native_scc,
    [LIR_OPCODE_SLE] = amd64_native_scc,
    [LIR_OPCODE_SEE] = amd64_native_scc,
    [LIR_OPCODE_SNE] = amd64_native_scc,

    [LIR_OPCODE_USLT] = amd64_native_scc,
    [LIR_OPCODE_USLE] = amd64_native_scc,
    [LIR_OPCODE_USGT] = amd64_native_scc,
    [LIR_OPCODE_USGE] = amd64_native_scc,

    [LIR_OPCODE_MOVE] = amd64_native_mov,
    [LIR_OPCODE_LEA] = amd64_native_lea,
    [LIR_OPCODE_FN_BEGIN] = amd64_native_fn_begin,
    [LIR_OPCODE_FN_END] = amd64_native_fn_end,
};

slice_t *amd64_native_op(closure_t *c, lir_op_t *op) {
    amd64_native_fn fn = amd64_native_table[op->code];
    assert(fn && "amd64 native op not support");
    return fn(c, op);
}

static slice_t *amd64_native_block(closure_t *c, basic_block_t *block) {
    slice_t *operations = slice_new();
    c->in_asm = block->is_asm;
    linked_node *current = linked_first(block->operations);
    while (current->value != NULL) {
        lir_op_t *op = current->value;
        slice_concat(operations, amd64_native_op(c, op));
        current = current->succ;
    }
    SLICE_FOR(operations) {
        ((amd64_asm_inst_t *) SLICE_VALUE(operations))->is_asm = block->is_asm;
    }
    return operations;
}

// the label a jmp or a jcc goes to, NULL for any other instruction and one of an asm line
static char *amd64_jump_target(void *inst) {
    amd64_asm_inst_t *a = inst;
    if (a->is_asm || a->name[0] != 'j' || a->count != 1 || a->operands[0]->type != AMD64_ASM_OPERAND_TYPE_SYMBOL) {
        return NULL;
    }
    return ((asm_symbol_t *) a->operands[0]->value)->name;
}

static char *amd64_label(void *inst, bool *local) {
    amd64_asm_inst_t *a = inst;
    if (!str_equal(a->name, "label")) {
        return NULL;
    }
    asm_symbol_t *s = a->operands[0]->value;
    if (local) {
        *local = s->is_local;
    }
    return s->name;
}

static bool amd64_ends(void *inst) {
    amd64_asm_inst_t *a = inst;
    return str_equal(a->name, "jmp") || str_equal(a->name, "ret");
}

// an operand of its own each: the encoder rewrites a symbol operand into its offset
static amd64_asm_inst_t *amd64_inst_copy(amd64_asm_inst_t *a) {
    amd64_asm_inst_t *copy = NEW(amd64_asm_inst_t);
    *copy = *a;
    for (int k = 0; k < a->count; ++k) {
        if (a->operands[k]) {
            copy->operands[k] = NEW(amd64_asm_operand_t);
            *copy->operands[k] = *a->operands[k];
        }
    }
    return copy;
}

static void *amd64_retarget(void *a, void *to) {
    amd64_asm_inst_t *copy = amd64_inst_copy(a);
    *copy->operands[0] = *((amd64_asm_inst_t *) to)->operands[0];
    return copy;
}

// a raw inst that takes a label names it too
static void amd64_refs(void *inst, table_t *refs) {
    amd64_asm_inst_t *a = inst;
    char *label = a->raw ? lir_op_raw_label(a->raw) : NULL;
    if (label) {
        table_incr(refs, label);
    }
    for (int k = 0; k < a->count; ++k) {
        amd64_asm_operand_t *o = a->operands[k];
        if (o && o->type == AMD64_ASM_OPERAND_TYPE_SYMBOL && ((asm_symbol_t *) o->value)->name) {
            table_incr(refs, ((asm_symbol_t *) o->value)->name);
        }
    }
}

// the jcc of the opposite condition, NULL for any other instruction
static char *amd64_jcc_inverse(char *name) {
    static char *pairs[][2] = {{"je", "jne"}, {"jl", "jge"}, {"jle", "jg"}, {"jb", "jae"}, {"jbe", "ja"}, {"js", "jns"}, {"jp", "jnp"}, {"jo", "jno"}};
    for (int i = 0; i < sizeof(pairs) / sizeof(pairs[0]); ++i) {
        if (str_equal(name, pairs[i][0])) {
            return pairs[i][1];
        }
        if (str_equal(name, pairs[i][1])) {
            return pairs[i][0];
        }
    }
    return NULL;
}

static bool amd64_plain_reg(amd64_asm_operand_t *o) {
    return o && o->type == AMD64_ASM_OPERAND_TYPE_REG && (o->size == DWORD || o->size == QWORD);
}

/**
 * jcc L; mov r, s; L: -> cmov(not cc) r, s. Registers of 4 or 8 bytes: cmov has no byte form, and a 4 byte one clears
 * the high half of r as the 4 byte mov does
 */
static void *amd64_select(void *inst, void *move) {
    amd64_asm_inst_t *a = inst;
    amd64_asm_inst_t *m = move;
    char *inverse = amd64_jcc_inverse(a->name);
    if (!inverse || m->is_asm || !str_equal(m->name, "mov") || m->count != 2 || !amd64_plain_reg(m->operands[0]) ||
        !amd64_plain_reg(m->operands[1]) || m->operands[0]->size != m->operands[1]->size) {
        return NULL;
    }
    amd64_asm_inst_t *sel = NEW(amd64_asm_inst_t);
    *sel = *m;
    sel->name = str_connect("cmov", inverse + 1);
    return sel;
}

// a run with a call is not copied: the jump a copy saves is little next to the call
static void *amd64_copy(void *inst) {
    amd64_asm_inst_t *a = inst;
    return a->is_asm || str_equal(a->name, "call") ? NULL : amd64_inst_copy(a);
}

static void *amd64_invert(void *inst, void *jump) {
    amd64_asm_inst_t *a = inst;
    char *inverse = amd64_jcc_inverse(a->name);
    if (!inverse) {
        return NULL;
    }
    amd64_asm_inst_t *copy = amd64_retarget(a, jump);
    copy->name = inverse;
    return copy;
}

static flow_arch_t amd64_flow = {
        .label = amd64_label,
        .target = amd64_jump_target,
        .ends = amd64_ends,
        .retarget = amd64_retarget,
        .refs = amd64_refs,
        .select = amd64_select,
        .copy = amd64_copy,
        .invert = amd64_invert,
};

static bool amd64_zero_imm(amd64_asm_operand_t *o) {
    return (o->type == AMD64_ASM_OPERAND_TYPE_UINT8 && ((asm_uint8_t *) o->value)->value == 0) ||
           (o->type == AMD64_ASM_OPERAND_TYPE_UINT16 && ((asm_uint16_t *) o->value)->value == 0) ||
           (o->type == AMD64_ASM_OPERAND_TYPE_UINT32 && ((asm_uint32_t *) o->value)->value == 0);
}

/**
 * Shorter encodings of the same: mov r64, imm32 of a positive imm is mov r32, imm32, which clears the high half
 * (5 bytes instead of 7), and cmp r, 0 is test r, r, the same flags (CF and OF clear, ZF, SF and PF of r)
 */
static void amd64_shorten(closure_t *c) {
    for (int i = 0; i < c->asm_operations->count; ++i) {
        amd64_asm_inst_t *a = c->asm_operations->take[i];
        if (a->is_asm || a->count != 2 || a->operands[0]->type != AMD64_ASM_OPERAND_TYPE_REG) {
            continue;
        }
        amd64_asm_operand_t *reg = a->operands[0];
        amd64_asm_operand_t *imm = a->operands[1];
        if (str_equal(a->name, "mov") && reg->size == QWORD && imm->type == AMD64_ASM_OPERAND_TYPE_UINT32 &&
            (int32_t) ((asm_uint32_t *) imm->value)->value >= 0) {
            a->operands[0] = AMD64_REG(reg_select(((reg_t *) reg->value)->index, TYPE_UINT32));
        } else if (str_equal(a->name, "cmp") && amd64_zero_imm(imm)) {
            a->name = "test";
            a->operands[1] = reg;
        }
    }
}

static bool amd64_same_reg(amd64_asm_operand_t *a, amd64_asm_operand_t *b) {
    return a->type == AMD64_ASM_OPERAND_TYPE_REG && b->type == AMD64_ASM_OPERAND_TYPE_REG &&
           ((reg_t *) a->value)->index == ((reg_t *) b->value)->index;
}

/**
 * mov a, b; add a, x -> lea a, [b + x], and so for inc, dec and a sub of a constant: one instruction and no move. The
 * flags an add leaves are read by nothing, a compare makes its own
 */
static void amd64_fuse_adds(closure_t *c) {
    slice_t *out = slice_capacity_new(c->asm_operations->count);
    for (int i = 0; i < c->asm_operations->count; ++i) {
        amd64_asm_inst_t *a = c->asm_operations->take[i];
        amd64_asm_inst_t *b = i + 1 < c->asm_operations->count ? c->asm_operations->take[i + 1] : NULL;
        slice_push(out, a);
        if (!b || a->is_asm || !str_equal(a->name, "mov") || a->count != 2 || !amd64_plain_reg(a->operands[0]) ||
            !amd64_plain_reg(a->operands[1]) || b->count < 1 || !amd64_same_reg(a->operands[0], b->operands[0]) ||
            b->operands[0]->size != a->operands[0]->size || amd64_same_reg(a->operands[0], a->operands[1])) {
            continue;
        }
        reg_t *from = reg_select(((reg_t *) a->operands[1]->value)->index, TYPE_UINT64);
        amd64_asm_operand_t *at = NULL;
        int64_t disp = 0;
        amd64_asm_operand_t *x = b->count == 2 ? b->operands[1] : NULL;
        int64_t k = x && x->type == AMD64_ASM_OPERAND_TYPE_UINT8 ? (int8_t) ((asm_uint8_t *) x->value)->value
                    : x && x->type == AMD64_ASM_OPERAND_TYPE_UINT32 ? (int32_t) ((asm_uint32_t *) x->value)->value
                                                                    : 0;
        if (str_equal(b->name, "inc") || str_equal(b->name, "dec")) {
            disp = b->name[0] == 'i' ? 1 : -1;
        } else if (k != 0 && k != INT32_MIN && (str_equal(b->name, "add") || str_equal(b->name, "sub"))) {
            disp = b->name[0] == 'a' ? k : -k;
        } else if (x && str_equal(b->name, "add") && amd64_plain_reg(x) && x->size == a->operands[0]->size &&
                   !amd64_same_reg(x, a->operands[0]) && ((reg_t *) x->value)->index != rsp->index) {
            at = SIB_REG(from, reg_select(((reg_t *) x->value)->index, TYPE_UINT64), 1, 0, QWORD);
        }
        if (disp != 0) {
            // rsp and r12 as the base take a sib byte
            bool sib = from->index == rsp->index || from->index == r12->index;
            at = sib ? SIB_REG(from, NULL, 0, disp, QWORD) : DISP_REG(from, disp, QWORD);
        }
        if (at) {
            amd64_asm_inst_t *lea = amd64_inst_copy(a);
            lea->name = "lea";
            lea->operands[1] = at;
            out->take[out->count - 1] = lea;
            i += 1;
        }
    }
    c->asm_operations = out;
}

/**
 * An "align" goes in front of each loop that holds no other and calls nothing: 16 bytes, as LLVM and GCC align them. The
 * decoded instructions are kept by lines of 32 bytes, a loop of a dozen of them runs up to a half slower across one more
 */
static void amd64_align_loops(closure_t *c) {
    slice_t *ops = c->asm_operations;
    int n = ops->count;
    table_t *labels = table_new(); // name -> 1 + index
    bool *at = calloc(n + 1, sizeof(bool));
    bool any = false;
    int calls = -1; // the last call
    int inner = -1; // the first instruction of the last loop, no loop around it is looked at
    for (int i = 0; i < n; ++i) {
        char *label = amd64_label(ops->take[i], NULL);
        if (label) {
            table_set(labels, label, (void *) (intptr_t) (i + 1));
            continue;
        }
        if (str_equal(((amd64_asm_inst_t *) ops->take[i])->name, "call")) {
            calls = i;
            continue;
        }
        char *target = amd64_jump_target(ops->take[i]);
        intptr_t start = target ? (intptr_t) table_get(labels, target) : 0;
        if (start == 0 || start - 1 < calls || (inner > start - 1)) {
            continue;
        }
        inner = (int) start - 1;
        int first = inner;
        while (first > 0 && amd64_label(ops->take[first - 1], NULL)) {
            first--;
        }
        // the label of the function itself stays first
        if (first > 0) {
            at[first] = true;
            any = true;
        }
    }
    if (any) {
        slice_t *out = slice_capacity_new(n + 4);
        for (int i = 0; i < n; ++i) {
            if (at[i]) {
                amd64_asm_inst_t *align = NEW(amd64_asm_inst_t);
                align->name = "align";
                slice_push(out, align);
            }
            slice_push(out, ops->take[i]);
        }
        c->asm_operations = out;
        c->aligned = true;
    }
    table_free(labels);
    free(at);
}

void amd64_native(closure_t *c) {
    assert(c->module);

    if (BUILD_OS == OS_WINDOWS) {
        amd64_windows_collect_callee_saved(c);
    }

    // 遍历 block
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        slice_concat(c->asm_operations, amd64_native_block(c, block));
    }

    if (!c->fndef->is_asm && !c->fndef->is_naked) {
        flow_thread_branches(&amd64_flow, c->asm_operations);
        c->asm_operations = flow_drop_unreachable(&amd64_flow, c->asm_operations);
        c->asm_operations = flow_invert_branches(&amd64_flow, c->asm_operations);
        // the runs the copies replace go after them
        c->asm_operations = flow_tail_dup(&amd64_flow, c->asm_operations);
        c->asm_operations = flow_drop_unreachable(&amd64_flow, c->asm_operations);
        c->asm_operations = flow_invert_branches(&amd64_flow, c->asm_operations);
        amd64_fuse_adds(c);
        c->asm_operations = flow_select_moves(&amd64_flow, c->asm_operations);
        amd64_shorten(c);
        amd64_align_loops(c);
    }
}
