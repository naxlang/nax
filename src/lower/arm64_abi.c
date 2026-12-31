#include "arm64_abi.h"
#include "src/register/arch/arm64.h"

static int arm64_hfa_aux(type_t type, int32_t *fsize, int num) {
    assert(fsize != NULL);
    assert(num >= 0);

    uint64_t size = type.storage_size;

    if (is_float(type.map_imm_kind)) {
        uint64_t n = size;
        uint64_t a = type.align;
        if (num >= 4 || (*fsize && *fsize != n)) {
            return -1;
        }
        *fsize = n;
        return num + 1;
    } else if (is_abi_struct_like(type)) {
        // 遍历 struct-like 类型的元素
        list_t *elements = type.abi_struct;
        assert(elements != NULL);

        int num0 = num;
        int64_t offset = 0;

        for (int i = 0; i < elements->length; ++i) {
            type_t *elem = (type_t *) ct_list_value(elements, i);
            assert(elem != NULL);
            int64_t element_size = elem->storage_size;
            int64_t element_align = elem->align;
            offset = align_up(offset, element_align);
            if (offset != (num - num0) * *fsize) {
                return -1;
            }

            num = arm64_hfa_aux(*elem, fsize, num);
            if (num == -1) {
                return -1;
            }

            offset += element_size;
        }

        if (size != (num - num0) * *fsize) {
            return -1;
        }
        return num;
    }

    // ARR 总是通过栈传递
    return -1;
}

static int arm64_hfa(type_t type, int32_t *fsize) {
    if (type.storage_kind == STORAGE_KIND_IND) {
        int sz = 0;
        int n = arm64_hfa_aux(type, &sz, 0);
        if (0 < n && n <= 4) {
            if (fsize) {
                *fsize = sz;
            }
            return n;
        }
    }
    return 0;
}

// A position below 32 is a register, from 32 on an offset on the stack, both shifted left by the bit that says a pointer
// to the argument is passed.
static int64_t arm64_stack_pos(int64_t offset, bool by_pointer) {
    return 32 + (offset << 1) + by_pointer;
}

static int64_t arm64_stack_offset(int64_t pos) {
    return (pos - 32) >> 1;
}

