#include "riscv64_abi.h"
#include "src/register/arch/riscv64.h"

/**
 * 递归分析结构体字段，确定传递方式
 * rc[0]: 寄存器数量，-1 表示不能通过寄存器传递
 * rc[1], rc[2]: 分别表示两个寄存器类型 (RC_INT 或 RC_FLOAT)
 * fieldofs[1], fieldofs[2]: 字段偏移和类型信息
 */
static void reg_pass_rec(type_t *type, int *rc, int *field_offset, int offset) {
    if (type->kind == TYPE_UNION || type->kind == TYPE_TAGGED_UNION) {
        rc[0] = -1; // a union is never flattened, it is passed as integers whichever member it holds
    } else if (is_abi_struct_like(*type)) {
        // 遍历 struct-like 类型的元素进行分类
        list_t *elements = type->abi_struct;
        assert(elements != NULL);

        for (int i = 0; i < elements->length; i++) {
            type_t *elem = (type_t *) ct_list_value(elements, i);
            type_t element_type = *elem;
            uint16_t element_size = element_type.storage_size;
            uint16_t element_align = element_type.align;
            offset = align_up(offset, element_align);
            reg_pass_rec(&element_type, rc, field_offset, offset);

            if (rc[0] < 0) {
                break; // 如果已经不能通过寄存器传递，提前退出
            }

            offset += element_size;
        }
    } else if (type->kind == TYPE_ARR) {
        // 数组处理：小数组可能通过寄存器传递
        if (type->array->length < 0 || type->array->length > 2) {
            rc[0] = -1; // 无法通过寄存器进行参数传递
        } else {
            // 小数组处理
            type_t element_type = type->array->element_type;
            uint8_t element_size = element_type.storage_size;
            // 对数组元素进行分析
            reg_pass_rec(&element_type, rc, field_offset, offset);

            // 如果 rc[0] > 2 表示单个数组元素需要超过 2 个寄存器， 表示无法通过寄存器传递
            // 如果 rc[0] == 2 && type->array->length > 1 表示数组元素需要超过 2 个寄存器，则无法通过寄存器传递
            // RISC-V最多只能用2个寄存器传递一个参数
            if (rc[0] < 0 || rc[0] > 2 || (rc[0] == 2 && type->array->length > 1)) {
                rc[0] = -1; // 标记为无法通过寄存器传递
            } else if (type->array->length == 2 && rc[0] && rc[1] == TYPE_FLOAT) {
                // 元素可以通过浮点寄存器传递, 并且数组中有两个元素
                // rc[0] 记录了当前寄存器的数量，也就是 index, 通过 rc[rc0] 可以访问对应寄存器位置中使用浮点寄存器还是整型寄存器
                rc[++rc[0]] = TYPE_FLOAT; // 增加整体寄存器的数量
                // 记录数组在 struct 中的 offset
                field_offset[rc[0]] = ((offset + element_size) << 8) | (element_type.map_imm_kind & 0xFF);
            } else if (type->array->length == 2) {
                rc[0] = -1; // 仅仅双浮点数组进行特殊优化
            }
        }
    } else if (rc[0] == 2 || rc[0] < 0) {
        // 寄存器使用超过单次的上限，无需继续分析
        rc[0] = -1;
    } else if (rc[0] == 0 || rc[1] == TYPE_FLOAT || is_float(type->map_imm_kind)) {
        // !rc[0] 表示寄存器数量为0, 表示当前参数可以通过寄存器传递
        rc[++rc[0]] = is_float(type->map_imm_kind) ? TYPE_FLOAT : TYPE_INT;
        field_offset[rc[0]] = (offset << 8) | (type->map_imm_kind & 0xFF);
    } else {
        rc[0] = -1;
    }
}

/**
 * 分析类型是否可以通过寄存器传递
 */
static void reg_pass(type_t *type, int *prc, int *field_offset, int *areg) {
    prc[0] = 0;
    reg_pass_rec(type, prc, field_offset, 0);

    // 寄存器数量不足时退化为整数传递: 浮点寄存器不够所有浮点字段使用, 或者混合结构体的整数字段没有整数寄存器
    int floats = 0;
    for (int i = 1; i <= prc[0]; ++i) {
        floats += prc[i] == TYPE_FLOAT;
    }
    bool back_int = prc[0] <= 0 || areg[1] + floats > 8 || (floats && floats < prc[0] && areg[0] >= 8);

    // 二次计算
    if (back_int) {
        uint16_t align = type->align;
        uint16_t size = type->storage_size;
        prc[0] = (size + 7) >> 3; //  计算需要的寄存器数量(寄存器大小按照 8byte 计算)
        prc[1] = prc[2] = TYPE_INT; // 使用通用 int 寄存器 进行传递
        field_offset[1] = (0 << 8) | (size <= 1 ? TYPE_INT8 : size <= 2 ? TYPE_INT16
                                                      : size <= 4       ? TYPE_INT32
                                                                        : TYPE_INT64);

        field_offset[2] = (8 << 8) | (size <= 9 ? TYPE_INT8 : size <= 10 ? TYPE_INT16
                                                      : size <= 12       ? TYPE_INT32
                                                                         : TYPE_INT64);
    }
}


bool riscv64_abi_parts(type_t t, abi_parts_t *out) {
    if (t.storage_size > 16 || t.kind == TYPE_ARR) {
        return false;
    }
    int prc[3] = {0};
    int field_offset[3] = {0};
    int areg[2] = {0, 0};
    reg_pass(&t, prc, field_offset, areg);
    out->count = 0;
    for (int i = 1; t.storage_size > 0 && i <= prc[0]; ++i) {
        out->parts[out->count++] = (abi_part_t) {.offset = field_offset[i] >> 8,
                                                 .size = type_kind_sizeof(field_offset[i] & 0xFF),
                                                 .is_float = prc[i] == TYPE_FLOAT};
    }
    return true;
}

// the return registers in the order of the parts that take them: a0, a1 and fa0, fa1
static const abi_regs_t riscv64_result_regs = {.ints = (const uint8_t[]) {10, 11}, .floats = (const uint8_t[]) {10, 11}};

typedef struct {
    int64_t main; // 原始 pos
    int64_t main_filed_offset; // 扁平化处理 offset
    int64_t attach; // 单个参数需要多个寄存器位置时附加
    int64_t attach_filed_offset;
} pos_item_t;

/**
 * An integer register or stack word that passes a u32 between functions holds it with bit 31 extended, as that of an
 * i32: the calling convention wants it, and C relies on it. A var holds it extended by zeros (riscv64_extend_narrow)
 */
static bool riscv64_passed_signed(type_t t) {
    return is_signed(t.map_imm_kind) || t.map_imm_kind == TYPE_UINT32;
}

// wide, a register or a stack word, takes the integer src of type t in the form it is passed in
static lir_op_t *riscv64_pass_int(lir_operand_t *wide, lir_operand_t *src, type_t t) {
    bool sign = riscv64_passed_signed(t);
    if (src->assert_type == LIR_OPERAND_IMM) {
        lir_imm_t *imm = src->value;
        int64_t value = imm->kind == TYPE_BOOL ? imm->bool_value : imm->int_value;
        lir_fold_normalize(t.map_imm_kind == TYPE_UINT32 ? TYPE_INT32 : t.map_imm_kind, value, &value);
        return lir_op_move(wide, int_operand(value));
    }
    return sign ? lir_op_sext(wide, src) : lir_op_uext(wide, src);
}

// dst of type t takes the value that a call or a caller, maybe in C, left in reg
static lir_op_t *riscv64_take_reg(lir_operand_t *dst, reg_t *reg, type_t t) {
    lir_operand_t *src = operand_new(LIR_OPERAND_REG, reg);
    if (t.map_imm_kind != TYPE_UINT32) {
        return lir_op_move(dst, src);
    }
    src->size = DWORD;
    return lir_op_uext(dst, src);
}

/**
 * 根据RISC-V 64 ABI计算参数位置
 * An empty struct takes no place, main is -1
 */