static int64_t arm64_pcs_aux(int64_t n, type_t *args_types, int64_t *args_pos) {
    // pos 首位用于记录值传递还是指针传递
    int nx = 0; // 下一个整数寄存器
    int nv = 0; // 下一个向量寄存器
    int64_t ns = 0; // 下一个栈偏移
    int i;

    // AAPCS64 gives every argument on the stack 8 bytes or more. On Apple platforms it takes its own size and alignment:
    // https://developer.apple.com/documentation/xcode/writing-arm64-code-for-apple-platforms
    // (CC_AArch64_DarwinPCS in LLVM)
    bool packed = BUILD_OS == OS_DARWIN;

    for (i = 0; i < n; i++) {
        int hfa = arm64_hfa(args_types[i], 0);
        uint64_t size;
        uint64_t align;

        // 数组总是作为指针进行处理, caller 和 callee 都会通过该函数进行分析参数位置
        // 所以 arr 无论是否进行特殊处理都不会存在问题
        if (args_types[i].kind == TYPE_ARR) {
            size = align = POINTER_SIZE;
        } else {
            size = args_types[i].storage_size; // 计算 size 和 align
            align = args_types[i].align;
        }

        if (hfa) {
        } else if (size > 16 || args_types[i].kind == TYPE_ARR) {
            // type_arr 总是作为大型结构体进行处理(无论是否空间小于 16), 大型结构体即通过指针传递
            // 大于 16 字节的结构体通过指针传递, 如果有空余的寄存器(nx < 8)，则指针需要占用一个寄存器
            if (nx < 8) {
                args_pos[i] = (nx++ << 1) | 1;
            } else {
                // 指针被推入栈中
                ns = align_up(ns, 8);
                args_pos[i] = arm64_stack_pos(ns, true); // 标记大型结构体，需要通过指针传递
                ns += 8;
            }

            continue;
        } else if (is_abi_struct_like(args_types[i])) {
            // struct 但是 size < 16
            // B.4
            // 结构体
            size = (size + 7) & ~7;
        }


        // c.1: a float takes the next v register while one is left; past v7 it goes on the stack (C.5, C.6)
        if (is_float(args_types[i].map_imm_kind) && nv < 8) {
            args_pos[i] = 16 + (nv++ << 1);
            continue;
        }

        // c.2
        if (hfa && nv + hfa <= 8) {
            args_pos[i] = 16 + (nv << 1);
            nv += hfa;
            continue;
        }

        // C.3
        if (hfa) {
            nv = 8;
            size = packed ? size : (size + 7) & ~7;
        }

        // C.4 未实现 LDOUBLE 类型

        // C.5
        if (args_types[i].map_imm_kind == TYPE_FLOAT32 && !packed) {
            size = 8;
        }

        // C.6
        if (hfa || is_float(args_types[i].map_imm_kind)) {
            ns = align_up(ns, align);
            args_pos[i] = arm64_stack_pos(ns, false);
            ns += size;
            continue;
        }

        // C.7
        if (!is_abi_struct_like(args_types[i]) && size <= 8 && nx < 8) {
            args_pos[i] = nx++ << 1;
            continue;
        }

        // C.8
        if (align == 16) {
            nx = (nx + 1) & ~1;
        }

        // C.9
        if (!is_abi_struct_like(args_types[i]) && size == 16 && nx < 7) {
            args_pos[i] = nx << 1;
            nx += 2;
            continue;
        }

        // C.10
        if (is_abi_struct_like(args_types[i]) && size <= (8 - nx) * 8) {
            args_pos[i] = nx << 1;
            nx += (size + 7) >> 3;
            continue;
        }

        // C.11
        nx = 8;

        // C.12
        if (!packed || is_abi_struct_like(args_types[i])) {
            ns = align_up(ns, 8);
        }
        ns = align_up(ns, align);

        // C.13
        if (is_abi_struct_like(args_types[i])) {
            args_pos[i] = arm64_stack_pos(ns, false);
            ns += size;
            continue;
        }

        // C.14
        if (size < 8 && !packed) {
            size = 8;
        }

        // C.15
        args_pos[i] = arm64_stack_pos(ns, false);
        ns += size;
    }

    return ns; // 返回占用的总的栈空间
}

/**
 * 根据 arm64 abi 将寄存器中的参数传递到 param 中。
 */
// the registers of an aggregate from x or v index on: its parts take the next ones of one file (arm64_pcs_aux)
static abi_regs_t arm64_part_regs(int64_t index) {
    static const uint8_t indices[] = {0, 1, 2, 3, 4, 5, 6, 7};
    return (abi_regs_t) {.ints = indices + index, .floats = indices + index};
}