static int64_t riscv64_pcs_aux(int64_t n, type_t *args_types, pos_item_t *args_pos) {
    int areg[2] = {0, 0}; // areg[0]: 整数寄存器索引, areg[1]: 浮点寄存器索引
    int64_t ns = 32; // 下一个栈偏移

    for (int i = 0; i < n; i++) {
        uint16_t size = args_types[i].storage_size;
        uint16_t align = args_types[i].align;

        // 初始化 args_pos
        args_pos[i].main = -1;
        args_pos[i].attach = -1;

        // 数组参数总是作为指针进行处理
        if (args_types[i].kind == TYPE_ARR) {
            size = align = POINTER_SIZE;
        }

        // 处理大型结构体(超过 16byte)或者数组, 直接基于指针进行处理
        if (size > 16 || args_types[i].kind == TYPE_ARR) {
            if (areg[0] < 8) {
                // 整数寄存器足够
                args_pos[i].main = (areg[0]++ << 1) | 1; // 添加指针标记
                args_pos[i].main_filed_offset = 0 << 8 | TYPE_ANYPTR; // 通过指针传递
            } else {
                args_pos[i].main = ns | 1; // 1 表示指针标记
                args_pos[i].main_filed_offset = 0 << 8 | TYPE_ANYPTR;
                ns += POINTER_SIZE;
            }
            continue;
        }

        // 使用更精确的扁平化寄存器分配
        int prc[3] = {0};
        int field_offset[3] = {0};
        reg_pass(&args_types[i], prc, field_offset, areg);
        args_pos[i].main_filed_offset = field_offset[1];
        int nregs = prc[0];

        if (nregs > 1) {
            args_pos[i].attach_filed_offset = field_offset[2];
        }

        if (size == 0) {
            continue;
        }

        // reg_pass 保证浮点字段总是有可用的寄存器
        if (prc[1] == TYPE_INT && areg[0] >= 8) {
            // 栈传递, 不考虑 offset
            if (align < 8) {
                align = 8;
            }

            type_kind main_kind = field_offset[1] & 0xFF;

            args_pos[i].main = ns;
            ns += align_up(type_kind_sizeof(main_kind), align);

            if (nregs == 2) {
                type_kind attach_kind = field_offset[2] & 0xFF;
                args_pos[i].attach = ns;
                ns += align_up(type_kind_sizeof(attach_kind), align);
            }
        } else {
            // 寄存器传递
            if (prc[1] == TYPE_FLOAT) {
                args_pos[i].main = 16 + (areg[1]++ << 1); // 浮点寄存器从 16 开始计算(16 ~ 31)
            } else {
                args_pos[i].main = areg[0]++ << 1; // 使用整数寄存器
            }

            // 双寄存器使用
            if (nregs == 2) {
                if (prc[2] == TYPE_FLOAT && areg[1] < 8) {
                    // 第二个寄存器也是浮点
                    args_pos[i].attach = (16 + (areg[1]++ << 1));
                } else if (prc[2] == TYPE_INT && areg[0] < 8) {
                    // 第二个寄存器是整数
                    args_pos[i].attach = areg[0]++ << 1;
                } else {
                    // 第二个参数部分通过栈传递
                    args_pos[i].attach = ns; // 标记栈传递
                    ns += POINTER_SIZE; // 直接对齐即可
                }
            }
        }
    }

    // 确保栈大小16字节对齐
    return align_up(ns, 16);
}

/**
 * 根据RISC-V 64 ABI将参数从寄存器传递到局部变量
 */
static linked_t *riscv64_lower_params(closure_t *c, slice_t *param_vars) {
    assert(c != NULL);
    assert(param_vars != NULL);

    linked_t *result = linked_new();

    if (param_vars->count == 0) {
        return result;
    }

    pos_item_t *args_pos = mallocz((param_vars->count + 1) * sizeof(pos_item_t));
    type_t *args_type = mallocz((param_vars->count + 1) * sizeof(type_t));
    assert(args_pos != NULL);
    assert(args_type != NULL);

    for (int i = 0; i < param_vars->count; ++i) {
        lir_var_t *var = param_vars->take[i];
        assert(var != NULL);
        args_type[i] = var->type;
    }

    int64_t stack_offset = riscv64_pcs_aux(param_vars->count, args_type, args_pos);

    for (int i = 0; i < param_vars->count; ++i) {
        lir_var_t *var = param_vars->take[i];
        type_t param_type = var->type;
        lir_operand_t *dst_param = operand_new(LIR_OPERAND_VAR, var);

        int64_t main_pos = args_pos[i].main;
        if (param_type.storage_size == 0) {
            linked_push(result, lir_stack_alloc(c, param_type, dst_param));
            continue;
        }

        // extract filed kind and offset
        type_kind main_kind = args_pos[i].main_filed_offset & 0xFF;
        int64_t main_offset = args_pos[i].main_filed_offset >> 8;
        assert(main_offset == 0);

        int64_t attach_pos = args_pos[i].attach; // 结构体，并且 size < 16 > 8 时需要使用 attached 记录
        type_kind attach_kind = args_pos[i].attach_filed_offset & 0xFF;
        int64_t attach_offset = args_pos[i].attach_filed_offset >> 8;
        assert(main_pos >= 0);

        if (main_pos < 16) {
            uint8_t reg_index = A0->index + (main_pos >> 1);
            reg_t *reg = reg_select(reg_index, main_kind);
            assert(reg);

            // 结构体特殊处理，如果结构体通过寄存器进行传递，则 callee params 需要为结构体申请足够的栈空间并将 dst var 指向该栈空间
            // 然后需要从寄存器中获取数据并移动到结构体中, 结构体特殊处理，需要申请栈空间
            if (is_abi_struct_like(param_type) && !(main_pos & 1)) {
                linked_push(result, lir_stack_alloc(c, param_type, dst_param));
                // 将数据从寄存器移动到结构体栈中
                lir_operand_t *lo_src_reg = operand_new(LIR_OPERAND_REG, reg_select(A0->index + (main_pos >> 1), main_kind));
                lir_operand_t *dst = indirect_addr_operand(c->module, type_kind_new(main_kind), dst_param, 0);

                linked_push(result, lir_op_move(dst, lo_src_reg));
            } else if (is_float(param_type.map_imm_kind)) {
                // 浮点寄存器已经用完，通过整数寄存器传递
                lir_operand_t *bits = temp_var_operand(c->module, type_kind_new(main_kind));
                linked_push(result, lir_op_move(bits, operand_new(LIR_OPERAND_REG, reg)));
                linked_push(result, lir_op_new(LIR_OPCODE_BITCAST, bits, NULL, dst_param));
            } else {
                linked_push(result, riscv64_take_reg(dst_param, reg, param_type));
            }
        } else if (main_pos < 32) { // 通过浮点寄存器传递
            int64_t reg_index = FA0->index + ((main_pos - 16) >> 1);

            if (is_abi_struct_like(param_type) && !(main_pos & 1)) {
                linked_push(result, lir_stack_alloc(c, param_type, dst_param));
                // 将数据从寄存器移动到结构体栈中
                lir_operand_t *lo_reg_operand = operand_new(LIR_OPERAND_REG, reg_select(reg_index, main_kind));
                lir_operand_t *dst = indirect_addr_operand(c->module, type_kind_new(main_kind), dst_param, 0);
                linked_push(result, lir_op_move(dst, lo_reg_operand));
            } else {
                // 通过浮点寄存器传递
                lir_operand_t *src = operand_new(LIR_OPERAND_REG, reg_select(reg_index, param_type.map_imm_kind));
                linked_push(result, lir_op_move(dst_param, src));
            }
        } else {
            if (is_float(param_type.map_imm_kind)) {
                main_kind = param_type.map_imm_kind;
            }
            int64_t sp_offset = ((main_pos & ~1) - 32) + 16; // src sp offset
            lir_operand_t *src = lir_stack_operand(c->module, sp_offset, type_kind_sizeof(main_kind), main_kind);

            // 参数通过栈传递。
            if (is_abi_struct_like(param_type) && !(main_pos & 1)) {
                // 触发扁平化, 此时栈空间依旧由 callee 分配
                linked_push(result, lir_stack_alloc(c, param_type, dst_param)); // 分配栈空间
                lir_operand_t *dst = indirect_addr_operand(c->module, type_kind_new(main_kind), dst_param, 0);

                linked_push(result, lir_op_move(dst, src));
            } else {
                // src 存储在栈中，dst 存储在 var 中
                linked_push(result, lir_op_move(dst_param, src));
            }
        }

        // 特殊结构体(<16byte) 时 attach_pos 存在
        if (attach_pos >= 0) {
            assert(is_abi_struct_like(param_type));

            if (attach_pos < 16) {
                lir_operand_t *hi_src = operand_new(LIR_OPERAND_REG,
                                                    reg_select(A0->index + (attach_pos >> 1), attach_kind));
                // 默认 8 byte 为最小单位
                lir_operand_t *dst = indirect_addr_operand(c->module, type_kind_new(attach_kind), dst_param, attach_offset);
                linked_push(result, lir_op_move(dst, hi_src));
            } else if (attach_pos < 32) {
                // 将数据从寄存器移动到结构体栈中
                lir_operand_t *hi_src = operand_new(LIR_OPERAND_REG, reg_select(FA0->index + ((attach_pos - 16) >> 1), attach_kind));

                lir_operand_t *dst = indirect_addr_operand(c->module, type_kind_new(attach_kind), dst_param, attach_offset);
                linked_push(result, lir_op_move(dst, hi_src));
            } else {
                // 超过 32 通过栈进行传递, 也就是寄存器与栈组合
                int64_t sp_offset = (attach_pos & ~1) - 32 + 16;
                lir_operand_t *hi_src = lir_stack_operand(c->module, sp_offset, type_kind_sizeof(attach_kind), attach_kind);
                lir_operand_t *dst = indirect_addr_operand(c->module, type_kind_new(attach_kind), dst_param, attach_offset);
                linked_push(result, lir_op_move(dst, hi_src));
            }
        }
    }

    return result;
}