static linked_t *arm64_lower_params(closure_t *c, slice_t *param_vars) {
    assert(c != NULL);
    assert(param_vars != NULL);

    linked_t *result = linked_new();

    if (param_vars->count == 0) {
        return result;
    }

    int64_t *args_pos = mallocz(param_vars->count * sizeof(int64_t));
    type_t *args_type = mallocz(param_vars->count * sizeof(type_t));
    assert(args_pos != NULL);
    assert(args_type != NULL);

    for (int i = 0; i < param_vars->count; ++i) {
        lir_var_t *var = param_vars->take[i];
        assert(var != NULL);
        args_type[i] = var->type;
    }

    int64_t stack_offset = arm64_pcs_aux(param_vars->count, args_type, args_pos);

    for (int i = 0; i < param_vars->count; ++i) {
        lir_var_t *var = param_vars->take[i];
        type_t param_type = var->type;
        lir_operand_t *dst_param = operand_new(LIR_OPERAND_VAR, var);

        // arg_pos 中存储了当前参数的具体位置, 不需要关心返回值
        int64_t arg_pos = args_pos[i];

        if (arg_pos < 16) {
            if (is_abi_struct_like(param_type) && !(arg_pos & 1)) {
                // 为 param 申请足够的栈空间来接收寄存器中传递的结构体参数
                linked_push(result, lir_stack_alloc(c, param_type, dst_param)); // dst_param def
                abi_regs_t regs = arm64_part_regs(arg_pos >> 1);
                abi_lower_param(c, result, param_type, dst_param, &regs);
            } else {
                uint8_t reg_index = arg_pos >> 1;
                lir_operand_t *src = operand_new(LIR_OPERAND_REG, reg_select(reg_index, param_type.map_imm_kind));
                linked_push(result, lir_op_move(dst_param, src)); // dst_param def
            }
        } else if (arg_pos < 32) {
            // 通过浮点寄存器传递

            int64_t reg_index = (arg_pos >> 1) - 8;
            if (is_abi_struct_like(param_type)) {
                // 为 dst_param 分配栈空间
                linked_push(result, lir_stack_alloc(c, param_type, dst_param));
                abi_regs_t regs = arm64_part_regs(reg_index);
                abi_lower_param(c, result, param_type, dst_param, &regs);
            } else {
                lir_operand_t *src = operand_new(LIR_OPERAND_REG, reg_select(reg_index, param_type.map_imm_kind));
                linked_push(result, lir_op_move(dst_param, src)); // def
            }
        } else {
            // 参数通过栈传递 stack pass (过大的结构体通过栈指针+寄存器的方式传递)

            int64_t sp_offset = arm64_stack_offset(arg_pos) + 16; // 16是为保存的fp和lr预留的空间
            lir_operand_t *src = lir_stack_operand(c->module, sp_offset, param_type.storage_size, param_type.map_imm_kind);

            if ((arg_pos & 1) || !is_abi_struct_like(param_type)) {
                linked_push(result, lir_op_move(dst_param, src)); // dst_param def
            } else {
                // a struct lies there itself, over 16 bytes only as the 3 or 4 doubles of an HFA past v7, all else of
                // that size goes by pointer
                lir_operand_t *src_ref = lower_temp_var_operand(c, result, type_kind_new(TYPE_ANYPTR));
                linked_push(result, lir_op_lea(src_ref, src));

                // 直接移动栈指针，而不是进行完全的 copy
                linked_push(result, lir_op_move(dst_param, src_ref));
            }
        }
    }

    free(args_pos);
    free(args_type);

    return result;
}

linked_t *arm64_lower_fn_begin(closure_t *c, lir_op_t *op) {
    linked_t *result = linked_new();
    linked_push(result, op); // 将 FN_BEGIN 放在最前端，后续 native 还需要使用

    slice_t *params = op->output->value;
    type_t return_type = c->fndef->return_type;

    // the results of #naked asm are in the registers its signature names, never where the caller points
    if (return_type.kind != TYPE_VOID && !c->fndef->is_naked) {
        // 生成在 return 时可能需要的 operand, 用于接受 caller 的大数据存储指针等

        int32_t fsize = 0;
        int32_t hfa_count = arm64_hfa(return_type, &fsize);

        if (hfa_count > 0 && hfa_count <= 4) {
            // hfa 可能存在小于 < 16byte 等情况，此时需要将数据存储在栈中，但 caller 不会为 struct 申请空间，所以需要在 callee 中申请栈空间临时存放结构体数据
            // 并在 fn end 时将数据从栈中移动到 hfa 要求的目标结构体 v0-v3 中
            //            linked_push(result, lir_stack_alloc(c, return_type, c->return_operand));
        } else if (return_type.kind == TYPE_ARR || return_type.storage_size > 16) {
            assert(return_type.storage_kind == STORAGE_KIND_IND);

            // x8 中存储的是返回数据
            c->return_big_operand = temp_var_operand(c->module, type_kind_new(TYPE_ANYPTR));

            // 数组由于调用约定没有明确规定，所以我们也按照类似的处理方式
            // 大于 16 字节的结构体，通过内存返回，x8 中存储返回地址
            // 从 x8 寄存器获取返回地址
            lir_operand_t *x8_reg = operand_new(LIR_OPERAND_REG, x8);
            linked_push(result, lir_op_move(c->return_big_operand, x8_reg));
        } else {
            // 小于等于 16 字节的基本类型，不需要特殊处理, 但结构体需要由 callee 申请临时空间
        }
    }

    linked_concat(result, arm64_lower_params(c, params));
    op->output->value = slice_new();
    return result;
}

// the callee writes a result of type t where x8 points: a struct over 16 bytes that is not an HFA, or an array
bool arm64_result_by_ref(type_t t) {
    int64_t pos = -1;
    arm64_pcs_aux(1, &t, &pos);
    return pos == 1;
}