linked_t *riscv64_lower_fn_begin(closure_t *c, lir_op_t *op) {
    linked_t *result = linked_new();
    linked_push(result, op); // 将 FN_BEGIN 放在最前端

    slice_t *params = op->output->value;

    type_t return_type = c->fndef->return_type;

    // the results of #naked asm are in the registers its signature names, never where the caller points
    if (return_type.kind != TYPE_VOID && !c->fndef->is_naked) {
        if (return_type.kind == TYPE_ARR || return_type.storage_size > 16) {
            assert(return_type.storage_kind == STORAGE_KIND_IND);

            c->return_big_operand = temp_var_operand(c->module, type_kind_new(TYPE_ANYPTR));

            lir_operand_t *return_operand = c->return_big_operand;
            // 从 A0 寄存器获取返回地址引用
            //            lir_operand_t *A0_reg = lir_reg_operand(A0->index, TYPE_ANYPTR);
            //            linked_push(result, lir_op_move(c->return_big_operand, A0_reg));
            slice_insert(params, 0, return_operand->value);
        } else {
            // 将会触发扁平化处理，不需要做什么特殊处理, 但是需要创建 output, 保证 reg 可用
            //            if (return_type.kind == TYPE_STRUCT) {
            //                linked_push(result, lir_stack_alloc(c, return_type, c->return_big_operand));
            //            } else {
            //                linked_push(result, lir_op_output(LIR_OPCODE_NOP, c->return_big_operand));
            //            }
        }
    }

    linked_concat(result, riscv64_lower_params(c, params));
    op->output->value = slice_new();
    return result;
}