bool arm64_abi_parts(type_t t, abi_parts_t *out) {
    if (arm64_result_by_ref(t)) {
        return false;
    }
    out->count = 0;
    int32_t fsize = 0;
    int n = arm64_hfa(t, &fsize);
    if (n > 0) {
        for (int i = 0; i < n; ++i) {
            out->parts[out->count++] = (abi_part_t) {.offset = i * fsize, .size = fsize, .is_float = true};
        }
        return true;
    }
    int64_t size = (int64_t) t.storage_size;
    for (int64_t offset = 0; offset < size; offset += QWORD) {
        int64_t rest = size - offset;
        out->parts[out->count++] = (abi_part_t) {.offset = offset, .size = rest < QWORD ? rest : QWORD};
    }
    return true;
}

// the return registers in the order of the parts that take them: x0, x1 and v0 .. v3
static const abi_regs_t arm64_result_regs = {.ints = (const uint8_t[]) {0, 1}, .floats = (const uint8_t[]) {0, 1, 2, 3}};

linked_t *arm64_lower_call(closure_t *c, lir_op_t *op) {
    assert(c != NULL);
    assert(op != NULL);
    assert(op->second != NULL);

    linked_t *result = linked_new();
    slice_t *args = op->second->value; // exprs
    assert(args);

    int64_t args_count = args->count; // 不需要处理可变参数
    assert(args_count >= 0);
    lir_operand_t *sp_operand = operand_new(LIR_OPERAND_REG, sp);

    lir_operand_t *call_result = op->output;
    type_t call_result_type = type_kind_new(TYPE_VOID);
    if (call_result && !op->exploded) {
        call_result_type = lir_operand_type(call_result);
    }

    int64_t *args_pos = mallocz((args_count + 1) * sizeof(int64_t));
    assert(args_pos);
    type_t *args_type = mallocz(sizeof(type_t) * (args_count + 1));

    args_type[0] = call_result_type;
    for (int i = 0; i < args_count; ++i) {
        lir_operand_t *arg = args->take[i];
        type_t arg_type = lir_operand_type(arg);
        args_type[i + 1] = arg_type;
    }

    // args_pos[0] 存储着返回值的存储类型，如果没有返回值，则 arg_pos[0] = -1
    if (args_type[0].kind == TYPE_VOID) {
        args_pos[0] = -1;
    } else {
        // 计算 call result pos
        arm64_pcs_aux(1, args_type, args_pos);

        assert(args_pos[0] == 0 || args_pos[0] == 1 || args_pos[0] == 16); // v0 或者 x0 寄存器
        if (args_type[0].kind == TYPE_ARR) {
            assert(args_pos[0] == 1);
        }
    }

    // +1 表示跳过 call_result
    int64_t stack_offset = arm64_pcs_aux(args_count, args_type + 1, args_pos + 1);

    // 进行栈空间最大值预留
    // 已经计算出了参数传递需要占用的 stack_temp_offset, 为 stack_offset 赋值
    // 为什么进行 比较，是因为当前 fn 中可能存在多个 call 需要占用栈空间，取最大值
    stack_offset = align_up(stack_offset, 16);
    if (stack_offset > c->call_stack_max_offset) {
        c->call_stack_max_offset = stack_offset;
    }

    // 处理所有的通过指针传递的数据，为其在当前栈帧中分配栈空间 (基于 c->stack_offset 的永久栈空间)
    for (int i = 0; i < args_count; ++i) {
        lir_operand_t *arg_operand = args->take[i];
        int64_t arg_pos = args_pos[i + 1]; // 跳过 fn result
        type_t arg_type = lir_operand_type(arg_operand);
        if ((arg_pos & 1) && arg_operand->assert_type == LIR_OPERAND_VAR &&
            ((lir_var_t *) arg_operand->value)->by_ref) {
            continue; // the slot itself: nothing reads it after the call (ssa_opt call_args_by_ref)
        }
        if (arg_pos & 1) {
            // sub rsp -> size
            // mov arg -> rsp_offset
            // replace to new temp_point_operand
            lir_operand_t *stack_ptr_operand = lower_temp_var_operand(c, result, arg_type);
            linked_t *temps = lir_memory_mov_type(c->module, arg_type, stack_ptr_operand, arg_operand);
            linked_concat(result, temps);
            args->take[i] = stack_ptr_operand; // 参数替换, 类型依旧不变
        }
    }


    // first pass: 对 stack 参数进行处理
    for (int64_t i = 0; i < args_count; i++) {
        lir_operand_t *arg_operand = args->take[i];
        type_t arg_type = lir_operand_type(arg_operand);
        int64_t arg_item_pos = args_pos[i + 1];

        if (arg_item_pos < 32) { // <32 通过寄存器传递
            continue;
        }

        int64_t sp_offset = arm64_stack_offset(arg_item_pos);

        // sp operand
        lir_operand_t *dst = indirect_addr_operand(c->module, arg_type, sp_operand, sp_offset);

        if ((arg_item_pos & 1) || !is_abi_struct_like(arg_type)) {
            linked_push(result, lir_op_move(dst, arg_operand));
        } else {
            // the struct itself, over 16 bytes only as the 3 or 4 doubles of an HFA past v7
            lir_operand_t *dst_ref = lower_temp_var_operand(c, result, type_kind_new(TYPE_ANYPTR));
            linked_push(result, lir_op_lea(dst_ref, dst));

            linked_t *temps = lir_memory_mov_type(c->module, arg_type, dst_ref, arg_operand);
            linked_concat(result, temps);
        }
    }

    slice_t *use_vars = slice_new(); // lir_var_t* - track temp vars instead of regs

    // second pass: register 参数处理
    for (int i = 0; i < args->count; ++i) {
        lir_operand_t *arg_operand = args->take[i];
        type_t arg_type = lir_operand_type(arg_operand);

        int64_t arg_pos = args_pos[i + 1];
        int64_t reg_index = arg_pos >> 1;

        if (arg_pos < 16) {
            // 直接存储在通用寄存器中
            if (is_abi_struct_like(arg_type) && !(arg_pos & 1)) {
                // 结构体存储在寄存器中
                abi_regs_t regs = arm64_part_regs(reg_index);
                abi_lower_arg(c, result, arg_type, arg_operand, &regs, use_vars);
            } else {
                // 创建带hint的临时变量
                reg_t *hint_reg = reg_select(reg_index, arg_type.map_imm_kind);
                lir_operand_t *temp_var = lower_temp_var_with_hint(c, result, arg_type, hint_reg);
                linked_push(result, lir_op_call_arg_move(temp_var, arg_operand));
                slice_push(use_vars, temp_var->value);
            }
        } else if (arg_pos < 32) {
            // struct 通过指针传递时，分配的寄存器总是 < 16 的通用寄存器
            reg_index = (arg_pos >> 1) - 8; // 计算正确的浮点寄存器索引

            // arg 通过浮点形寄存器传递
            if (is_abi_struct_like(arg_type)) {
                abi_regs_t regs = arm64_part_regs(reg_index);
                abi_lower_arg(c, result, arg_type, arg_operand, &regs, use_vars);
            } else {
                reg_t *hint_reg = reg_select(reg_index, arg_type.map_imm_kind);
                lir_operand_t *temp_var = lower_temp_var_with_hint(c, result, arg_type, hint_reg);
                linked_push(result, lir_op_call_arg_move(temp_var, arg_operand));
                slice_push(use_vars, temp_var->value);
            }
        }
    }

    // 重新生成 op->second, 用于寄存器分配记录
    op->second = lir_reset_operand(operand_new(LIR_OPERAND_VARS, use_vars), LIR_FLAG_SECOND);

    // 处理 call first operand (函数指针) 的 must_hint
    // 当 first 是 VAR 时，需要为其分配一个不参与 args_abi 的固定寄存器，避免与参数冲突
    if (op->first && op->first->assert_type == LIR_OPERAND_VAR) {
        lir_var_t *first_var = op->first->value;
        type_t first_type = first_var->type;
        lir_operand_t *first_temp_var = lower_temp_var_with_hint(c, result, first_type, x17);
        linked_push(result, lir_op_call_arg_move(first_temp_var, op->first));
        op->first = lir_reset_operand(first_temp_var, LIR_FLAG_FIRST);
    }

    // 基于 return type 的不同类型生成不同的 call
    if (op->exploded) {
        abi_lower_call_result(c, op, result, arm64_result_regs);
        return result;
    }
    if (!call_result) {
        linked_push(result, op); // call_op
        return result;
    }

    // 如果函数的返回值是一个结构体，并且超过了 16byte, 需要将 stack 地址放到 x8 寄存器中
    if (args_pos[0] == 1) {
        assertf(call_result->assert_type == LIR_OPERAND_VAR, "call result must a var");
        assert(call_result_type.storage_kind == STORAGE_KIND_IND);

        lir_operand_t *result_reg_operand = operand_new(LIR_OPERAND_REG, x8);
        lir_operand_t *buffer = call_result;
        if (op->result_ref) {
            buffer = op->result_ref; // the slot the result is copied to after the call: the callee writes it
        } else if (c->return_big_operand && closure_nrvo(c, ((lir_var_t *) call_result->value)->ident)) {
            // `return f()` (ssa_opt nrvo_mark): f writes this function's own return buffer
            linked_push(result, lir_op_move(call_result, c->return_big_operand));
        } else {
            linked_push(result, lir_stack_alloc(c, call_result_type, call_result)); // 为返回值分配占空间
        }
        linked_push(result, lir_op_move(result_reg_operand, buffer));

        // 使用 mus hint 机制处理 x8
        lir_operand_t *x8_temp_var = lower_temp_var_with_hint(c, result, type_kind_new(TYPE_ANYPTR), x8);
        linked_push(result, lir_op_call_arg_move(x8_temp_var, buffer));
        slice_push(use_vars, x8_temp_var->value);

        op->second = lir_reset_operand(operand_new(LIR_OPERAND_VARS, use_vars), LIR_FLAG_SECOND);

        // callee 已经将数据写入到了 call_result(x8寄存器对应的栈空间中)，此时不需要显式的处理 call_result,
        linked_push(result, lir_op_with_pos(LIR_OPCODE_CALL, op->first, op->second, NULL, op->line, op->column));
        return result; // 大返回值处理已经返回
    }

    // an aggregate returned in registers is exploded (abi_coerce)
    assert(!is_abi_struct_like(call_result_type));
    lir_operand_t *src;
    // int or float
    if (args_pos[0] < 16) {
        // int
        src = operand_new(LIR_OPERAND_REG, reg_select(x0->index, call_result_type.map_imm_kind));
    } else {
        assert(args_pos[0] < 32);
        src = operand_new(LIR_OPERAND_REG, reg_select(v0->index, call_result_type.map_imm_kind));
    }

    linked_push(result, lir_op_with_pos(LIR_OPCODE_CALL, op->first, op->second, src, op->line, op->column));

    linked_push(result, lir_op_move(call_result, src));

    return result;
}

/**
 * 从 return operand 取出数据存放在 abi 要求的寄存器中
 */
linked_t *arm64_lower_return(closure_t *c, lir_op_t *op) {
    assert(c != NULL);
    assert(op != NULL);

    linked_t *result = linked_new();
    if (op->exploded) {
        abi_lower_return(c, op, result, arm64_result_regs);
        return result;
    }

    lir_operand_t *return_operand = op->first;
    if (!return_operand) {
        linked_push(result, op);
        return result;
    }

    // return_operand 的相关空间由 caller 提供
    type_t return_type = c->fndef->return_type;

    if (arm64_result_by_ref(return_type)) {
        // fn begin 时 x8 寄存器中存储的指针被传递给了 c->return_operand; the var nrvo_mark picked already lives in the
        // caller's buffer (arm64_lower_block, LEA)
        assert(c->return_big_operand);
        if (return_operand->assert_type != LIR_OPERAND_VAR ||
            !closure_nrvo(c, ((lir_var_t *) return_operand->value)->ident)) {
            linked_concat(result, lir_memory_mov_type(c->module, return_type, c->return_big_operand, return_operand));
        }
    } else {
        // an aggregate returned in registers is exploded (abi_coerce)
        assert(!is_abi_struct_like(return_type));
        type_kind kind = return_type.map_imm_kind;
        reg_t *reg = reg_select(is_float(kind) ? v0->index : x0->index, kind);
        linked_push(result, lir_op_move(operand_new(LIR_OPERAND_REG, reg), return_operand));
    }

    op->first = NULL;
    linked_push(result, op);
    return result;
}