linked_t *riscv64_lower_call(closure_t *c, lir_op_t *op) {
    assert(c != NULL);
    assert(op != NULL);
    assert(op->second != NULL);

    linked_t *result = linked_new();
    slice_t *args = op->second->value; // exprs
    assert(args);

    int64_t args_count = args->count;
    assert(args_count >= 0);
    lir_operand_t *sp_operand = operand_new(LIR_OPERAND_REG, r_sp);

    lir_operand_t *call_result = op->output;
    type_t call_result_type = type_kind_new(TYPE_VOID);
    if (call_result && !op->exploded) {
        call_result_type = lir_operand_type(call_result);
    }

    pos_item_t *args_pos = mallocz((args_count + 1) * sizeof(pos_item_t));
    assert(args_pos);
    type_t *args_type = mallocz(sizeof(type_t) * (args_count + 1));

    args_type[0] = call_result_type;
    for (int i = 0; i < args_count; ++i) {
        lir_operand_t *arg = args->take[i];
        type_t arg_type = lir_operand_type(arg);
        args_type[i + 1] = arg_type;
    }

    // args_pos[0] 存储返回值的存储类型
    if (args_type[0].kind == TYPE_VOID) {
        args_pos[0].main = -1;
        args_pos[0].attach = -1;
    } else {
        // 计算返回值数据寄存器类型
        riscv64_pcs_aux(1, args_type, args_pos);

        // RISC-V 返回值：整数在A0(A1)，浮点在FA0(FA1)
        assert(args_pos[0].main == 0 || args_pos[0].main == 1 || args_pos[0].main == 16); // v0 或者 x0 寄存器
        if (args_type[0].kind == TYPE_ARR) {
            assert(args_pos[0].main == 1);
        }
    }

    // 计算参数传递需要的栈空间, +1 表示跳过 result 处理， result 在上面已经计算处理完成
    int64_t stack_offset;
    if ((is_abi_struct_like(call_result_type) && call_result_type.storage_size > 16) || call_result_type.kind == TYPE_ARR) {
        // 返回值作为大型结构体占用 a0 寄存器, 即占用一个参数位置
        stack_offset = riscv64_pcs_aux(args_count + 1, args_type, args_pos);
    } else {
        stack_offset = riscv64_pcs_aux(args_count, args_type + 1, args_pos + 1);
    }

    // 栈空间16字节对齐, 并声明需要的栈空间
    stack_offset = align_up(stack_offset, 16);
    if (stack_offset > c->call_stack_max_offset) {
        c->call_stack_max_offset = stack_offset;
    }

    // 特殊大型结构体处理，进行参数替换, 并且 caller 负责申请栈空间
    for (int i = 0; i < args_count; ++i) {
        lir_operand_t *arg_operand = args->take[i];
        pos_item_t arg_pos = args_pos[i + 1]; // 跳过 result
        type_t arg_type = lir_operand_type(arg_operand);

        if (arg_type.storage_size == 0) {
            continue;
        }

        if (is_float(arg_type.map_imm_kind) && arg_pos.main < 16) {
            // 浮点寄存器已经用完，通过整数寄存器传递
            lir_operand_t *bits = temp_var_operand(c->module, type_kind_new(arg_pos.main_filed_offset & 0xFF));
            linked_push(result, lir_op_new(LIR_OPCODE_BITCAST, arg_operand, NULL, bits));
            args->take[i] = bits;
        } else if (arg_pos.main & 1) {
            // 申请临时空间存储结构体数据, callee 则不需要进行相关申请
            lir_operand_t *stack_ptr_operand = lower_temp_var_operand(c, result, arg_type);
            linked_t *temps = lir_memory_mov_type(c->module, arg_type, stack_ptr_operand, arg_operand);
            linked_concat(result, temps);
            args->take[i] = stack_ptr_operand; // 参数替换
        }
    }

    // 优先处理通过栈进行传递的参数, 除了普通参数通过栈处理时，存在一种特殊情况
    // 即 struct 触发了扁平化处理(struct && !(main & 1)) 时
    for (int64_t i = 0; i < args_count; i++) {
        lir_operand_t *arg_operand = args->take[i];
        type_t arg_type = lir_operand_type(arg_operand);
        pos_item_t arg_pos = args_pos[i + 1];
        uint16_t size = arg_type.storage_size;
        if (size == 0) {
            continue;
        }
        bool is_struct_flatten = is_abi_struct_like(arg_type) && !(arg_pos.main & 1);

        type_kind main_kind = arg_pos.main_filed_offset & 0xFF;
        int64_t main_offset = arg_pos.main_filed_offset >> 8;

        type_kind attach_kind = arg_pos.attach_filed_offset & 0xFF;
        int64_t attach_offset = arg_pos.attach_filed_offset >> 8;

        if (arg_pos.main >= 32) {
            int64_t sp_offset = (arg_pos.main & ~1) - 32;
            if (is_struct_flatten) {
                // 通过 arg_operand 获取结构体中的数据作为 src
                lir_operand_t *src = indirect_addr_operand(c->module, type_kind_new(main_kind), arg_operand, main_offset);

                // 将 src 数据以值传递的方式传输到 sp_offset 中
                lir_operand_t *dst = indirect_addr_operand(c->module, type_kind_new(main_kind), sp_operand, sp_offset);
                linked_push(result, lir_op_move(dst, src));
            } else {
                // 普通类型参数通过栈传递, the callee may read the whole word of a narrow integer
                if (is_integer(arg_type.map_imm_kind) && size < QWORD) {
                    lir_operand_t *wide = temp_var_operand(c->module, type_kind_new(TYPE_INT64));
                    linked_push(result, riscv64_pass_int(wide, arg_operand, arg_type));
                    arg_operand = wide;
                    arg_type = type_kind_new(TYPE_INT64);
                }
                lir_operand_t *dst = indirect_addr_operand(c->module, arg_type, sp_operand, sp_offset);
                linked_push(result, lir_op_move(dst, arg_operand));
            }
        }

        if (arg_pos.attach >= 32) {
            int64_t sp_offset = (arg_pos.attach & ~1) - 32;
            assert(is_struct_flatten);
            // 通过 arg_operand 获取结构体中的数据作为 src
            lir_operand_t *src = indirect_addr_operand(c->module, type_kind_new(attach_kind), arg_operand, attach_offset);

            // 将 src 数据以值传递的方式传输到 sp_offset 中
            lir_operand_t *dst = indirect_addr_operand(c->module, type_kind_new(attach_kind), sp_operand, sp_offset);
            linked_push(result, lir_op_move(dst, src));
        }
    }

    // 记录使用的临时变量列表,用于寄存器分配
    slice_t *use_vars = slice_new();

    // 提前为大结构体返回值分配栈空间 (在所有 MOVE ~ 之前)
    // 大型结构体通过指针处理时 args_pos[0].main == 1
    if (call_result && args_pos[0].main == 1) {
        assertf(call_result->assert_type == LIR_OPERAND_VAR, "call result must a var");
        assert(call_result_type.storage_kind == STORAGE_KIND_IND);

        // linear call 的时候没有为 result 申请空间，此处进行空间申请
        linked_push(result, lir_stack_alloc(c, call_result_type, call_result));

        // 使用 must_hint 机制将 A0 作为并行移动指令处理，与其他调用参数一致
        lir_operand_t *a0_temp_var = lower_temp_var_with_hint(c, result, type_kind_new(TYPE_ANYPTR), A0);
        linked_push(result, lir_op_call_arg_move(a0_temp_var, call_result));
        slice_push(use_vars, a0_temp_var->value);
    }

    // 处理寄存器参数(特殊结构体参数可能会使用两个寄存器)
    for (int i = 0; i < args->count; ++i) {
        lir_operand_t *arg_operand = args->take[i];
        type_t arg_type = lir_operand_type(arg_operand);
        pos_item_t arg_pos = args_pos[i + 1];
        if (arg_type.storage_size == 0) {
            continue;
        }

        // extract filed kind and offset
        type_kind main_kind = arg_pos.main_filed_offset & 0xFF;
        int64_t main_offset = arg_pos.main_filed_offset >> 8;
        assert(main_offset == 0);

        type_kind attach_kind = arg_pos.attach_filed_offset & 0xFF;
        int64_t attach_offset = arg_pos.attach_filed_offset >> 8;

        // 1. src 有两种来源，一种是普通数据，一种是特殊结构体数据, 都是通过 arg_operand 获取, 特殊结构体需要通过 indirect 获取
        lir_operand_t *lo_src_operand = arg_operand;
        lir_operand_t *hi_src_operand = NULL;

        if (arg_pos.main < 16) { // lo 部分通过整型寄存器传递
            if (is_abi_struct_like(arg_type) && !(arg_pos.main & 1)) {
                lo_src_operand = indirect_addr_operand(c->module, type_kind_new(main_kind), arg_operand, 0);
            }

            assert(main_kind > 0);
            int64_t reg_index = A0->index + (arg_pos.main >> 1);
            reg_t *hint_reg = reg_select(reg_index, main_kind);
            bool widen = main_kind == TYPE_UINT32 && !is_abi_struct_like(arg_type);
            type_t temp_type = type_kind_new(widen ? TYPE_INT32 : main_kind);
            lir_operand_t *lo_temp_var = lower_temp_var_with_hint(c, result, temp_type, hint_reg);
            lir_op_t *lo_op = widen ? riscv64_pass_int(lo_temp_var, lo_src_operand, arg_type)
                                    : lir_op_move(lo_temp_var, lo_src_operand);
            lo_op->resolve_char = '~';
            linked_push(result, lo_op);
            slice_push(use_vars, lo_temp_var->value);
        } else if (arg_pos.main < 32) { // 超过 32 则通过栈进行传递
            if (is_abi_struct_like(arg_type) && !(arg_pos.main & 1)) {
                lo_src_operand = indirect_addr_operand(c->module, type_kind_new(main_kind), arg_operand, 0);
            }
            assert(main_kind > 0);
            int64_t reg_index = FA0->index + ((arg_pos.main - 16) >> 1);
            reg_t *hint_reg = reg_select(reg_index, main_kind);
            lir_operand_t *lo_temp_var = lower_temp_var_with_hint(c, result, type_kind_new(main_kind), hint_reg);
            linked_push(result, lir_op_call_arg_move(lo_temp_var, lo_src_operand));
            slice_push(use_vars, lo_temp_var->value);
        }

        // attach 部分处理
        if (arg_pos.attach >= 0) {
            if (arg_pos.attach < 16) {
                if (is_abi_struct_like(arg_type) && !(arg_pos.attach & 1)) {
                    hi_src_operand = indirect_addr_operand(c->module, type_kind_new(attach_kind), arg_operand, attach_offset);
                }

                int64_t reg_index = A0->index + (arg_pos.attach >> 1);
                reg_t *hint_reg = reg_select(reg_index, attach_kind);
                lir_operand_t *hi_temp_var = lower_temp_var_with_hint(c, result, type_kind_new(attach_kind), hint_reg);
                linked_push(result, lir_op_call_arg_move(hi_temp_var, hi_src_operand));
                slice_push(use_vars, hi_temp_var->value);
            } else if (arg_pos.attach < 32) { // attach 可能通过栈传递，所以需要明确判断
                assert(arg_pos.attach < 32 && arg_pos.attach >= 16);
                if (is_abi_struct_like(arg_type) && !(arg_pos.attach & 1)) {
                    hi_src_operand = indirect_addr_operand(c->module, type_kind_new(attach_kind), arg_operand, attach_offset);
                }

                int64_t reg_index = FA0->index + ((arg_pos.attach - 16) >> 1);
                reg_t *hint_reg = reg_select(reg_index, attach_kind);
                lir_operand_t *hi_temp_var = lower_temp_var_with_hint(c, result, type_kind_new(attach_kind), hint_reg);
                linked_push(result, lir_op_call_arg_move(hi_temp_var, hi_src_operand));
                slice_push(use_vars, hi_temp_var->value);
            }
        }
    }

    // 记录使用的寄存器
    op->second = lir_reset_operand(operand_new(LIR_OPERAND_VARS, use_vars), LIR_FLAG_SECOND);

    // 处理 call first operand (函数指针) 的 must_hint
    // 当 first 是 VAR 时，需要为其分配一个不参与 args_abi 的固定寄存器，避免与参数冲突
    if (op->first && op->first->assert_type == LIR_OPERAND_VAR) {
        lir_var_t *first_var = op->first->value;
        type_t first_type = first_var->type;
        lir_operand_t *first_temp_var = lower_temp_var_with_hint(c, result, first_type, T5);
        linked_push(result, lir_op_call_arg_move(first_temp_var, op->first));
        op->first = lir_reset_operand(first_temp_var, LIR_FLAG_FIRST);
    }

    // 处理返回值
    if (op->exploded) {
        linked_t *results = linked_new();
        abi_lower_call_result(c, op, results, riscv64_result_regs);
        // a register of a struct holds nothing certain above the field alone in it
        for (linked_node *node = results->front; node != results->rear; node = node->succ) {
            lir_op_t *move = node->value;
            if (move->code != LIR_OPCODE_MOVE || move->first->assert_type != LIR_OPERAND_REG) {
                continue;
            }
            type_t t = lir_operand_type(move->output);
            if (is_integer(t.map_imm_kind) && t.storage_size < QWORD) {
                move->code = is_signed(t.map_imm_kind) ? LIR_OPCODE_SEXT : LIR_OPCODE_UEXT;
                move->first->size = (int64_t) t.storage_size;
            }
        }
        linked_concat(result, results);
        return result;
    }
    if (!call_result) {
        linked_push(result, op); // 无返回值直接调用
        return result;
    }

    // 大型结构体通过指针处理时 == 1
    // (stack 空间和 A0 的 MOVE ~ 已在寄存器参数处理之前完成)
    if (args_pos[0].main == 1) {
        // 重新生成 op->second, 包含 A0 临时变量
        op->second = lir_reset_operand(operand_new(LIR_OPERAND_VARS, use_vars), LIR_FLAG_SECOND);

        linked_push(result, lir_op_with_pos(LIR_OPCODE_CALL, op->first, op->second, NULL, op->line, op->column));
        return result;
    }


    // an aggregate returned in registers is exploded (abi_coerce)
    assert(!is_abi_struct_like(call_result_type));
    // 基本类型寄存器返回
    lir_operand_t *src;

    // int or float
    if (args_pos[0].main < 16) {
        // int
        src = operand_new(LIR_OPERAND_REG, reg_select(A0->index, call_result_type.map_imm_kind));
    } else {
        assert(args_pos[0].main < 32);
        src = operand_new(LIR_OPERAND_REG, reg_select(FA0->index, call_result_type.map_imm_kind));
    }

    linked_push(result, lir_op_with_pos(LIR_OPCODE_CALL, op->first, op->second, src, op->line, op->column));
    linked_push(result, riscv64_take_reg(call_result, src->value, call_result_type));

    return result;
}

linked_t *riscv64_lower_return(closure_t *c, lir_op_t *op) {
    assert(c != NULL);
    assert(op != NULL);

    linked_t *result = linked_new();
    if (op->exploded) {
        abi_lower_return(c, op, result, riscv64_result_regs);
        return result;
    }

    lir_operand_t *return_operand = op->first;
    if (!return_operand) {
        linked_push(result, op);
        return result;
    }

    type_t return_type = c->fndef->return_type;
    if (return_type.storage_size > 16 || return_type.kind == TYPE_ARR) {
        assert(c->return_big_operand);
        linked_concat(result, lir_memory_mov_type(c->module, return_type, c->return_big_operand, return_operand));
    } else {
        // an aggregate returned in registers is exploded (abi_coerce); 非结构体基础类型，直接通过 a0/f0 寄存器即可
        assert(!is_abi_struct_like(return_type));
        type_kind kind = return_type.map_imm_kind;
        lir_operand_t *dst = operand_new(LIR_OPERAND_REG, reg_select(is_float(kind) ? FA0->index : A0->index, kind));
        linked_push(result, kind == TYPE_UINT32 ? riscv64_pass_int(dst, return_operand, return_type)
                                                : lir_op_move(dst, return_operand));
    }

    op->first = NULL;
    linked_push(result, op);
    return result;
}
