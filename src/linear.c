#include "linear.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "src/debug/debug.h"
#include "src/error.h"
#include "src/lower/abi.h"
#include "src/parallel.h"
#include "utils/linked.h"

// the `is` whose value the body of an if binds: linear_is_expr evaluates it into value when there is one
typedef struct is_source_t {
    ast_is_expr_t *is_expr;
    lir_operand_t *value;
    struct is_source_t *outer; // an if inside the condition has its own
} is_source_t;

/**
 * linear runs on all closures at the same time: what it finds out about a var stays in the closure, the symbol table
 * and the syntax tree are only read.
 */
static symbol_t *linear_symbol(module_t *m, char *ident) {
    table_t *temps = m->current_closure->temp_symbols;
    symbol_t *s = temps ? table_get(temps, ident) : NULL;
    return s ? s : symbol_table_get(ident);
}

// a var linear makes that an expression or #naked asm names
static void linear_set_symbol(module_t *m, char *ident, type_t type) {
    closure_t *c = m->current_closure;
    ast_var_decl_t *var_decl = NEW(ast_var_decl_t);
    var_decl->type = type;
    var_decl->ident = ident;
    symbol_t *s = NEW(symbol_t);
    s->ident = ident;
    s->type = SYMBOL_VAR;
    s->ast_value = var_decl;
    s->is_local = true;
    if (!c->temp_symbols) {
        c->temp_symbols = table_new();
    }
    table_set(c->temp_symbols, ident, s);
}

static void linear_set_storage(module_t *m, ast_var_decl_t *var_decl, lir_operand_t *address) {
    closure_t *c = m->current_closure;
    if (!c->storages) {
        c->storages = table_new();
    }
    table_set(c->storages, var_decl->ident, address->value);
}

// the var that holds the address of var_decl, NULL when var_decl is a var itself
static lir_var_t *linear_storage(module_t *m, ast_var_decl_t *var_decl) {
    table_t *storages = m->current_closure->storages;
    return storages ? table_get(storages, var_decl->ident) : NULL;
}

static lir_operand_t *lir_var_operand(module_t *m, char *ident) {
    symbol_t *s = linear_symbol(m, ident);
    assertf(s, "notfound symbol=%s", ident);
    assertf(s->type == SYMBOL_VAR, "symbol=%s type not var", ident);
    return operand_new(LIR_OPERAND_VAR, lir_var_typed(ident, ((ast_var_decl_t *) s->ast_value)->type));
}

static lir_operand_t *linear_errable_address(module_t *m) {
    closure_t *c = m->current_closure;
    if (!c->errable_storage) return NULL;
    lir_operand_t *address = temp_var_operand(m, c->fndef->return_type);
    OP_PUSH(lir_op_lea(address, c->errable_storage));
    return address;
}

static lir_operand_t *linear_errable_payload(module_t *m, lir_operand_t *errable, type_t type) {
    if (type.kind == TYPE_VOID) return NULL;
    lir_operand_t *payload = indirect_addr_operand(m, type, errable, POINTER_SIZE);
    if (type.storage_kind != STORAGE_KIND_IND) return payload;

    // an IND value is a var of its own type holding its address, so it can be passed as an argument
    lir_operand_t *value = temp_var_operand(m, type);
    OP_PUSH(lir_op_lea(value, payload));
    return value;
}

lir_opcode_t ast_op_convert[] = {
    [AST_OP_ADD] = LIR_OPCODE_ADD,
    [AST_OP_SUB] = LIR_OPCODE_SUB,
    [AST_OP_MUL] = LIR_OPCODE_MUL, // 默认有符号
    [AST_OP_DIV] = LIR_OPCODE_SDIV,
    [AST_OP_REM] = LIR_OPCODE_SREM,

    [AST_OP_LSHIFT] = LIR_OPCODE_USHL,
    [AST_OP_RSHIFT] = LIR_OPCODE_SSHR, // 默认进行有符号，linear 进行调整
    [AST_OP_AND] = LIR_OPCODE_AND,
    [AST_OP_OR] = LIR_OPCODE_OR,
    [AST_OP_XOR] = LIR_OPCODE_XOR,

    [AST_OP_LT] = LIR_OPCODE_SLT,
    [AST_OP_LE] = LIR_OPCODE_SLE,
    [AST_OP_GT] = LIR_OPCODE_SGT,
    [AST_OP_GE] = LIR_OPCODE_SGE,
    [AST_OP_EE] = LIR_OPCODE_SEE,
    [AST_OP_NE] = LIR_OPCODE_SNE,

    [AST_OP_BNOT] = LIR_OPCODE_NOT,
    [AST_OP_NEG] = LIR_OPCODE_NEG,
};

lir_opcode_t ast_op_to_for_continue[] = {
    [AST_OP_LT] = LIR_OPCODE_BLT,
    [AST_OP_LE] = LIR_OPCODE_BLE,
    [AST_OP_GT] = LIR_OPCODE_BGT,
    [AST_OP_GE] = LIR_OPCODE_BGE,
    [AST_OP_EE] = LIR_OPCODE_BEE,
    [AST_OP_NE] = LIR_OPCODE_BNE,
};

/**
 * A float compare with a NaN is false, and the branch that skips the then-block of `if a < b` is the one that is taken
 * when `a < b` is false, NaN included: `!(a < b)`, which for floats is not `a >= b`. The native compares take care of
 * that for `>` and `>=` (arm64 gt/ge and amd64 ja/jae are false on NaN, the le/lt and jbe/jb that invert them are true),
 * so a float `<` or `<=` swaps its operands into `>` or `>=`, and a float BLT or BLE only ever inverts a BGE or BGT.
 */
static ast_expr_op_t float_cmp_canonical(ast_expr_op_t op, lir_operand_t **left, lir_operand_t **right) {
    if (op != AST_OP_LT && op != AST_OP_LE) {
        return op;
    }
    lir_operand_t *t = *left;
    *left = *right;
    *right = t;
    return op == AST_OP_LT ? AST_OP_GT : AST_OP_GE;
}

lir_opcode_t ast_op_to_if_alert[] = {
    [AST_OP_LT] = LIR_OPCODE_BGE,
    [AST_OP_LE] = LIR_OPCODE_BGT,
    [AST_OP_GT] = LIR_OPCODE_BLE,
    [AST_OP_GE] = LIR_OPCODE_BLT,
    [AST_OP_EE] = LIR_OPCODE_BNE,
    [AST_OP_NE] = LIR_OPCODE_BEE,
};

typedef struct {
    slice_t *defer_stmts; // ast_defer_stmt_t*
    uint16_t continue_depth;
    uint16_t break_depth;
    uint16_t ret_depth;
    // set while this scope's defer bodies are being emitted. an errable call inside a defer
    // body emits its own unwind, which walks the scope stack again and would re-enter the scope
    // that is emitting it, recursing until the compiler's stack runs out.
    bool emitting;
} linear_defer_scope_t;

typedef enum {
    LINEAR_UNWIND_MODE_ALL = 1,
    LINEAR_UNWIND_MODE_BREAK,
    LINEAR_UNWIND_MODE_CONTINUE,
    LINEAR_UNWIND_MODE_RET,
} linear_unwind_mode_t;

static linear_defer_scope_t *linear_defer_scope_new(module_t *m) {
    linear_defer_scope_t *scope = NEW(linear_defer_scope_t);
    scope->defer_stmts = slice_new();
    scope->continue_depth = m->current_closure->continue_labels->count;
    scope->break_depth = m->current_closure->break_labels->count;
    scope->ret_depth = m->current_closure->ret_labels->count;
    return scope;
}

static void linear_emit_defer_stmt(module_t *m, ast_defer_stmt_t *defer_stmt);

static void linear_emit_scope_defer_stmts(module_t *m, linear_defer_scope_t *scope) {
    if (scope->emitting) {
        return;
    }

    scope->emitting = true;
    for (int i = scope->defer_stmts->count - 1; i >= 0; --i) {
        ast_defer_stmt_t *defer_stmt = scope->defer_stmts->take[i];
        linear_emit_defer_stmt(m, defer_stmt);
    }
    scope->emitting = false;
}

static void linear_defer_scope_enter(module_t *m) {
    linear_defer_scope_t *scope = linear_defer_scope_new(m);
    stack_push(m->current_closure->defer_scopes, scope);
}

static void linear_defer_scope_leave(module_t *m) {
    linear_defer_scope_t *scope = stack_pop(m->current_closure->defer_scopes);
    if (!scope) {
        return;
    }
    linear_emit_scope_defer_stmts(m, scope);
}

static void linear_defer_register(module_t *m, ast_defer_stmt_t *defer_stmt) {
    linear_defer_scope_t *scope = stack_top(m->current_closure->defer_scopes);
    LINEAR_ASSERTF(scope, "defer must be in a lexical scope");
    slice_push(scope->defer_stmts, defer_stmt);
}

static void linear_emit_defer_stmt(module_t *m, ast_defer_stmt_t *defer_stmt) {
    linear_body(m, defer_stmt->body);
}

static bool linear_scope_need_unwind(linear_defer_scope_t *scope, linear_unwind_mode_t mode, uint16_t depth) {
    switch (mode) {
        case LINEAR_UNWIND_MODE_ALL: {
            return true;
        }
        case LINEAR_UNWIND_MODE_BREAK: {
            return scope->break_depth >= depth;
        }
        case LINEAR_UNWIND_MODE_CONTINUE: {
            return scope->continue_depth >= depth;
        }
        case LINEAR_UNWIND_MODE_RET: {
            return scope->ret_depth >= depth;
        }
        default: {
            return false;
        }
    }
}

static void linear_unwind_scopes(module_t *m, linear_unwind_mode_t mode, uint16_t depth) {
    ct_stack_t *defer_scopes = m->current_closure->defer_scopes;
    if (stack_empty(defer_scopes)) {
        return;
    }

    for (stack_node *node = defer_scopes->top->next; node != NULL; node = node->next) {
        linear_defer_scope_t *scope = node->value;
        if (!linear_scope_need_unwind(scope, mode, depth)) {
            continue;
        }
        linear_emit_scope_defer_stmts(m, scope);
    }
}

static void linear_unwind_all(module_t *m) {
    linear_unwind_scopes(m, LINEAR_UNWIND_MODE_ALL, 0);
}

static void linear_unwind_to_break_depth(module_t *m, uint16_t depth) {
    linear_unwind_scopes(m, LINEAR_UNWIND_MODE_BREAK, depth);
}

static void linear_unwind_to_continue_depth(module_t *m, uint16_t depth) {
    linear_unwind_scopes(m, LINEAR_UNWIND_MODE_CONTINUE, depth);
}

static void linear_unwind_to_ret_depth(module_t *m, uint16_t depth) {
    linear_unwind_scopes(m, LINEAR_UNWIND_MODE_RET, depth);
}

// An index out of range jumps to the catch right after the access, or ends the program in the runtime.
static void linear_index_out(module_t *m, lir_operand_t *index_target, lir_operand_t *length_target, char *catch_label) {
    if (catch_label) {
        OP_PUSH(lir_op_bal(lir_label_operand(catch_label, true)));
        return;
    }

    push_rt_call(m, RT_CALL_THROW_INDEX_OUT_ERROR, NULL, 2, index_target, length_target);
    OP_PUSH(lir_op_bal(lir_label_operand(m->current_closure->error_label, true)));
}

/**
 * The element at index of the elements size bytes apart from data: with mem_type its memory operand, else its address.
 * A constant index is an offset. A load or store takes [data + index * size] itself where the target has the
 * addressing (amd64, arm64) for a size of 1, 2, 4 or 8; else the address is data + index shifted, or multiplied for a
 * size that is no power of two
 */
static lir_operand_t *linear_element(module_t *m, lir_operand_t *data, lir_operand_t *index, int64_t size,
                                     type_t *mem_type) {
    if (index->assert_type == LIR_OPERAND_IMM) {
        int64_t offset = ((lir_imm_t *) index->value)->int_value * size;
        // an address takes a 32 bit displacement (amd64), a larger offset is added first
        if (mem_type && offset >= INT32_MIN && offset <= INT32_MAX) {
            return indirect_addr_operand(m, *mem_type, data, offset);
        }
        lir_operand_t *result = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
        OP_PUSH(lir_op_new(LIR_OPCODE_ADD, data, int_operand(offset), result));
        return mem_type ? indirect_addr_operand(m, *mem_type, result, 0) : result;
    }

    int shift = 0;
    while (shift < 63 && ((int64_t) 1 << shift) < size) {
        shift++;
    }
    bool pow2 = ((int64_t) 1 << shift) == size;

    if (mem_type && pow2 && size <= 8 && BUILD_ARCH != ARCH_RISCV64 && index->assert_type == LIR_OPERAND_VAR) {
        lir_operand_t *operand = indirect_addr_operand(m, *mem_type, data, 0);
        lir_indirect_addr_t *addr = operand->value;
        addr->index = index;
        addr->scale = (uint8_t) size;
        return operand;
    }

    lir_operand_t *offset = index;
    if (size != 1) {
        offset = temp_var_operand(m, type_kind_new(TYPE_INT));
        if (pow2) {
            OP_PUSH(lir_op_new(LIR_OPCODE_USHL, index, int_operand(shift), offset));
        } else {
            OP_PUSH(lir_op_new(LIR_OPCODE_MUL, index, int_operand(size), offset));
        }
    }

    lir_operand_t *result = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
    OP_PUSH(lir_op_new(LIR_OPCODE_ADD, data, offset, result));
    return mem_type ? indirect_addr_operand(m, *mem_type, result, 0) : result;
}

static lir_operand_t *
linear_inline_arr_element_addr_not_check(module_t *m, lir_operand_t *arr_target, lir_operand_t *index_target,
                                         type_t arr_type, type_t *mem_type) {
    assert(arr_type.kind == TYPE_ARR);
    assert(arr_target->assert_type != LIR_OPERAND_SYMBOL_VAR);

    int64_t index_storage_size = operand_type_storage_size(index_target);
    if (index_storage_size < POINTER_SIZE) {
        lir_operand_t *temp_index_target = temp_var_operand(m, type_kind_new(TYPE_INT));
        OP_PUSH(lir_op_uext(temp_index_target, index_target));
        index_target = temp_index_target;
    }

    return linear_element(m, arr_target, index_target, arr_type.array->element_type.storage_size, mem_type);
}

static lir_operand_t *
linear_inline_arr_element_addr(module_t *m, lir_operand_t *arr_target, lir_operand_t *index_target, type_t arr_type,
                               char *catch_label, type_t *mem_type) {
    assert(arr_type.kind == TYPE_ARR);
    assert(arr_target->assert_type != LIR_OPERAND_SYMBOL_VAR);

    int64_t index_storage_size = operand_type_storage_size(index_target);
    if (index_storage_size < POINTER_SIZE) {
        lir_operand_t *temp_index_target = temp_var_operand(m, type_kind_new(TYPE_INT));
        OP_PUSH(lir_op_uext(temp_index_target, index_target));
        index_target = temp_index_target;
    }

    // get vec length
    lir_operand_t *length_target = int_operand(arr_type.array->length);

    // index < length (unsigned, a negative index is out too) goes on
    char *cmd_label_ident = lir_label_ident(m->current_closure, ".index");
    char *end_label_ident = str_connect(cmd_label_ident, LABEL_END_SUFFIX);
    OP_PUSH(lir_op_new(LIR_OPCODE_BULT, index_target, length_target, lir_label_operand(end_label_ident, true)));

    // TODO 共用 index out error handle label, 也就是有错误直接 goto 到这个地方，而不需要生成成百上千个
    linear_index_out(m, index_target, length_target, catch_label);
    OP_PUSH(lir_op_label(end_label_ident, true));

    return linear_element(m, arr_target, index_target, arr_type.array->element_type.storage_size, mem_type);
}

// the memory operand o is to this part of a vec
static lir_operand_t *vec_part_operand(lir_operand_t *o, lir_vec_part part) {
    if (o->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
        ((lir_indirect_addr_t *) o->value)->vec_part = part;
    }
    return o;
}

static lir_operand_t *
linear_inline_vec_element_addr_no_check(module_t *m, lir_operand_t *vec_target, lir_operand_t *index_target,
                                        type_t vec_element_type, type_t *mem_type) {
    assert(vec_element_type.kind > 0);

    int64_t index_storage_size = operand_type_storage_size(index_target);
    if (index_storage_size < POINTER_SIZE) {
        lir_operand_t *temp_index_target = temp_var_operand(m, type_kind_new(TYPE_INT));
        OP_PUSH(lir_op_uext(temp_index_target, index_target));

        index_target = temp_index_target;
    }

    if (vec_target->assert_type == LIR_OPERAND_SYMBOL_VAR) {
        // global vec copy to temp
        lir_operand_t *temp_vec_target = temp_var_operand(m, type_new(TYPE_VEC, &vec_element_type));
        OP_PUSH(lir_op_move(temp_vec_target, vec_target));
        vec_target = temp_vec_target;
    }

    lir_operand_t *data_ptr = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
    lir_operand_t *data_src = vec_part_operand(
            indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), vec_target, offsetof(n_vec_t, data)), LIR_VEC_DATA);
    OP_PUSH(lir_op_move(data_ptr, data_src));
    lir_operand_t *element = linear_element(m, data_ptr, index_target, vec_element_type.storage_size, mem_type);
    return mem_type ? vec_part_operand(element, LIR_VEC_ELEMENT) : element;
}


static lir_operand_t *
linear_inline_vec_element_addr(module_t *m, lir_operand_t *vec_target, lir_operand_t *index_target,
                               type_t vec_element_type, char *catch_label, type_t *mem_type) {
    assert(vec_element_type.kind > 0);

    int64_t index_storage_size = operand_type_storage_size(index_target);
    if (index_storage_size < POINTER_SIZE) {
        lir_operand_t *temp_index_target = temp_var_operand(m, type_kind_new(TYPE_INT));
        OP_PUSH(lir_op_uext(temp_index_target, index_target));

        index_target = temp_index_target;
    }

    if (vec_target->assert_type == LIR_OPERAND_SYMBOL_VAR) {
        // global vec copy to temp
        lir_operand_t *temp_vec_target = temp_var_operand(m, type_new(TYPE_VEC, &vec_element_type));
        OP_PUSH(lir_op_move(temp_vec_target, vec_target));
        vec_target = temp_vec_target;
    }

    // get vec length
    lir_operand_t *length_target = temp_var_operand(m, type_kind_new(TYPE_INT));
    lir_operand_t *length_src = vec_part_operand(
            indirect_addr_operand(m, type_kind_new(TYPE_INT), vec_target, offsetof(n_vec_t, length)), LIR_VEC_LENGTH);
    OP_PUSH(lir_op_move(length_target, length_src));

    // index < length (unsigned, a negative index is out too) goes on
    char *cmd_label_ident = lir_label_ident(m->current_closure, ".index");
    char *end_label_ident = str_connect(cmd_label_ident, LABEL_END_SUFFIX);
    OP_PUSH(lir_op_new(LIR_OPCODE_BULT, index_target, length_target, lir_label_operand(end_label_ident, true)));

    linear_index_out(m, index_target, length_target, catch_label);
    OP_PUSH(lir_op_label(end_label_ident, true));

    lir_operand_t *data_ptr = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
    lir_operand_t *data_src = vec_part_operand(
            indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), vec_target, offsetof(n_vec_t, data)), LIR_VEC_DATA);
    OP_PUSH(lir_op_move(data_ptr, data_src));
    lir_operand_t *element = linear_element(m, data_ptr, index_target, vec_element_type.storage_size, mem_type);
    return mem_type ? vec_part_operand(element, LIR_VEC_ELEMENT) : element;
}

static lir_operand_t *linear_unary(module_t *m, ast_expr_t expr, lir_operand_t *target);

/**
 * - 识别 dst(target) 是否为 null
 * - 如果是栈类型的数据，比如 struct/arr 则进行整片内存区域的 copy
 * - 进行普通的 <= 8byte move inst
 * @param m
 * @param expr_type
 * @param dst
 * @param src
 * @return
 */
static lir_operand_t *linear_super_move(module_t *m, type_t t, lir_operand_t *dst, lir_operand_t *src) {
    if (!dst) {
        return src;
    }

    if (t.storage_kind == STORAGE_KIND_IND && t.storage_size > 0) {
        // 如果 dst 或者 src 是 global symbol, 则需要通过 lea 指令加载到 var 中
        if (dst->assert_type == LIR_OPERAND_SYMBOL_VAR) {
            lir_operand_t *dst_ref = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
            OP_PUSH(lir_op_lea(dst_ref, dst));
            dst = dst_ref;
        }

        if (src->assert_type == LIR_OPERAND_SYMBOL_VAR) {
            lir_operand_t *src_ref = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
            OP_PUSH(lir_op_lea(src_ref, src));
            src = src_ref;
        }

        // indirect_addr(maybe env)
        if (src->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
        }

        linked_t *temps = lir_memory_mov_type(m, t, dst, src);
        linked_concat(m->current_closure->operations, temps);
        return dst;
    }

    OP_PUSH(lir_op_move(dst, src));
    return dst;
}

static lir_operand_t *linear_default_string(module_t *m, type_t t, lir_operand_t *target) {
    if (!target) {
        target = temp_var_operand_with_alloc(m, t);
    }

    lir_operand_t *data_dst = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), target, offsetof(n_string_t, data));
    lir_operand_t *len_dst = indirect_addr_operand(m, type_kind_new(TYPE_INT64), target, offsetof(n_string_t, length));
    lir_operand_t *cap_dst =
            indirect_addr_operand(m, type_kind_new(TYPE_INT64), target, offsetof(n_string_t, capacity));
    lir_operand_t *allocator_dst = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), target,
                                                         offsetof(n_string_t, allocator));
    lir_operand_t *allocator_vtable_dst = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), target,
                                                                offsetof(n_string_t, allocator_vtable));

    OP_PUSH(lir_op_move(data_dst, int_operand(0)));
    OP_PUSH(lir_op_move(len_dst, int_operand(0)));
    OP_PUSH(lir_op_move(cap_dst, int_operand(0)));
    OP_PUSH(lir_op_move(allocator_dst, int_operand(0)));
    OP_PUSH(lir_op_move(allocator_vtable_dst, int_operand(0)));

    return target;
}

static lir_operand_t *linear_string(module_t *m, type_t t, lir_operand_t *raw_string, int64_t length,
                                    lir_operand_t *target) {
    if (!target) {
        target = temp_var_operand_with_alloc(m, t);
    }

    lir_operand_t *data_dst = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), target, offsetof(n_string_t, data));
    lir_operand_t *len_dst = indirect_addr_operand(m, type_kind_new(TYPE_INT64), target, offsetof(n_string_t, length));
    lir_operand_t *cap_dst =
            indirect_addr_operand(m, type_kind_new(TYPE_INT64), target, offsetof(n_string_t, capacity));
    lir_operand_t *allocator_dst = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), target,
                                                         offsetof(n_string_t, allocator));
    lir_operand_t *allocator_vtable_dst = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), target,
                                                                offsetof(n_string_t, allocator_vtable));

    // string 是不可变对象，literal 可以直接引用 .data 段 raw_string
    OP_PUSH(lir_op_move(data_dst, raw_string));
    OP_PUSH(lir_op_move(len_dst, int_operand(length)));
    OP_PUSH(lir_op_move(cap_dst, int_operand(length + 1)));
    // a literal owns no memory, string.deinit leaves it alone
    OP_PUSH(lir_op_move(allocator_dst, int_operand(0)));
    OP_PUSH(lir_op_move(allocator_vtable_dst, int_operand(0)));

    return target;
}

static lir_operand_t *linear_default_nullable(module_t *m, type_t t, lir_operand_t *target) {
    type_t null_type = type_kind_new(TYPE_NULL);
    uint64_t rtype_hash = type_hash_use(null_type);
    lir_operand_t *null_operand = temp_var_operand(m, null_type);
    null_operand = linear_default_operand(m, null_type, null_operand);

    // lea null operand var
    lir_operand_t *value_ref = lea_operand_pointer(m, null_operand);
    if (!target) {
        target = temp_var_operand_with_alloc(m, t);
    }

    lir_operand_t *out_ptr = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
    lir_operand_t *out_src = target;
    if (target->assert_type == LIR_OPERAND_INDIRECT_ADDR || target->assert_type == LIR_OPERAND_SYMBOL_VAR) {
        out_src = lea_operand_pointer(m, target);
    }
    OP_PUSH(lir_op_move(out_ptr, out_src));
    push_rt_call(m, RT_CALL_UNION_CASTING, NULL, 3, out_ptr, int_operand(rtype_hash), value_ref);

    return target;
}

static lir_operand_t *linear_default_any(module_t *m, type_t t, lir_operand_t *target) {
    type_t null_type = type_kind_new(TYPE_NULL);
    uint64_t rtype_hash = type_hash_use(null_type);
    lir_operand_t *null_operand = temp_var_operand(m, null_type);
    null_operand = linear_default_operand(m, null_type, null_operand);

    lir_operand_t *value_ref = lea_operand_pointer(m, null_operand);
    if (!target) {
        target = temp_var_operand_with_alloc(m, t);
    }

    lir_operand_t *out_ptr = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
    lir_operand_t *out_src = target;
    if (target->assert_type == LIR_OPERAND_INDIRECT_ADDR || target->assert_type == LIR_OPERAND_SYMBOL_VAR) {
        out_src = lea_operand_pointer(m, target);
    }
    OP_PUSH(lir_op_move(out_ptr, out_src));
    push_rt_call(m, m->is_x ? RT_CALL_ANY_CASTING_X : RT_CALL_ANY_CASTING, NULL, 3, out_ptr, int_operand(rtype_hash),
                 value_ref);

    return target;
}

static lir_operand_t *
linear_default_vec(module_t *m, type_t t, lir_operand_t *target) {
    if (!target) {
        target = temp_var_operand_with_alloc(m, t);
    }

    lir_operand_t *data_dst = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), target, offsetof(n_vec_t, data));
    lir_operand_t *len_dst = indirect_addr_operand(m, type_kind_new(TYPE_INT64), target, offsetof(n_vec_t, length));
    lir_operand_t *cap_dst = indirect_addr_operand(m, type_kind_new(TYPE_INT64), target, offsetof(n_vec_t, capacity));
    lir_operand_t *allocator_dst = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), target,
                                                         offsetof(n_vec_t, allocator));
    lir_operand_t *allocator_vtable_dst = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), target,
                                                                offsetof(n_vec_t, allocator_vtable));

    OP_PUSH(lir_op_move(data_dst, int_operand(0)));
    OP_PUSH(lir_op_move(len_dst, int_operand(0)));
    OP_PUSH(lir_op_move(cap_dst, int_operand(0)));
    OP_PUSH(lir_op_move(allocator_dst, int_operand(0)));
    OP_PUSH(lir_op_move(allocator_vtable_dst, int_operand(0)));
    return target;
}

static inline lir_operand_t *linear_lea_builtin_value_struct(module_t *m, lir_operand_t *opd) {
    if (!opd) {
        return opd;
    }

    type_t t = lir_operand_type(opd);
    if (t.kind == TYPE_MAP || t.kind == TYPE_SET || t.kind == TYPE_STRING || t.kind == TYPE_VEC) {
        return lea_operand_pointer(m, opd);
    }

    return opd;
}

static lir_operand_t *
linear_unsafe_vec_new(module_t *m, type_t t, uint64_t len, lir_operand_t *target) {
    // a vec literal owns gc managed storage, x mode has no gc to free it again,
    // so the allocator based vec<T>.alloc is the way to build one there. an empty literal
    // allocates nothing but still carries allocator=0, which sends push down the gc path.
    LINEAR_ASSERTF(!m->is_x, "vec literal is not supported in .x, use vec<T>.alloc with an allocator");

    if (!target) {
        target = temp_var_operand_with_alloc(m, t);
    }
    assert(target->assert_type == LIR_OPERAND_VAR);

    lir_operand_t *data_dst = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), target, offsetof(n_vec_t, data));
    lir_operand_t *len_dst = indirect_addr_operand(m, type_kind_new(TYPE_INT64), target, offsetof(n_vec_t, length));
    lir_operand_t *cap_dst = indirect_addr_operand(m, type_kind_new(TYPE_INT64), target, offsetof(n_vec_t, capacity));
    lir_operand_t *allocator_dst = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), target,
                                                         offsetof(n_vec_t, allocator));
    lir_operand_t *allocator_vtable_dst = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), target,
                                                                offsetof(n_vec_t, allocator_vtable));

    OP_PUSH(lir_op_move(len_dst, int_operand(len)));
    OP_PUSH(lir_op_move(cap_dst, int_operand(len)));
    OP_PUSH(lir_op_move(allocator_dst, int_operand(0)));
    OP_PUSH(lir_op_move(allocator_vtable_dst, int_operand(0)));

    if (len == 0) {
        OP_PUSH(lir_op_move(data_dst, int_operand(0)));
    } else {
        lir_operand_t *data_ptr = temp_var_operand_with_alloc(m, type_kind_new(TYPE_ANYPTR));
        lir_operand_t *element_hash = int_operand(type_hash_use(t.vec->element_type));
        lir_operand_t *len_operand = int_operand(len);
        push_rt_call(m, RT_CALL_ARRAY_NEW, data_ptr, 2, element_hash, len_operand);
        OP_PUSH(lir_op_move(data_dst, data_ptr));
    }

    return target;
}

static lir_operand_t *
linear_stack_vec_new(module_t *m, type_t t, uint64_t len, lir_operand_t *target) {
    if (!target) {
        target = temp_var_operand_with_alloc(m, t);
    }
    assert(target->assert_type == LIR_OPERAND_VAR);

    lir_operand_t *data_dst = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), target, offsetof(n_vec_t, data));
    lir_operand_t *len_dst = indirect_addr_operand(m, type_kind_new(TYPE_INT64), target, offsetof(n_vec_t, length));
    lir_operand_t *cap_dst = indirect_addr_operand(m, type_kind_new(TYPE_INT64), target, offsetof(n_vec_t, capacity));
    lir_operand_t *allocator_dst = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), target,
                                                         offsetof(n_vec_t, allocator));
    lir_operand_t *allocator_vtable_dst = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), target,
                                                                offsetof(n_vec_t, allocator_vtable));

    OP_PUSH(lir_op_move(len_dst, int_operand(len)));
    OP_PUSH(lir_op_move(cap_dst, int_operand(len)));
    OP_PUSH(lir_op_move(allocator_dst, int_operand(0)));
    OP_PUSH(lir_op_move(allocator_vtable_dst, int_operand(0)));

    if (len == 0) {
        OP_PUSH(lir_op_move(data_dst, int_operand(0)));
    } else {
        type_array_t *data_array = NEW(type_array_t);
        data_array->length = len;
        data_array->element_type = t.vec->element_type;
        type_t data_array_type = type_new(TYPE_ARR, data_array);

        lir_operand_t *data_target = temp_var_operand_with_alloc(m, data_array_type);
        lir_operand_t *data_ptr = lea_operand_pointer(m, data_target);
        OP_PUSH(lir_op_move(data_dst, data_ptr));
    }

    return target;
}

static lir_operand_t *linear_default_map(module_t *m, type_t t, lir_operand_t *target) {
    if (!target) {
        target = temp_var_operand_with_alloc(m, t);
    }

    if (target->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
        type_t base_type = lir_operand_type(target);
        lir_operand_t *temp = temp_var_operand(m, base_type);
        OP_PUSH(lir_op_lea(temp, target));
        target = temp;
    }

    lir_operand_t *hash_table_dst = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), target,
                                                          offsetof(n_map_t, hash_table));
    lir_operand_t *key_data_dst = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), target,
                                                        offsetof(n_map_t, key_data));
    lir_operand_t *value_data_dst = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), target,
                                                          offsetof(n_map_t, value_data));
    lir_operand_t *key_hash_dst = indirect_addr_operand(m, type_kind_new(TYPE_UINT64), target,
                                                        offsetof(n_map_t, key_rtype_hash));
    lir_operand_t *value_hash_dst = indirect_addr_operand(m, type_kind_new(TYPE_UINT64), target,
                                                          offsetof(n_map_t, value_rtype_hash));
    lir_operand_t *len_dst = indirect_addr_operand(m, type_kind_new(TYPE_UINT64), target, offsetof(n_map_t, length));
    lir_operand_t *cap_dst = indirect_addr_operand(m, type_kind_new(TYPE_UINT64), target, offsetof(n_map_t, capacity));

    OP_PUSH(lir_op_move(hash_table_dst, int_operand(0)));
    OP_PUSH(lir_op_move(key_data_dst, int_operand(0)));
    OP_PUSH(lir_op_move(value_data_dst, int_operand(0)));
    OP_PUSH(lir_op_move(key_hash_dst, integer_operand((uint64_t) type_hash_use(t.map->key_type), TYPE_UINT64)));
    OP_PUSH(lir_op_move(value_hash_dst, integer_operand((uint64_t) type_hash_use(t.map->value_type), TYPE_UINT64)));
    OP_PUSH(lir_op_move(len_dst, integer_operand(0, TYPE_UINT64)));
    OP_PUSH(lir_op_move(cap_dst, integer_operand(0, TYPE_UINT64)));

    return target;
}

static lir_operand_t *linear_default_set(module_t *m, type_t t, lir_operand_t *target) {
    if (!target) {
        target = temp_var_operand_with_alloc(m, t);
    }

    lir_operand_t *hash_table_dst = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), target,
                                                          offsetof(n_set_t, hash_table));
    lir_operand_t *key_data_dst = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), target,
                                                        offsetof(n_set_t, key_data));
    lir_operand_t *key_hash_dst = indirect_addr_operand(m, type_kind_new(TYPE_UINT64), target,
                                                        offsetof(n_set_t, key_rtype_hash));
    lir_operand_t *len_dst = indirect_addr_operand(m, type_kind_new(TYPE_UINT64), target, offsetof(n_set_t, length));
    lir_operand_t *cap_dst = indirect_addr_operand(m, type_kind_new(TYPE_UINT64), target, offsetof(n_set_t, capacity));

    OP_PUSH(lir_op_move(hash_table_dst, int_operand(0)));
    OP_PUSH(lir_op_move(key_data_dst, int_operand(0)));
    OP_PUSH(lir_op_move(key_hash_dst, integer_operand((uint64_t) type_hash_use(t.set->element_type), TYPE_UINT64)));
    OP_PUSH(lir_op_move(len_dst, integer_operand(0, TYPE_UINT64)));
    OP_PUSH(lir_op_move(cap_dst, integer_operand(0, TYPE_UINT64)));
    return target;
}

// a struct or array larger than this fills the zero defaults in runs of words, a smaller one field by field, which keeps
// the fields whole for the scalar replacement of src/agg_opt.c (it takes at most 16 fields of at most 8 bytes)
#define ZERO_FILL_MIN 128

typedef enum {
    ZERO_BYTE_FREE = 0, // padding: may be written or not
    ZERO_BYTE_ZERO, // the default is zero
    ZERO_BYTE_KEEP, // a value the literal gives, or a default that sets fields of its own (map, set, ...)
} zero_byte_t;

/**
 * The default of t at [target + base], as linear_default_operand writes it: the bytes that are zero are marked for
 * linear_zero_runs, the other defaults (map, set, ...) are written here and their bytes kept.
 */
static void linear_default_bytes(module_t *m, type_t t, lir_operand_t *target, int64_t base, uint8_t *bytes) {
    // an empty string or vec is all zero
    if (is_clv_default_type(t) || t.kind == TYPE_STRING || t.kind == TYPE_VEC ||
        (t.kind == TYPE_ARR && t.array->element_type.storage_kind == STORAGE_KIND_DIR)) {
        memset(bytes + base, ZERO_BYTE_ZERO, t.storage_size);
        return;
    }
    if (t.kind == TYPE_STRUCT) {
        for (int i = 0; i < t.struct_->properties->length; ++i) {
            struct_property_t *p = ct_list_value(t.struct_->properties, i);
            linear_default_bytes(m, p->type, target, base + (int64_t) type_struct_offset(t.struct_, p->name), bytes);
        }
        return;
    }
    if (t.kind == TYPE_ARR) {
        type_t element = t.array->element_type;
        for (int i = 0; i < t.array->length; ++i) {
            linear_default_bytes(m, element, target, base + i * element.storage_size, bytes);
        }
        return;
    }
    if (t.kind == TYPE_TUPLE) {
        for (int i = 0; i < t.tuple->elements->length; ++i) {
            type_t *element = ct_list_value(t.tuple->elements, i);
            linear_default_bytes(m, *element, target, base + type_tuple_offset(t.tuple, i), bytes);
        }
        return;
    }

    memset(bytes + base, ZERO_BYTE_KEEP, t.storage_size);
    lir_operand_t *dst = indirect_addr_operand(m, t, target, base);
    if (t.storage_kind == STORAGE_KIND_IND) {
        dst = lea_operand_pointer(m, dst);
    }
    linear_default_operand(m, t, dst);
}

// one op clears [target + offset, + size), see lir_zero_calls
static void linear_zero_call(module_t *m, lir_operand_t *target, int64_t offset, int64_t size) {
    type_t bytes = type_array_new(TYPE_UINT8, size);
    bytes.storage_kind = STORAGE_KIND_IND;
    bytes.storage_size = size;
    OP_PUSH(lir_op_new(LIR_OPCODE_CLV, NULL, NULL, indirect_addr_operand(m, bytes, target, offset)));
}

/**
 * Clears the runs of zero bytes, a word at a time where the run allows: [target + offset] the struct (aligned to
 * align) takes. A run takes the padding around it too, never a byte that is kept: the struct is then written
 * whole, which src/agg_opt.c needs to merge a copy of it. riscv64 only writes a word that is aligned to it. A run
 * larger than LIR_ZERO_INLINE_MAX is one op, see lir_zero_calls.
 */
static void linear_zero_runs(module_t *m, lir_operand_t *target, uint8_t *bytes, int64_t size, int64_t align) {
    int64_t widest = BUILD_ARCH == ARCH_RISCV64 ? (align < QWORD ? align : QWORD) : QWORD;
    int64_t i = 0;
    while (i < size) {
        if (bytes[i] == ZERO_BYTE_KEEP) {
            i++;
            continue;
        }
        // [i, end): the bytes up to the next kept one, cleared when a zero one is among them
        int64_t end = i;
        bool zero = false;
        while (end < size && bytes[end] != ZERO_BYTE_KEEP) {
            zero = zero || bytes[end] == ZERO_BYTE_ZERO;
            end++;
        }
        if (!zero) {
            i = end;
            continue;
        }
        if (end - i > LIR_ZERO_INLINE_MAX) {
            linear_zero_call(m, target, i, end - i);
            i = end;
        }
        while (i < end) {
            int64_t width = widest;
            while (width > 1 && (i % width != 0 || i + width > end)) {
                width /= 2;
            }
            OP_PUSH(lir_op_new(LIR_OPCODE_CLV, NULL, NULL,
                               indirect_addr_operand(m, type_kind_new(uint_kind_of(width)), target, i)));
            i += width;
        }
    }
}

// the elements of an array from `from` on get their default
static void linear_default_elements(module_t *m, type_t array_type, lir_operand_t *target, int64_t from) {
    type_t element = array_type.array->element_type;
    if (array_type.storage_size > ZERO_FILL_MIN) {
        uint8_t *bytes = malloc(array_type.storage_size);
        memset(bytes, ZERO_BYTE_KEEP, from * element.storage_size);
        for (int64_t i = from; i < array_type.array->length; ++i) {
            linear_default_bytes(m, element, target, i * element.storage_size, bytes);
        }
        linear_zero_runs(m, target, bytes, array_type.storage_size, array_type.align);
        free(bytes);
        return;
    }

    for (int64_t i = from; i < array_type.array->length; ++i) {
        lir_operand_t *dst = indirect_addr_operand(m, element, target, i * element.storage_size);
        if (element.storage_kind == STORAGE_KIND_IND) {
            dst = lea_operand_pointer(m, dst);
        }
        linear_default_operand(m, element, dst);
    }
}

static lir_operand_t *linear_default_arr(module_t *m, type_t array_type, lir_operand_t *target) {
    if (!target) {
        target = temp_var_operand_with_alloc(m, array_type);
    }
    linear_default_elements(m, array_type, target, 0);
    return target;
}

/**
 * @param m
 * @param t
 * @return
 */
static lir_operand_t *linear_struct_fill_default(module_t *m, type_t t, lir_operand_t *target, table_t *exists) {
    if (!target) {
        target = temp_var_operand_with_alloc(m, t);
    }

    assert(target);
    //    assert(target->assert_type == LIR_OPERAND_VAR);
    assert(t.kind == TYPE_STRUCT);

    if (target->assert_type == LIR_OPERAND_VAR && t.storage_size > ZERO_FILL_MIN) {
        uint8_t *bytes = calloc(t.storage_size, 1);
        for (int i = 0; i < t.struct_->properties->length; ++i) {
            struct_property_t *p = ct_list_value(t.struct_->properties, i);
            int64_t offset = (int64_t) type_struct_offset(t.struct_, p->name);
            if (exists && table_exist(exists, p->name)) {
                memset(bytes + offset, ZERO_BYTE_KEEP, p->type.storage_size);
            } else {
                linear_default_bytes(m, p->type, target, offset, bytes);
            }
        }
        linear_zero_runs(m, target, bytes, t.storage_size, t.align);
        free(bytes);
        return target;
    }

    for (int i = 0; i < t.struct_->properties->length; ++i) {
        struct_property_t *p = ct_list_value(t.struct_->properties, i);

        if (exists && table_exist(exists, p->name)) {
            continue;
        }

        uint64_t offset = type_struct_offset(t.struct_, p->name);
        lir_operand_t *dst = indirect_addr_operand(m, p->type, target, offset);
        if (p->type.storage_kind == STORAGE_KIND_IND) {
            dst = lea_operand_pointer(m, dst);
        }

        linear_default_operand(m, p->type, dst);
    }

    return target;
}

/**
 * @param m
 * @param t
 * @return
 */
static lir_operand_t *linear_default_tuple(module_t *m, type_t t, lir_operand_t *target) {
    if (!target) {
        target = temp_var_operand_with_alloc(m, t);
    }

    int64_t offset = 0;
    for (int i = 0; i < t.tuple->elements->length; ++i) {
        type_t *element = ct_list_value(t.tuple->elements, i);

        int64_t element_size = element->storage_size;
        int64_t element_align = element->align;

        // tuple 和 struct 一样需要对齐，不然没法做 gc_bits
        offset = align_up(offset, element_align);

        // 基于 target 计算 addr
        lir_operand_t *dst = indirect_addr_operand(m, *element, target, offset);
        if (element->storage_kind == STORAGE_KIND_IND) {
            dst = lea_operand_pointer(m, dst);
        }

        linear_default_operand(m, *element, dst);
        offset += element_size;
    }

    return target;
}

static inline bool has_default_operand(module_t *m, type_t t) {
    return is_clv_default_type(t) || t.kind == TYPE_STRING || t.kind == TYPE_VEC || t.kind == TYPE_ARR ||
           t.kind == TYPE_MAP || t.kind == TYPE_SET || t.kind == TYPE_STRUCT || t.kind == TYPE_TUPLE ||
           t.kind == TYPE_ANY;
}

/*
 * raw ptr 无法赋默认值
 */
static lir_operand_t *linear_default_operand(module_t *m, type_t t, lir_operand_t *target) {
    if (is_clv_default_type(t)) {
        OP_PUSH(lir_op_new(LIR_OPCODE_CLV, NULL, NULL, target));
        return target;
    }

    if (t.kind == TYPE_ANY) {
        return linear_default_any(m, t, target);
    }

    if (t.kind == TYPE_UNION && t.union_->nullable) {
        return linear_default_nullable(m, t, target);
    }

    if (t.kind == TYPE_STRING) {
        return linear_default_string(m, t, target);
    }

    if (t.kind == TYPE_VEC) {
        return linear_default_vec(m, t, target);
    }

    if (t.kind == TYPE_ARR) {
        return linear_default_arr(m, t, target);
    }

    if (t.kind == TYPE_MAP) {
        return linear_default_map(m, t, target);
    }

    if (t.kind == TYPE_SET) {
        return linear_default_set(m, t, target);
    }

    if (t.kind == TYPE_STRUCT) {
        return linear_struct_fill_default(m, t, target, NULL);
    }

    if (t.kind == TYPE_TUPLE) {
        return linear_default_tuple(m, t, target);
    }

    LINEAR_ASSERTF(false, "type '%s' must assign default value", type_format(t))
    return NULL;
}

static lir_operand_t *global_fn_symbol(module_t *m, ast_expr_t expr) {
    if (expr.assert_type != AST_EXPR_IDENT) {
        return NULL;
    }

    ast_ident *ident = expr.value;
    symbol_t *s = symbol_table_get(ident->literal);
    assertf(s, "ident %s not declare", ident->literal);
    if (s->type != SYMBOL_FN) {
        return NULL;
    }
    char *symbol_ident = ident->literal;
    ast_fndef_t *fndef = s->ast_value;
    if (fndef->linkid) {
        symbol_ident = fndef->linkid;
    }

    return lir_label_operand(symbol_ident, s->is_local);
}

// Return from the current fn with this error in the errable<T,E> it returns.
static void linear_return_error(module_t *m, type_t error_type, lir_operand_t *value) {
    closure_t *c = m->current_closure;
    assert(c->errable_storage);
    lir_operand_t *errable = linear_errable_address(m);
    lir_operand_t *tag = indirect_addr_operand(m, type_kind_new(TYPE_UINT64), errable, 0);
    char *end = lir_label_ident(m->current_closure, ".error.store.end");
    // A deferred error must not replace an error already being returned.
    OP_PUSH(lir_op_new(LIR_OPCODE_BEE, int_operand(hash_string(ERRABLE_ERROR_TAG)), tag, lir_label_operand(end, true)));
    linear_super_move(m, error_type, linear_errable_payload(m, errable, error_type), value);
    OP_PUSH(lir_op_move(tag, int_operand(hash_string(ERRABLE_ERROR_TAG))));
    OP_PUSH(lir_op_label(end, true));
    linear_unwind_all(m);
    OP_PUSH(lir_op_bal(lir_label_operand(c->error_label, true)));
}

static void linear_has_panic(module_t *m) {
    assertf(m->current_line < 1000000, "line '%d' exception", m->current_line);
    assertf(m->current_column < 1000000, "column '%d' exception", m->current_line);

    char *error_path = m->current_closure->fndef->rel_path ? m->current_closure->fndef->rel_path : m->rel_path;
    lir_operand_t *path_operand = string_operand(error_path, strlen(error_path));
    lir_operand_t *fn_name_operand = string_operand(m->current_closure->fndef->fn_name_with_pkg,
                                                    strlen(m->current_closure->fndef->fn_name_with_pkg));
    lir_operand_t *line_operand = int_operand(m->current_line);
    lir_operand_t *column_operand = int_operand(m->current_column);

    // 不可抢占，也不 yield，所以不需要添加任何勾子。
    // 如果没有被 catch, hash_error 直接 panic 并退出程序执行, 从而提醒 coder 及时处理错误
    push_rt_call(m, RT_CALL_CO_HAS_PANIC, NULL, 4, path_operand, fn_name_operand, line_operand, column_operand);
}

// The expression a catch follows takes the catch's label before its operands are linearized, so a
// panic in an operand is not caught.
static char *linear_take_catch_panic(module_t *m) {
    char *catch_label = m->current_closure->catch_panic_label;
    m->current_closure->catch_panic_label = NULL;
    return catch_label;
}

// After a runtime call that can panic: the catch right after the expression takes a failure, which the
// call reports by returning fail; otherwise co_has_panic ends the program.
static void linear_check_panic(module_t *m, char *catch_label, lir_operand_t *result, lir_operand_t *fail) {
    if (!catch_label) {
        linear_has_panic(m);
        return;
    }

    OP_PUSH(lir_op_new(LIR_OPCODE_BEE, fail, result, lir_label_operand(catch_label, true)));
}


// Calls a runtime fn with where the current expression is: its path, fn name, line and column.
static void linear_rt_call_at(module_t *m, char *rt_call, lir_operand_t *result) {
    assertf(m->current_line < 1000000, "line '%d' exception", m->current_line);
    assertf(m->current_column < 1000000, "column '%d' exception", m->current_line);

    char *error_path = m->current_closure->fndef->rel_path ? m->current_closure->fndef->rel_path : m->rel_path;
    lir_operand_t *path_operand = string_operand(error_path, strlen(error_path));
    lir_operand_t *fn_name_operand = string_operand(m->current_closure->fndef->fn_name_with_pkg,
                                                    strlen(m->current_closure->fndef->fn_name_with_pkg));
    lir_operand_t *line_operand = int_operand(m->current_line);
    lir_operand_t *column_operand = int_operand(m->current_column);

    // 不可抢占，也不 yield，所以不需要添加任何勾子。
    push_rt_call(m, rt_call, result, 4, path_operand, fn_name_operand, line_operand, column_operand);
}

// A shared .n variable needs a GC cell, which &x points into too. Another
// address-taken scalar needs a single stack slot so all reads and writes use
// the address captured by &x.
static void linear_bind_local_storage(module_t *m, ast_var_decl_t *var_decl, bool is_param) {
    symbol_t *s = linear_symbol(m, var_decl->ident);
    assertf(s, "ident %s not declare", var_decl->ident);
    assert(s->type == SYMBOL_VAR);
    ast_var_decl_t *symbol_var = s->ast_value;

    if (symbol_var->address_taken && !symbol_var->shared_capture) {
        type_array_t *cell = NEW(type_array_t);
        cell->element_type = symbol_var->type;
        cell->length = 1;
        type_t cell_type = type_new(TYPE_ARR, cell);
        lir_operand_t *slot = temp_var_operand_with_alloc(m, cell_type);
        linear_set_storage(m, symbol_var, slot);
        lir_operand_t *dst = indirect_addr_operand(m, symbol_var->type, slot, 0);
        OP_PUSH(lir_op_move(dst, lir_var_operand(m, var_decl->ident)));
        return;
    }

    // Local aggregates already have storage from linear_var_decl.
    if (!symbol_var->shared_capture || (!is_param && symbol_var->type.storage_kind == STORAGE_KIND_IND)) {
        return;
    }

    type_t heap_type = type_refof(symbol_var->type);
    if (symbol_var->type.storage_kind == STORAGE_KIND_IND) {
        heap_type = symbol_var->type;
    }

    // 由于数据在堆中分配，所以不需要调用 temp_var_operand_with_alloc 触发栈分配
    lir_operand_t *heap_operand = temp_var_operand(m, heap_type);
    linear_set_storage(m, symbol_var, heap_operand);

    lir_operand_t *temp_operand = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));

    // - 基于原始类型申请堆空间,此时 temp_operand 时一个指针类型
    uint64_t rtype_hash = type_hash_use(symbol_var->type);
    push_rt_call(m, RT_CALL_GC_MALLOC, temp_operand, 1, int_operand(rtype_hash));
    OP_PUSH(lir_op_move(heap_operand, temp_operand));

    // - mov src 则是原始数据
    lir_operand_t *src = lir_var_operand(m, var_decl->ident);
    lir_operand_t *dst = heap_operand;
    if (var_decl->type.storage_kind != STORAGE_KIND_IND) {
        dst = indirect_addr_operand(m, var_decl->type, heap_operand, 0);
    }

    linear_store(m, var_decl->type, dst, src);
}

/**
 * 对于小于 8byte 类型的变量，可以直接将其值存储在 虚拟寄存器中.
 * 对于大于 8byte 类型的变量 (比如 struct/array) 通常需要在栈上申请空间, 虚拟寄存器中存储的是对应的栈地址
 * int a;
 * float b;
 * person a;
 * @param c
 * @param var_decl
 * @return
 */
static lir_operand_t *linear_var_decl(module_t *m, ast_var_decl_t *var_decl) {
    lir_operand_t *target = lir_var_operand(m, var_decl->ident);

    // 读取符号判断在堆上分配还是在栈上分配
    lir_var_t *var = target->value;
    symbol_t *s = linear_symbol(m, var->ident);
    assert(s->type == SYMBOL_VAR);
    ast_var_decl_t *symbol_var = s->ast_value;

    if (var_decl->type.storage_kind == STORAGE_KIND_IND) {
        if (lir_in_heap(m, symbol_var->type)) {
            uint64_t rtype_hash = type_hash_use(var->type);
            // 更新类型避免在 lower 被识别成 struct 进行 amd64 下的特殊值传递
            type_t temp_type = var->type;
            var->type = type_kind_new(TYPE_ANYPTR);
            // gc malloc 的结果是指针，所以不能按照 target 来处理，至少 type 需要抵消掉
            push_rt_call(m, RT_CALL_GC_MALLOC, target, 1, int_operand(rtype_hash));
            // 恢复 type, 后续的 struct 需要作为 struct 使用

            var->type = temp_type;
        } else {
            OP_PUSH(lir_stack_alloc(m->current_closure, var_decl->type, target));
        }

        return target;
    }

    return target;
}

/**
 * @param m
 * @param expr
 * @return
 */
static lir_operand_t *linear_fn_value(module_t *m, ast_fndef_t *fndef, lir_operand_t *target);

// an expression that names temp, a var of type t the compiler made
static ast_expr_t *linear_temp_ident_expr(module_t *m, int line, int column, lir_operand_t *temp, type_t t) {
    assert(temp->assert_type == LIR_OPERAND_VAR);
    char *ident = ((lir_var_t *) temp->value)->ident;
    linear_set_symbol(m, ident, t);
    ast_expr_t *expr = ast_ident_expr(line, column, ident);
    expr->type = t;
    return expr;
}

static lir_operand_t *linear_ident(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_ident *ident = expr.value;
    symbol_t *s = linear_symbol(m, ident->literal);
    assertf(s, "ident %s not declare", ident->literal);

    // an errset is its id, an immediate
    if (s->type == SYMBOL_ERRSET) {
        ast_errset_stmt_t *errset = s->ast_value;
        return linear_super_move(m, expr.type, target, integer_operand(errset->id, TYPE_UINT32));
    }

    if (s->type == SYMBOL_FN) {
        return linear_fn_value(m, s->ast_value, target);
    }

    if (s->type == SYMBOL_VAR) {
        ast_var_decl_t *symbol_var = s->ast_value;
        if (s->is_local) {
            lir_var_t *storage = linear_storage(m, symbol_var);
            if (storage) {
                lir_operand_t *src = operand_new(LIR_OPERAND_VAR, lir_var_typed(storage->ident, storage->type));
                if (symbol_var->type.storage_kind != STORAGE_KIND_IND) {
                    src = indirect_addr_operand(m, symbol_var->type, src, 0);
                }
                return linear_super_move(m, expr.type, target, src);
            }

            lir_operand_t *src = lir_var_operand(m, ident->literal);
            return linear_super_move(m, expr.type, target, src);
        } else {
            lir_symbol_var_t *symbol = NEW(lir_symbol_var_t);
            symbol->ident = ident->literal;
            symbol->t = symbol_var->type;
            lir_operand_t *src = operand_new(LIR_OPERAND_SYMBOL_VAR, symbol);

            if (symbol_var->type.storage_kind == STORAGE_KIND_IND) {
                // 如果是 struct/arr 则直接返回 symbol 的地址, 并且继承原始类型, 而不是作为 void ptr
                // src_ref 此时是一个 var, 其中存储了一个地址，指向了 global data 中的一块内存区域
                // 总而言之返回的 src_ref 不再是 symbol_var 类型，而是 var 类型
                lir_operand_t *src_ref = temp_var_operand(m, symbol_var->type);
                OP_PUSH(lir_op_lea(src_ref, src));

                return linear_super_move(m, expr.type, target, src_ref);
            }

            // src 中直接存储了目标的值，如 int 类型就是 int 的值， vec 类型就是 vec 的指针
            return linear_super_move(m, expr.type, target, src);
        }
    }
    assertf(false, "ident %s exception", ident);
    exit(1);
}

// x code stores without barriers. it holds no gc value: it cannot allocate one (no gc_malloc, no heap escape of a
// local), it calls .n only through go, which takes and returns no gc type, and its frames have no safepoint the gc
// scans at. the coroutine closure of a go in an .x file is .n code (is_x false), so it keeps its barriers.
static bool linear_barrier_free(module_t *m) {
    return m->current_closure ? m->current_closure->fndef->is_x : m->is_x;
}

// a single pointer stored where the gc may have scanned already
static bool linear_need_barrier_ptr(module_t *m, type_t t) {
    return !linear_barrier_free(m) && is_gc_alloc(t.kind);
}

// a value with pointers, such as a string or a struct, copied as a block where the gc may have scanned already
static bool linear_need_barrier_rtype(module_t *m, type_t t) {
    return !linear_barrier_free(m) && t.storage_kind == STORAGE_KIND_IND && ct_rtype_has_ptr(t);
}

static lir_operand_t *linear_value_ref(module_t *module, lir_operand_t *operand) {
    if (operand->assert_type == LIR_OPERAND_VAR && lir_operand_type(operand).storage_kind != STORAGE_KIND_IND) {
        return operand;
    }
    return lea_operand_pointer(module, operand);
}

/**
 * write_barrier_rtype applies the hybrid barrier before copying a value with pointers.
 * @param dst_ref the address the value goes to
 * @param src the value
 */
static void linear_write_barrier_rtype(module_t *m, type_t t, lir_operand_t *dst_ref, lir_operand_t *src) {
    lir_operand_t *src_ref = linear_value_ref(m, src);
    push_rt_call(m, RT_CALL_WRITE_BARRIER_RTYPE, NULL, 4, dst_ref, src_ref, int_operand(t.storage_size),
                 int_operand(type_hash_use(t)));
}

static void linear_store(module_t *module, type_t type, lir_operand_t *dst, lir_operand_t *src) {
    if (linear_need_barrier_ptr(module, type)) {
        push_rt_call(module, RT_CALL_WRITE_BARRIER, NULL, 2, lea_operand_pointer(module, dst), src);
    } else if (linear_need_barrier_rtype(module, type)) {
        lir_operand_t *dst_ref = linear_value_ref(module, dst);
        linear_write_barrier_rtype(module, type, dst_ref, src);
    } else {
        linear_super_move(module, type, dst, src);
    }
}

/**
 * Whether evaluating e may read memory: anything but literals, locals and the operators over them. What it does not
 * know reads.
 */
static bool linear_expr_reads_memory(ast_expr_t *e) {
    switch (e->assert_type) {
        case AST_EXPR_LITERAL:
        case AST_EXPR_IDENT:
        case AST_MACRO_EXPR_SIZEOF:
        case AST_MACRO_EXPR_OFFSETOF:
        case AST_MACRO_EXPR_REFLECT_HASH:
        case AST_MACRO_EXPR_TYPE_EQ:
        case AST_MACRO_EXPR_DEFAULT:
            return false;
        case AST_EXPR_BINARY: {
            ast_binary_expr_t *b = e->value;
            return linear_expr_reads_memory(&b->left) || linear_expr_reads_memory(&b->right);
        }
        case AST_EXPR_UNARY: {
            ast_unary_expr_t *u = e->value;
            return u->op == AST_OP_IA || linear_expr_reads_memory(&u->operand);
        }
        case AST_EXPR_AS: {
            ast_as_expr_t *a = e->value;
            return linear_expr_reads_memory(&a->src);
        }
        case AST_EXPR_TERNARY: {
            ast_ternary_expr_t *t = e->value;
            return linear_expr_reads_memory(&t->condition) || linear_expr_reads_memory(&t->consequent) ||
                   linear_expr_reads_memory(&t->alternate);
        }
        case AST_EXPR_STRUCT_NEW: {
            ast_struct_new_t *s = e->value;
            for (int i = 0; i < s->properties->length; ++i) {
                struct_property_t *p = ct_list_value(s->properties, i);
                if (p->right && linear_expr_reads_memory(p->right)) return true;
            }
            return false;
        }
        case AST_EXPR_TUPLE_NEW:
        case AST_EXPR_ARRAY_NEW: {
            list_t *elements = e->assert_type == AST_EXPR_TUPLE_NEW ? ((ast_tuple_new_t *) e->value)->elements
                                                                     : ((ast_array_new_t *) e->value)->elements;
            for (int i = 0; i < elements->length; ++i) {
                if (linear_expr_reads_memory(ct_list_value(elements, i))) return true;
            }
            return false;
        }
        default:
            return true;
    }
}

// Whether e gives the same when it is evaluated again and does nothing else: variables, literals and the fields, elements
// and operators over them. What it does not know, a call above all, is evaluated once.
static bool linear_expr_repeatable(ast_expr_t *e) {
    switch (e->assert_type) {
        case AST_EXPR_LITERAL:
        case AST_EXPR_IDENT:
        case AST_EXPR_ENV_ACCESS:
        case AST_MACRO_EXPR_SIZEOF:
        case AST_MACRO_EXPR_OFFSETOF:
            return true;
        case AST_EXPR_BINARY: {
            ast_binary_expr_t *b = e->value;
            return linear_expr_repeatable(&b->left) && linear_expr_repeatable(&b->right);
        }
        case AST_EXPR_UNARY:
            return linear_expr_repeatable(&((ast_unary_expr_t *) e->value)->operand);
        case AST_EXPR_AS:
            return linear_expr_repeatable(&((ast_as_expr_t *) e->value)->src);
        case AST_EXPR_STRUCT_SELECT:
            return linear_expr_repeatable(&((ast_struct_select_t *) e->value)->instance);
        case AST_EXPR_TUPLE_ACCESS:
            return linear_expr_repeatable(&((ast_tuple_access_t *) e->value)->left);
        case AST_EXPR_VEC_ACCESS:
        case AST_EXPR_ARRAY_ACCESS: {
            ast_vec_access_t *a = e->value;
            return linear_expr_repeatable(&a->left) && linear_expr_repeatable(&a->index);
        }
        case AST_EXPR_MAP_ACCESS: {
            ast_map_access_t *a = e->value;
            return linear_expr_repeatable(&a->left) && linear_expr_repeatable(&a->key);
        }
        default:
            return false;
    }
}

// Whether e keeps its value while other code of the fn runs: a literal, or a variable that nothing else can write
static bool linear_expr_fixed(module_t *m, ast_expr_t *e) {
    if (e->assert_type != AST_EXPR_IDENT) {
        return e->assert_type == AST_EXPR_LITERAL;
    }
    symbol_t *s = linear_symbol(m, ((ast_ident *) e->value)->literal);
    if (s->type != SYMBOL_VAR || !s->is_local) {
        return false;
    }
    ast_var_decl_t *var = s->ast_value;
    return !var->shared_capture && !var->address_taken;
}

// The value of e in a temp, unless e stays what it is
static ast_expr_t linear_value_once(module_t *m, ast_expr_t e) {
    if (linear_expr_fixed(m, &e)) {
        return e;
    }
    lir_operand_t *value = temp_var_operand_with_alloc(m, e.type);
    linear_expr(m, e, value);
    return *linear_temp_ident_expr(m, e.line, e.column, value, e.type);
}

static ast_expr_t linear_place_once(module_t *m, ast_expr_t e);

// What a place lies in: a place too, or the pointer to it
static ast_expr_t linear_base_once(module_t *m, ast_expr_t e) {
    bool pointer = e.type.kind == TYPE_REF || e.type.kind == TYPE_PTR;
    return pointer ? linear_value_once(m, e) : linear_place_once(m, e);
}

// The place e names, for one that is read and then written: the pointer, index or key it is found by is evaluated here.
// The tree of e stays as it is, others can use it too.
static ast_expr_t linear_place_once(module_t *m, ast_expr_t e) {
    switch (e.assert_type) {
        case AST_EXPR_IDENT:
        case AST_EXPR_ENV_ACCESS:
            return e;
        case AST_EXPR_STRUCT_SELECT: {
            ast_struct_select_t *select = e.value = COPY_NEW(ast_struct_select_t, e.value);
            select->instance = linear_base_once(m, select->instance);
            return e;
        }
        case AST_EXPR_TUPLE_ACCESS: {
            ast_tuple_access_t *access = e.value = COPY_NEW(ast_tuple_access_t, e.value);
            access->left = linear_base_once(m, access->left);
            return e;
        }
        case AST_EXPR_VEC_ACCESS:
        case AST_EXPR_ARRAY_ACCESS: {
            ast_vec_access_t *access = e.value = COPY_NEW(ast_vec_access_t, e.value);
            access->left = linear_base_once(m, access->left);
            access->index = linear_value_once(m, access->index);
            return e;
        }
        case AST_EXPR_MAP_ACCESS: {
            ast_map_access_t *access = e.value = COPY_NEW(ast_map_access_t, e.value);
            access->left = linear_base_once(m, access->left);
            access->key = linear_value_once(m, access->key);
            return e;
        }
        case AST_EXPR_UNARY: {
            ast_unary_expr_t *unary = e.value = COPY_NEW(ast_unary_expr_t, e.value);
            unary->operand = linear_value_once(m, unary->operand);
            return e;
        }
        default:
            return linear_value_once(m, e); // a struct a call returns
    }
}

/**
 * The right side of an assignment that is built in the place it writes: a struct, tuple or array literal stores its
 * parts there one by one, so a part that reads that place, as in p.a = pt{x: p.a.y, y: p.a.x}, would read what an
 * earlier part stored. Such a literal reads every part that reads memory before it stores any (literal_reads_first).
 */
static void linear_in_place(module_t *m, ast_expr_t right, lir_operand_t *dst) {
    bool literal = right.assert_type == AST_EXPR_STRUCT_NEW || right.assert_type == AST_EXPR_TUPLE_NEW ||
                   right.assert_type == AST_EXPR_ARRAY_NEW;
    m->literal_reads_first = literal && linear_expr_reads_memory(&right);
    linear_expr(m, right, dst);
    m->literal_reads_first = false;
}

/**
 * The literal being built takes literal_reads_first: with it, the parts that read memory are read now, a value into a
 * register and an aggregate into a temp of its own, and the literal stores them after. NULL without; a part that
 * reads nothing is NULL and built in place.
 */
static lir_operand_t **linear_literal_reads_first(module_t *m, lir_operand_t *target, int count,
                                                  ast_expr_t *(*part)(void *, int, type_t *), void *of) {
    bool first = m->literal_reads_first;
    m->literal_reads_first = false;
    if (!first || !target) return NULL;
    lir_operand_t **early = mallocz(sizeof(lir_operand_t *) * (count > 0 ? count : 1));
    for (int i = 0; i < count; ++i) {
        type_t t;
        ast_expr_t *e = part(of, i, &t);
        if (!e || !linear_expr_reads_memory(e)) continue;
        early[i] = t.storage_kind == STORAGE_KIND_IND ? temp_var_operand_with_alloc(m, t) : temp_var_operand(m, t);
        linear_expr(m, *e, early[i]);
    }
    return early;
}

static ast_expr_t *linear_struct_part(void *of, int i, type_t *t) {
    struct_property_t *p = ct_list_value(((ast_struct_new_t *) of)->properties, i);
    *t = p->type;
    return p->right;
}

static ast_expr_t *linear_list_part(void *of, int i, type_t *t) {
    ast_expr_t *e = ct_list_value((list_t *) of, i);
    *t = e->type;
    return e;
}

/**
 * The header of the vec an access indexes. `(*p)[i]` takes the address p holds: *p by itself is a copy of the header,
 * and one made before the index and the value are, which may push to the vec
 */
static lir_operand_t *linear_vec_place(module_t *m, ast_expr_t left) {
    if (left.assert_type != AST_EXPR_UNARY || ((ast_unary_expr_t *) left.value)->op != AST_OP_IA ||
        left.type.storage_kind != STORAGE_KIND_IND) {
        return linear_expr(m, left, NULL);
    }
    lir_operand_t *ptr = linear_expr(m, ((ast_unary_expr_t *) left.value)->operand, NULL);
    lir_operand_t *vec = temp_var_operand(m, left.type);
    OP_PUSH(lir_op_move(vec, ptr));
    return vec;
}

/**
 * - 一旦将 addr 地址暴露出来，如果在 linear_expr 中存在 list push 操作就会造成 list.data 整体迁移，导致 addr 地址失效
 * - 应该总是优先编译右值，然后将右值 move 到左值中，避免出现 addr grow 的问题
 * @param m
 * @param stmt
 */
static void linear_vec_assign(module_t *m, ast_assign_stmt_t *stmt) {
    ast_vec_access_t *vec_access = stmt->left.value;
    lir_operand_t *vec_target = linear_vec_place(m, vec_access->left);
    lir_operand_t *index_target = linear_expr(m, vec_access->index, NULL);
    type_t vec_element_type = vec_access->element_type;
    lir_operand_t *src = linear_expr(m, stmt->right, NULL);

    // target 中保存的是一个指针数据，指向的类型是 right.type; an element stored directly gets its memory operand
    bool barrier = !linear_barrier_free(m) &&
                   (vec_element_type.storage_kind == STORAGE_KIND_PTR || vec_element_type.kind == TYPE_ANYPTR);
    bool direct = !barrier && !linear_need_barrier_rtype(m, vec_element_type) &&
                  vec_element_type.storage_kind != STORAGE_KIND_IND;
    lir_operand_t *target = linear_inline_vec_element_addr(m, vec_target, index_target, vec_element_type, NULL,
                                                           direct ? &vec_element_type : NULL);

    if (barrier) {
        // target 已经是指针了，不需要再次计算 slot
        push_rt_call(m, RT_CALL_WRITE_BARRIER, NULL, 2, target, src);
    } else if (linear_need_barrier_rtype(m, vec_element_type)) {
        linear_write_barrier_rtype(m, vec_element_type, target, src);
    } else {
        linear_super_move(m, vec_element_type, target, src);
    }
}

static void linear_array_assign(module_t *m, ast_assign_stmt_t *stmt) {
    // ptr 返回的是一个 indirect, 所以需要进行 lea 处理
    lir_operand_t *target = linear_array_access(m, stmt->left, NULL);
    if (linear_need_barrier_ptr(m, stmt->left.type)) {
        lir_operand_t *new_obj = linear_expr(m, stmt->right, NULL);
        lir_operand_t *dst_slot = lea_operand_pointer(m, target);

        push_rt_call(m, RT_CALL_WRITE_BARRIER, NULL, 2, dst_slot, new_obj);
    } else if (linear_need_barrier_rtype(m, stmt->left.type)) {
        lir_operand_t *src = linear_expr(m, stmt->right, NULL);
        lir_operand_t *dst_ref = lea_operand_pointer(m, target);
        linear_write_barrier_rtype(m, stmt->left.type, dst_ref, src);
    } else {
        linear_in_place(m, stmt->right, target);
    }
}

static void linear_tuple_assign(module_t *m, ast_assign_stmt_t *stmt) {
    ast_tuple_access_t *tuple_access = stmt->left.value;
    type_t tuple_type = tuple_access->left.type;
    lir_operand_t *tuple_target = linear_expr(m, tuple_access->left, NULL);

    if (tuple_type.kind == TYPE_REF || tuple_type.kind == TYPE_PTR) {
        tuple_type = tuple_type.ptr->value_type;
    }

    uint64_t offset = type_tuple_offset(tuple_type.tuple, tuple_access->index);
    lir_operand_t *dst = indirect_addr_operand(m, stmt->left.type, tuple_target, offset);

    if (linear_need_barrier_ptr(m, stmt->left.type)) {
        lir_operand_t *obj = linear_expr(m, stmt->right, NULL);
        lir_operand_t *dst_slot = lea_operand_pointer(m, dst);
        push_rt_call(m, RT_CALL_WRITE_BARRIER, NULL, 2, dst_slot, obj);
    } else if (linear_need_barrier_rtype(m, stmt->left.type)) {
        lir_operand_t *src = linear_expr(m, stmt->right, NULL);
        lir_operand_t *dst_ref = lea_operand_pointer(m, dst);
        linear_write_barrier_rtype(m, stmt->left.type, dst_ref, src);
    } else {
        if (stmt->left.type.storage_kind == STORAGE_KIND_IND) {
            dst = lea_operand_pointer(m, dst);
        }

        linear_in_place(m, stmt->right, dst);
    }
}

// Address the capture inside the current fn value. Only .n follows a shared cell.
static lir_operand_t *linear_env_slot(module_t *m, ast_expr_t expr) {
    closure_t *c = m->current_closure;
    ast_env_access_t *access = expr.value;
    type_t t = expr.type;
    ast_capture_t *capture = ct_list_value(c->fndef->captures, access->index);
    int64_t offset = capture->offset;
    if (c->fndef->is_async) offset -= sizeof(n_fn_t);
    if (capture->shared) {
        lir_operand_t *ref = temp_var_operand(m, t.storage_kind == STORAGE_KIND_IND ? t : type_refof(t));
        OP_PUSH(lir_op_move(ref, indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), c->env_operand, offset)));
        return t.storage_kind == STORAGE_KIND_IND ? ref : indirect_addr_operand(m, t, ref, 0);
    }
    lir_operand_t *slot = indirect_addr_operand(m, t, c->env_operand, offset);
    if (t.storage_kind != STORAGE_KIND_IND) return slot;
    lir_operand_t *ref = temp_var_operand(m, t);
    OP_PUSH(lir_op_lea(ref, slot));
    return ref;
}

static void linear_env_assign(module_t *m, ast_assign_stmt_t *stmt) {
    lir_operand_t *src = linear_expr(m, stmt->right, NULL);
    linear_store(m, stmt->left.type, linear_env_slot(m, stmt->left), src);
}

static void linear_map_assign(module_t *m, ast_assign_stmt_t *stmt) {
    ast_map_access_t *map_access = stmt->left.value;
    lir_operand_t *map_target = linear_expr(m, map_access->left, NULL);

    map_target = linear_lea_builtin_value_struct(m, map_target);

    lir_operand_t *key_ref = lea_operand_pointer(m, linear_expr(m, map_access->key, NULL));

    // dst 是一个 slot 提供写入地址
    lir_operand_t *dst = temp_var_operand_with_alloc(m, type_kind_new(TYPE_ANYPTR));
    push_rt_call(m, RT_CALL_MAP_ASSIGN, dst, 2, map_target, key_ref);


    if (linear_need_barrier_ptr(m, stmt->left.type)) {
        // 不包含 struct/array
        lir_operand_t *obj = linear_expr(m, stmt->right, NULL);
        push_rt_call(m, RT_CALL_WRITE_BARRIER, NULL, 2, dst, obj);
    } else if (linear_need_barrier_rtype(m, stmt->left.type)) {
        lir_operand_t *src = linear_expr(m, stmt->right, NULL);
        linear_write_barrier_rtype(m, stmt->left.type, dst, src);
    } else {
        if (stmt->right.type.storage_kind != STORAGE_KIND_IND) {
            dst = indirect_addr_operand(m, stmt->right.type, dst, 0);
        }
        linear_in_place(m, stmt->right, dst);
    }
}

// an element of a vec, or a struct field inside one
static bool expr_in_vec(ast_expr_t *e) {
    while (e->assert_type == AST_EXPR_STRUCT_SELECT && e->type.kind == TYPE_STRUCT) {
        e = &((ast_struct_select_t *) e->value)->instance;
    }
    return e->assert_type == AST_EXPR_VEC_ACCESS && e->type.kind == TYPE_STRUCT;
}

// what of a vec the scalar field key of instance is. `v.len()` and `v.push(x)` of std/builtin read the header as a reflect.vec_t
static lir_vec_part field_vec_part(type_t type_struct, char *key, ast_expr_t *instance) {
    if (type_struct.ident && str_equal(type_struct.ident, "reflect.vec_t")) {
        if (str_equal(key, "length")) return LIR_VEC_LENGTH;
        if (str_equal(key, "data")) return LIR_VEC_DATA;
    }
    return expr_in_vec(instance) ? LIR_VEC_ELEMENT : LIR_VEC_NONE;
}

static void linear_struct_assign(module_t *m, ast_assign_stmt_t *stmt) {
    ast_struct_select_t *struct_access = stmt->left.value;
    type_t type_struct;

    lir_operand_t *struct_target = linear_expr(m, struct_access->instance, NULL);
    type_struct = struct_access->instance.type;
    if (is_struct_ref(struct_access->instance.type)) {
        type_struct = struct_access->instance.type.ptr->value_type;
    } else if (is_struct_ptr(type_struct)) {
        type_struct = type_struct.ptr->value_type;
    }

    assert(type_struct.kind == TYPE_STRUCT);

    int64_t offset = type_struct_offset(type_struct.struct_, struct_access->key);

    // indirect_addr -> [rax + 0x8], rax 存储的内容必须是一个内存地址, indirect addr 对于不同的指令来说含义不同
    // 1. mov 12 -> [rax+0x8] 表示将 12 移动到 rax 移动到 rax+0x8 对应的内存地址中, 移动的大小根据声明的尺寸
    // 2. lea [rax+0x8] -> rax 表示将 rax+0x8 计算到的内存地址存储在 rax 中
    // 3. push [rax+0x8] 等同于 mov 表示移动数据
    // 如果将 indirect 作为函数的参数，函数的参数在编译时默认使用 push/mov 传输，所以传输的是数据，如果需要 addr 则需要使用 lea
    // 将地址加载出来.
    // 由于 stmt->right 的 type 可能会超过 8byte, 所以通过 lea 将地址加载出来，再通过 lir_memory_mov 进行内存拷贝是正确的选择
    // 当然没 lea 的另外一个原因是，其会产生一个新的变量指向 struct instance 对应的内存区域, 在编译 stmt->right 时
    // 如果 stmt->right 是一个 arr/struct 这样的在内存中分配的区域，那么 linear 的返回值
    lir_operand_t *dst_slot = indirect_addr_operand(m, stmt->left.type, struct_target, offset);
    if (stmt->left.type.storage_kind == STORAGE_KIND_DIR) {
        vec_part_operand(dst_slot, field_vec_part(type_struct, struct_access->key, &struct_access->instance));
    }

    // TODO stmt->right.type.in_heap? handle
    if (linear_need_barrier_ptr(m, stmt->left.type)) {
        lir_operand_t *obj = linear_expr(m, stmt->right, NULL);

        dst_slot = lea_operand_pointer(m, dst_slot);
        //        obj = lea_operand_pointer(m, obj);

        push_rt_call(m, RT_CALL_WRITE_BARRIER, NULL, 2, dst_slot, obj);
    } else if (linear_need_barrier_rtype(m, stmt->left.type)) {
        lir_operand_t *src = linear_expr(m, stmt->right, NULL);
        lir_operand_t *dst_ref = lea_operand_pointer(m, dst_slot);
        linear_write_barrier_rtype(m, stmt->left.type, dst_ref, src);
    } else {
        // lea [rax+16], rcx
        if (stmt->left.type.storage_kind == STORAGE_KIND_IND) {
            dst_slot = lea_operand_pointer(m, dst_slot);
        }
        linear_in_place(m, stmt->right, dst_slot);
    }
}

static void linear_ia_ptr_assign(module_t *m, ast_assign_stmt_t *stmt) {
    assert(stmt->left.assert_type == AST_EXPR_UNARY);
    ast_unary_expr_t *unary_expr = stmt->left.value;
    assert(unary_expr->op == AST_OP_IA);

    // *p = T{..} with p read without side effects: the literal is built where p points, as a field's is, and reads
    // what it reads before it stores (linear_in_place), not into a temp copied after
    int right_kind = stmt->right.assert_type;
    bool literal = right_kind == AST_EXPR_STRUCT_NEW || right_kind == AST_EXPR_TUPLE_NEW ||
                   right_kind == AST_EXPR_ARRAY_NEW;
    if (literal && stmt->left.type.storage_kind == STORAGE_KIND_IND &&
        !linear_need_barrier_ptr(m, stmt->left.type) && !linear_need_barrier_rtype(m, stmt->left.type) &&
        !linear_expr_reads_memory(&unary_expr->operand)) {
        lir_operand_t *ptr = linear_expr(m, unary_expr->operand, NULL);
        // a var of the pointer, as a literal's builder takes its place
        if (ptr->assert_type != LIR_OPERAND_VAR) {
            lir_operand_t *ref = temp_var_operand(m, unary_expr->operand.type);
            OP_PUSH(lir_op_move(ref, ptr));
            ptr = ref;
        }
        linear_in_place(m, stmt->right, ptr);
        return;
    }

    // 右值可能是一个 struct_new, 但是这又有什么影响呢，你必须创造新的空间？
    lir_operand_t *src = linear_expr(m, stmt->right, NULL);

    lir_operand_t *ptr_operand = linear_expr(m, unary_expr->operand, NULL);

    // the pointer can point into the heap, as a field or an element does
    if (linear_need_barrier_ptr(m, stmt->left.type)) {
        push_rt_call(m, RT_CALL_WRITE_BARRIER, NULL, 2, ptr_operand, src);
        return;
    }

    if (linear_need_barrier_rtype(m, stmt->left.type)) {
        linear_write_barrier_rtype(m, stmt->left.type, ptr_operand, src);
        return;
    }

    // *ptr = [a, b, c]
    // *ptr = 12
    lir_operand_t *dst;
    if (stmt->left.type.storage_kind == STORAGE_KIND_IND) {
        dst = ptr_operand; // super_move 会自动进行全尺寸移动
    } else {
        dst = indirect_addr_operand(m, stmt->left.type, ptr_operand, 0);
    }

    linear_super_move(m, stmt->left.type, dst, src);
}

/**
 * ident = operand
 * @param c
 * @param stmt
 */
static void linear_ident_assign(module_t *m, ast_assign_stmt_t *stmt) {
    assert(stmt->left.assert_type == AST_EXPR_IDENT);

    // 右值可能是一个 struct_new, 但是这又有什么影响呢，你必须创造新的空间？
    lir_operand_t *src = linear_expr(m, stmt->right, NULL);

    lir_operand_t *dst = linear_ident(m, stmt->left, NULL); // ident

    assert(stmt->left.type.kind > 0 && stmt->left.type.kind != TYPE_UNKNOWN);

    ast_ident *ident = stmt->left.value;
    symbol_t *symbol = linear_symbol(m, ident->literal);
    if (symbol && symbol->type == SYMBOL_VAR) {
        ast_var_decl_t *var_decl = symbol->ast_value;
        bool heap_value = (var_decl->shared_capture && linear_storage(m, var_decl)) ||
                          (var_decl->type.storage_kind == STORAGE_KIND_IND && var_decl->type.in_heap);
        if (!symbol->is_local || heap_value) {
            linear_store(m, stmt->left.type, dst, src);
            return;
        }
    }

    linear_super_move(m, stmt->left.type, dst, src);
}

/**
 * 将 tuple 按递归解析赋值给 tuple_destr 中声明的所有 var
 * 递归将导致优先从左侧进行展开, 需要注意的是，仅支持 left 表达式，且需要走 assign
 * @param m
 * @param destr
 * @param tuple_target
 */
static void linear_tuple_destr(module_t *m, ast_tuple_destr_t *destr, lir_operand_t *tuple_target) {
    int64_t offset = 0;

    for (int i = 0; i < destr->elements->length; ++i) {
        ast_expr_t *element = ct_list_value(destr->elements, i);

        int64_t element_size = element->type.storage_size;
        int64_t element_align = element->type.align;

        offset = align_up(offset, element_align);

        // src 中已经保存了右值的具体值。可以用来 move
        lir_operand_t *element_src_operand = indirect_addr_operand(m, element->type, tuple_target, offset);
        if (element->type.storage_kind == STORAGE_KIND_IND) {
            element_src_operand = lea_operand_pointer(m, element_src_operand);
        }

        if (can_assign(element->assert_type)) {
            // 使用一个 temp_var 接收右值(走普通 mov, struct/array 不进行临时值生成)
            // 主要是为了得到 ident, 方便模拟表达式试过
            lir_operand_t *temp_var = temp_var_operand(m, element->type);
            OP_PUSH(lir_op_move(temp_var, element_src_operand));

            ast_assign_stmt_t *assign_stmt = NEW(ast_assign_stmt_t);
            assign_stmt->left = *element;
            assign_stmt->right = *linear_temp_ident_expr(m, m->current_line, m->current_column, temp_var,
                                                         element->type);
            linear_assign(m, assign_stmt);
        } else if (element->assert_type == AST_EXPR_TUPLE_DESTR) {
            ast_tuple_destr_t *tuple_destr = element->value;

            linear_tuple_destr(m, tuple_destr, element_src_operand);
        } else {
            assertf(false, "var tuple destr must var/tuple_destr");
        }
        offset += element_size;
    }
}

/**
 * (a, b, (c[0], d.b)) = operand
 * @param m
 * @param stmt
 */
static void linear_tuple_destr_stmt(module_t *m, ast_assign_stmt_t *stmt) {
    ast_tuple_destr_t *destr = stmt->left.value;
    lir_operand_t *tuple_target = linear_expr(m, stmt->right, NULL);
    linear_tuple_destr(m, destr, tuple_target);
}

/**
 * var (a, b, (c, d))
 * @param m
 * @param destr
 * @param tuple_target
 */
static void linear_var_tuple_destr(module_t *m, ast_tuple_destr_t *destr, lir_operand_t *tuple_target) {
    int64_t offset = 0;

    for (int i = 0; i < destr->elements->length; ++i) {
        // 这里的 element 指的是左侧值的 element(一般都是 ident, 或者 access/select)
        ast_expr_t *element = ct_list_value(destr->elements, i);
        int64_t element_size = element->type.storage_size;

        int64_t element_align = element->type.align;

        offset = align_up(offset, element_align);

        // 将 tuple 中的值 mov 到新的 var 空间中
        lir_operand_t *element_src_operand = indirect_addr_operand(m, element->type, tuple_target, offset);
        if (element->type.storage_kind == STORAGE_KIND_IND) {
            element_src_operand = lea_operand_pointer(m, element_src_operand);
        }

        if (element->assert_type == AST_VAR_DECL) {
            // 由于存在 var 的赋值，所以这里存在重复的空间申请。这是没有问题的
            ast_var_decl_t *var_decl = element->value;
            lir_operand_t *dst = linear_var_decl(m, var_decl);

            if (var_decl->type.in_heap && var_decl->type.storage_kind == STORAGE_KIND_IND) {
                linear_store(m, element->type, dst, element_src_operand);
            } else {
                linear_super_move(m, element->type, dst, element_src_operand);
            }

            // var *t1 = 12
            linear_bind_local_storage(m, var_decl, false);
        } else if (element->assert_type == AST_EXPR_TUPLE_DESTR) {
            ast_tuple_destr_t *tuple_destr = element->value;

            linear_var_tuple_destr(m, tuple_destr, element_src_operand);
        } else {
            assertf(false, "var tuple destr must var/tuple_destr");
        }

        offset += element_size;
    }
}

/**
 * var (a, b, (c, d)) = operand
 * @param m
 * @param var_tuple_def
 * @return
 */
static void linear_var_tuple_def_stmt(module_t *m, ast_var_tuple_def_stmt_t *var_tuple_def) {
    // - 左侧的值如果是一个 tuple_def 是否需要申请空间？ 原则上不用，右侧值会申请足够的空间, 然后将
    // addr 返回回来，所以 tuple_target 中保存的就是一个指针地址。
    lir_operand_t *tuple_target = linear_expr(m, var_tuple_def->right, NULL);

    linear_var_tuple_destr(m, var_tuple_def->tuple_destr, tuple_target);
}

/**
 * var a = 1
 * var a = [1, 2, 3]
 * var a = person {}
 * var a = list[1]
 * @param stmt
 * @return
 */
static void linear_vardef(module_t *m, ast_vardef_stmt_t *stmt) {
    // 不传递 dst 在 type > 8byte 时会造成一定的空间浪费, 但是也让 move 和 super_move 的边界更加的清晰
    // 后续 expr 遇到 target 时总是使用普通 move, 只有在特定的地方(右值赋值给左值时，才会使用 super_move)
    // 左值右值主要提现在，vardef/var_tup_def/assign/call(arg)
    assert(stmt->right);
    lir_operand_t *dst = linear_var_decl(m, &stmt->var_decl);
    bool direct_heap_array_init = stmt->right->assert_type == AST_EXPR_ARRAY_NEW &&
                                  stmt->var_decl.type.in_heap &&
                                  stmt->var_decl.type.array->element_type.storage_kind == STORAGE_KIND_DIR;
    if (direct_heap_array_init || stmt->right->assert_type == AST_FNDEF) {
        linear_expr(m, *stmt->right, dst);
    } else {
        lir_operand_t *src = linear_expr(m, *stmt->right, NULL);
        if (stmt->var_decl.type.in_heap && stmt->var_decl.type.storage_kind == STORAGE_KIND_IND) {
            linear_store(m, stmt->var_decl.type, dst, src);
        } else {
            linear_super_move(m, stmt->var_decl.type, dst, src);
        }
    }

    linear_bind_local_storage(m, &stmt->var_decl, false);
}

static void linear_expr_fake(module_t *m, ast_expr_fake_stmt_t *stmt) {
    linear_expr(m, stmt->expr, NULL);
}

/**
 * a = 1 // left_target is lir_var_operand
 * a.b = 1 // left_target is lir_memory(base_address)
 * (a, b, (a.b, b[0])) = operand
 * @param c
 * @param stmt
 * @return
 */
static void linear_assign(module_t *m, ast_assign_stmt_t *stmt) {
    // v[f()] += g() reads and writes one place: f runs once, and g does not change which element it is
    ast_binary_expr_t *binary = stmt->compound ? stmt->right.value : NULL;
    if (binary && !(linear_expr_repeatable(&stmt->left) && linear_expr_repeatable(&binary->right))) {
        assert(stmt->right.assert_type == AST_EXPR_BINARY && binary->left.assert_type == stmt->left.assert_type);
        binary = COPY_NEW(ast_binary_expr_t, binary);
        stmt = COPY_NEW(ast_assign_stmt_t, stmt);
        stmt->left = linear_place_once(m, stmt->left);
        binary->left = stmt->left;
        stmt->right.value = binary;
    }

    ast_expr_t left = stmt->left;

    // map assign list[0] = 1
    if (left.assert_type == AST_EXPR_VEC_ACCESS) {
        return linear_vec_assign(m, stmt);
    }

    if (left.assert_type == AST_EXPR_ARRAY_ACCESS) {
        return linear_array_assign(m, stmt);
    }

    // set assign m['a'] = 2
    if (left.assert_type == AST_EXPR_MAP_ACCESS) {
        return linear_map_assign(m, stmt);
    }

    if (left.assert_type == AST_EXPR_ENV_ACCESS) {
        return linear_env_assign(m, stmt);
    }

    if (left.assert_type == AST_EXPR_TUPLE_ACCESS) {
        return linear_tuple_assign(m, stmt);
    }

    // struct assign p.name = 'wei'
    if (left.assert_type == AST_EXPR_STRUCT_SELECT) {
        return linear_struct_assign(m, stmt);
    }

    if (left.assert_type == AST_EXPR_TUPLE_DESTR) {
        return linear_tuple_destr_stmt(m, stmt);
    }

    // a = 1
    if (left.assert_type == AST_EXPR_IDENT) {
        return linear_ident_assign(m, stmt);
    }

    if (left.assert_type == AST_EXPR_UNARY) {
        return linear_ia_ptr_assign(m, stmt);
    }

    // 比如 set[0] = 1; 不允许这么赋值，set  .add 来添加 key
    assertf(false, "dose not support assign to %d", left.assert_type);
}

/**
 * Jumps to label when cond is jump_when, and goes on to the next op otherwise. `&&`, `||` and `!` become branches, so
 * the bool they make is never stored: `if a && b` tests a, then b, and jumps on either.
 */
static void linear_cond_jump(module_t *m, ast_expr_t *cond, lir_operand_t *label, bool jump_when) {
    if (cond->assert_type == AST_EXPR_BINARY) {
        ast_binary_expr_t *binary_expr = cond->value;
        if (binary_expr->op == AST_OP_AND_AND || binary_expr->op == AST_OP_OR_OR) {
            // a && b is false when a is false, a || b is true when a is true
            bool short_value = binary_expr->op == AST_OP_OR_OR;
            if (jump_when == short_value) {
                linear_cond_jump(m, &binary_expr->left, label, jump_when);
                linear_cond_jump(m, &binary_expr->right, label, jump_when);
            } else {
                lir_operand_t *skip = lir_label_operand(lir_label_ident(m->current_closure,
                                                                        short_value ? LOGICAL_OR_IDENT : LOGICAL_AND_IDENT),
                                                        true);
                linear_cond_jump(m, &binary_expr->left, skip, short_value);
                linear_cond_jump(m, &binary_expr->right, label, jump_when);
                OP_PUSH(lir_op_new(LIR_OPCODE_LABEL, NULL, NULL, skip));
            }
            return;
        }

        if (ast_op_is_cmp(binary_expr->op) && binary_expr->left.type.kind != TYPE_STRING) {
            lir_operand_t *left_target = linear_expr(m, binary_expr->left, NULL);
            lir_operand_t *right_target = linear_expr(m, binary_expr->right, NULL);

            // a float `a < b` is compared as `b > a`: see float_cmp_canonical
            ast_expr_op_t cmp_op = binary_expr->op;
            if (is_float(binary_expr->left.type.kind)) {
                cmp_op = float_cmp_canonical(cmp_op, &left_target, &right_target);
            }

            lir_opcode_t opcode;
            if (jump_when) {
                opcode = ast_op_to_for_continue[cmp_op];
            } else {
                opcode = ast_op_to_if_alert[cmp_op];
            }

            if (is_unsigned(binary_expr->left.type.kind)) {
                switch (opcode) {
                    case LIR_OPCODE_BLT:
                        opcode = LIR_OPCODE_BULT;
                        break;
                    case LIR_OPCODE_BLE:
                        opcode = LIR_OPCODE_BULE;
                        break;
                    case LIR_OPCODE_BGT:
                        opcode = LIR_OPCODE_BUGT;
                        break;
                    case LIR_OPCODE_BGE:
                        opcode = LIR_OPCODE_BUGE;
                        break;
                    default:
                        break;
                }
            }

            assert(opcode > 0);

            OP_PUSH(lir_op_new(opcode, left_target, right_target, label));
            return;
        }
    }

    if (cond->assert_type == AST_EXPR_UNARY) {
        ast_unary_expr_t *unary_expr = cond->value;
        if (unary_expr->op == AST_OP_NOT) {
            linear_cond_jump(m, &unary_expr->operand, label, !jump_when);
            return;
        }
    }

    lir_operand_t *condition_target = linear_expr(m, *cond, NULL);
    OP_PUSH(lir_op_new(LIR_OPCODE_BEE, bool_operand(jump_when), condition_target, label));
}

// a var of a for in is a new one each turn, it takes src as in linear_vardef
static void linear_for_var(module_t *m, ast_var_decl_t *var_decl, lir_operand_t *src) {
    lir_operand_t *dst = linear_var_decl(m, var_decl);
    if (var_decl->type.in_heap && var_decl->type.storage_kind == STORAGE_KIND_IND) {
        linear_store(m, var_decl->type, dst, src);
    } else {
        linear_super_move(m, var_decl->type, dst, src);
    }
    linear_bind_local_storage(m, var_decl, false);
}

/**
 * for i, v in list, a vec or a string: an index, a compare and a load instead of a call, as Go lowers a range over a
 * slice. Go reads the header once, here it is read again each turn: the loop sees what the body pushes or removes.
 *
 *  cursor = 0
 *  goto cond
 * cont:
 *  v = data[cursor]
 *  ....
 * update:
 *  cursor += 1
 * cond:
 *  if cursor < length goto cont
 * end:
 */
static void linear_for_vec(module_t *m, ast_for_iterator_stmt_t *ast, lir_operand_t *vec_ref) {
    type_t element_type = ast->iterate.type.kind == TYPE_VEC ? ast->iterate.type.vec->element_type
                                                             : type_kind_new(TYPE_UINT8);
    lir_operand_t *cursor = unique_var_operand(m, type_kind_new(TYPE_INT), ITERATOR_CURSOR);

    char *for_start_ident = lir_label_ident(m->current_closure, FOR_ITERATOR_IDENT);
    char *for_continue_ident = str_connect(for_start_ident, ".cont");
    char *for_update_ident = str_connect(for_start_ident, ".up");
    char *for_cond_ident = str_connect(for_start_ident, ".cond");
    char *for_end_ident = str_connect(for_start_ident, ".end");

    stack_push(m->current_closure->continue_labels, lir_label_operand(for_update_ident, true));
    stack_push(m->current_closure->break_labels, lir_label_operand(for_end_ident, true));

    OP_PUSH(lir_op_move(cursor, int_operand(0)));
    OP_PUSH(lir_op_bal(lir_label_operand(for_cond_ident, true)));

    OP_PUSH(lir_op_label(for_continue_ident, true));
    if (ast->second) {
        linear_for_var(m, &ast->first, cursor);
    }
    bool direct = element_type.storage_kind != STORAGE_KIND_IND;
    lir_operand_t *element = linear_inline_vec_element_addr_no_check(m, vec_ref, cursor, element_type,
                                                                     direct ? &element_type : NULL);
    linear_for_var(m, ast->second ? ast->second : &ast->first, element);
    linear_body(m, ast->body);

    OP_PUSH(lir_op_label(for_update_ident, true));
    OP_PUSH(lir_op_new(LIR_OPCODE_ADD, cursor, int_operand(1), cursor));

    OP_PUSH(lir_op_label(for_cond_ident, true));
    lir_operand_t *length = temp_var_operand(m, type_kind_new(TYPE_INT));
    OP_PUSH(lir_op_move(length, vec_part_operand(indirect_addr_operand(m, type_kind_new(TYPE_INT), vec_ref,
                                                                      offsetof(n_vec_t, length)),
                                                 LIR_VEC_LENGTH)));
    OP_PUSH(lir_op_new(LIR_OPCODE_BLT, cursor, length, lir_label_operand(for_continue_ident, true)));

    OP_PUSH(lir_op_label(for_end_ident, true));

    stack_pop(m->current_closure->continue_labels);
    stack_pop(m->current_closure->break_labels);
}

// a var of a for in the runtime writes to
static lir_operand_t *linear_for_var_ref(module_t *m, ast_var_decl_t *var_decl) {
    lir_operand_t *target = linear_var_decl(m, var_decl);
    if (var_decl->type.storage_kind == STORAGE_KIND_IND) {
        // target 中已经保存了相关的地址
        lir_operand_t *ref = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
        OP_PUSH(lir_op_move(ref, target));
        return ref;
    }
    OP_PUSH(lir_op_nop_def(target)); // var_decl 没有进行初始化，所以需要进行一下 def 初始化
    return lea_operand_pointer(m, target);
}

/**
 * for over a map or a chan:
 *  cursor = -1
 * for_iterator:
 *  cursor = rt_call next_key(cursor) => key, or next_value for a chan
 *  if cursor == -1 goto end
 *  rt_call take_value(cursor) => value // 可选
 *  ....
 *  goto for_iterator
 * end:
 * @param c
 * @param for_in_stmt
 * @return
 */
static void linear_for_iterator(module_t *m, ast_for_iterator_stmt_t *ast) {
    lir_operand_t *iterator_target = linear_expr(m, ast->iterate, NULL);
    iterator_target = linear_lea_builtin_value_struct(m, iterator_target);
    if (ast->iterate.type.kind == TYPE_VEC || ast->iterate.type.kind == TYPE_STRING) {
        linear_for_vec(m, ast, iterator_target);
        return;
    }

    // cursor 初始值
    lir_operand_t *cursor_operand = unique_var_operand(m, type_kind_new(TYPE_INT), ITERATOR_CURSOR);
    OP_PUSH(lir_op_move(cursor_operand, int_operand(-1))); // cursor 初始值 = --

    char *for_start_ident = lir_label_ident(m->current_closure, FOR_ITERATOR_IDENT);
    char *for_end_ident = str_connect(for_start_ident, LABEL_END_SUFFIX);

    // make label
    lir_op_t *for_start_label = lir_op_label(for_start_ident, true);
    lir_op_t *for_end_label = lir_op_label(for_end_ident, true);

    stack_push(m->current_closure->continue_labels, for_start_label->output);
    stack_push(m->current_closure->break_labels, for_end_label->output);

    // set label
    OP_PUSH(for_start_label);

    lir_operand_t *first_ref = linear_for_var_ref(m, &ast->first);
    if (ast->iterate.type.kind == TYPE_CHAN) {
        push_rt_call(m, RT_CALL_ITERATOR_NEXT_VALUE, cursor_operand, 2, iterator_target, first_ref);
    } else {
        push_rt_call(m, RT_CALL_ITERATOR_NEXT_KEY, cursor_operand, 3, iterator_target, cursor_operand, first_ref);
    }

    // 基于 key 已经可以判断迭代是否还有了，下面的 next value 直接根据 cursor_operand 取值即可
    OP_PUSH(lir_op_new(LIR_OPCODE_BEE, int_operand(-1), cursor_operand, lir_copy_label_operand(for_end_label->output)));
    linear_bind_local_storage(m, &ast->first, false);

    // gen value
    if (ast->second) {
        lir_operand_t *second_ref = linear_for_var_ref(m, ast->second);
        push_rt_call(m, RT_CALL_ITERATOR_TAKE_VALUE, NULL, 3, iterator_target, cursor_operand, second_ref);
        linear_bind_local_storage(m, ast->second, false);
    }
    // block
    linear_body(m, ast->body);

    // goto for start
    OP_PUSH(lir_op_bal(for_start_label->output)); // 重新进行迭代的计算
    OP_PUSH(for_end_label);

    stack_pop(m->current_closure->continue_labels);
    stack_pop(m->current_closure->break_labels);
}

/**
 *
 * @param c
 * @param ast
 */
static void linear_for_cond(module_t *m, ast_for_cond_stmt_t *ast) {
    char *for_start_ident = lir_label_ident(m->current_closure, FOR_COND_IDENT);
    char *for_continue_ident = str_connect(for_start_ident, ".cont");
    char *for_cond_ident = str_connect(for_start_ident, ".cond");
    char *for_end_ident = str_connect(for_start_ident, ".end");

    stack_push(m->current_closure->continue_labels, lir_label_operand(for_cond_ident, true));
    stack_push(m->current_closure->break_labels, lir_label_operand(for_end_ident, true));

    // for_cond start
    OP_PUSH(lir_op_label(for_start_ident, true));
    OP_PUSH(lir_op_bal(lir_label_operand(for_cond_ident, true)));

    // for_continue: loop body
    OP_PUSH(lir_op_label(for_continue_ident, true));
    linear_body(m, ast->body);

    // for_cond: condition check at end, jumps back to the body when it is true
    OP_PUSH(lir_op_label(for_cond_ident, true));
    linear_cond_jump(m, &ast->condition, lir_label_operand(for_continue_ident, true), true);

    // for_end
    OP_PUSH(lir_op_label(for_end_ident, true));

    stack_pop(m->current_closure->continue_labels);
    stack_pop(m->current_closure->break_labels);
}

static void linear_for_tradition(module_t *m, ast_for_tradition_stmt_t *ast) {
    char *for_start_ident = lir_label_ident(m->current_closure, FOR_TRADITION_IDENT);
    char *for_update_ident = str_connect(for_start_ident, ".up");
    char *for_continue_ident = str_connect(for_start_ident, ".cont");
    char *for_cond_ident = str_connect(for_start_ident, ".cond");
    char *for_end_ident = str_connect(for_start_ident, ".end");

    stack_push(m->current_closure->continue_labels, lir_label_operand(for_update_ident, true));
    stack_push(m->current_closure->break_labels, lir_label_operand(for_end_ident, true));

    // for_tradition
    OP_PUSH(lir_op_label(for_start_ident, true));
    linear_stmt(m, ast->init);
    OP_PUSH(lir_op_bal(lir_label_operand(for_cond_ident, true)));

    OP_PUSH(lir_op_label(for_continue_ident, true));
    linear_body(m, ast->body);

    OP_PUSH(lir_op_label(for_update_ident, true));
    linear_stmt(m, ast->update);

    OP_PUSH(lir_op_label(for_cond_ident, true));
    linear_cond_jump(m, &ast->cond, lir_label_operand(for_continue_ident, true), true);

    OP_PUSH(lir_op_label(for_end_ident, true));

    stack_pop(m->current_closure->continue_labels);
    stack_pop(m->current_closure->break_labels);
}

/**
 * for i in start..end: start and end are evaluated once, before the first round, as Rust does with a range and Go with
 * the n of `for i := range n`. The body can write i.
 *
 *  i = start
 *  limit = end
 *  goto cond
 * cont:
 *  ....
 * update:
 *  i += 1
 * cond:
 *  if i < limit goto cont
 * end:
 */
static void linear_for_range(module_t *m, ast_for_iterator_stmt_t *ast) {
    type_t type = ast->first.type;
    linear_for_var(m, &ast->first, linear_expr(m, ast->range_start, NULL));
    lir_operand_t *limit = temp_var_operand(m, type);
    linear_expr(m, ast->range_end, limit);
    ast_expr_t *var = ast_ident_expr(ast->range_end.line, ast->range_end.column, ast->first.ident);
    var->type = type;

    char *for_start_ident = lir_label_ident(m->current_closure, FOR_ITERATOR_IDENT);
    char *for_continue_ident = str_connect(for_start_ident, ".cont");
    char *for_update_ident = str_connect(for_start_ident, ".up");
    char *for_cond_ident = str_connect(for_start_ident, ".cond");
    char *for_end_ident = str_connect(for_start_ident, ".end");

    stack_push(m->current_closure->continue_labels, lir_label_operand(for_update_ident, true));
    stack_push(m->current_closure->break_labels, lir_label_operand(for_end_ident, true));

    OP_PUSH(lir_op_bal(lir_label_operand(for_cond_ident, true)));

    OP_PUSH(lir_op_label(for_continue_ident, true));
    linear_body(m, ast->body);

    OP_PUSH(lir_op_label(for_update_ident, true));
    lir_operand_t *next = temp_var_operand(m, type);
    OP_PUSH(lir_op_new(LIR_OPCODE_ADD, linear_ident(m, *var, NULL), integer_operand(1, type.kind), next));
    OP_PUSH(lir_op_move(linear_ident(m, *var, NULL), next));

    OP_PUSH(lir_op_label(for_cond_ident, true));
    OP_PUSH(lir_op_new(is_unsigned(type.kind) ? LIR_OPCODE_BULT : LIR_OPCODE_BLT, linear_ident(m, *var, NULL), limit,
                       lir_label_operand(for_continue_ident, true)));

    OP_PUSH(lir_op_label(for_end_ident, true));

    stack_pop(m->current_closure->continue_labels);
    stack_pop(m->current_closure->break_labels);
}

static void linear_continue(module_t *m) {
    LINEAR_ASSERTF(m->current_closure->continue_labels->count > 0, "continue must use in for stmt")
    uint16_t continue_depth = m->current_closure->continue_labels->count;
    lir_operand_t *label = stack_top(m->current_closure->continue_labels);
    linear_unwind_to_continue_depth(m, continue_depth);
    OP_PUSH(lir_op_bal(label));
}

static void linear_break(module_t *m) {
    LINEAR_ASSERTF(m->current_closure->break_labels->count > 0, "break must use in for stmt body");
    uint16_t break_depth = m->current_closure->break_labels->count;
    lir_operand_t *label = stack_top(m->current_closure->break_labels);
    linear_unwind_to_break_depth(m, break_depth);
    OP_PUSH(lir_op_bal(label));
}

static void linear_ret(module_t *m, ast_ret_stmt_t *stmt) {
    LINEAR_ASSERTF(m->current_closure->ret_labels->count > 0, "ret must use in match body");
    uint16_t ret_depth = m->current_closure->ret_labels->count;
    lir_operand_t *label = stack_top(m->current_closure->ret_labels);

    // stmt->expr type maybe void, like println()
    if (m->current_closure->ret_targets->count > 0) {
        lir_operand_t *target = stack_top(m->current_closure->ret_targets);
        linear_expr(m, stmt->expr, target);
    }

    linear_unwind_to_ret_depth(m, ret_depth);
    OP_PUSH(lir_op_new(LIR_OPCODE_RET, NULL, NULL, label));
    OP_PUSH(lir_op_bal(label));
}

static void linear_return(module_t *m, ast_return_stmt_t *ast) {
    closure_t *c = m->current_closure;
    lir_operand_t *src = NULL;
    if (ast->expr != NULL) {
        // Snapshot the closure before deferred calls can mutate its environment.
        lir_operand_t *dst = NULL;
        if (c->fndef->return_type.kind == TYPE_FN) {
            for (stack_node *node = c->defer_scopes->top->next; node; node = node->next) {
                linear_defer_scope_t *scope = node->value;
                if (scope->defer_stmts->count > 0) {
                    dst = temp_var_operand_with_alloc(m, c->fndef->return_type);
                    break;
                }
            }
        }
        src = linear_expr(m, *ast->expr, dst);
    }

    // `return T` stores value(T) in the errable<T,E> this function returns.
    if (c->errable_storage && src) {
        type_t value_type = errable_value_type(c->fndef->return_type);
        linear_super_move(m, value_type, linear_errable_payload(m, linear_errable_address(m), value_type), src);
    }

    linear_unwind_all(m);
    if (c->errable_storage) src = linear_errable_address(m);
    OP_PUSH(lir_op_new(LIR_OPCODE_RETURN, src, NULL, NULL));
    OP_PUSH(lir_op_bal(lir_label_operand(m->current_closure->end_label, false)));
}

// body with the first stmt, which binds what an `is` tested, `var v = f() as T`, reading source: f() ran for the test.
// The tree stays as it is, the default value of a struct field is one tree for all that use it.
static slice_t *linear_bind_source(module_t *m, slice_t *body, lir_operand_t *source, type_t source_type) {
    assert(body->count > 0);
    slice_t *result = slice_new();
    slice_concat(result, body);
    ast_stmt_t *as_stmt = COPY_NEW(ast_stmt_t, body->take[0]);
    result->take[0] = as_stmt;

    ast_expr_t *as;
    if (as_stmt->assert_type == AST_STMT_VARDEF) {
        ast_vardef_stmt_t *vardef = COPY_NEW(ast_vardef_stmt_t, as_stmt->value);
        as = vardef->right = COPY_NEW(ast_expr_t, vardef->right);
        as_stmt->value = vardef;
    } else {
        assert(as_stmt->assert_type == AST_STMT_VAR_TUPLE_DESTR);
        ast_var_tuple_def_stmt_t *tuple_def = COPY_NEW(ast_var_tuple_def_stmt_t, as_stmt->value);
        as = &tuple_def->right;
        as_stmt->value = tuple_def;
    }

    ast_as_expr_t *as_expr = COPY_NEW(ast_as_expr_t, as->value);
    as_expr->src = *linear_temp_ident_expr(m, as_stmt->line, as_stmt->column, source, source_type);
    as->value = as_expr;
    return result;
}

// the `is` of a condition that binds a variable, NULL for none. There is one `is` at most, see extract_is_expr
static ast_is_expr_t *linear_binding_is(ast_expr_t *cond) {
    if (cond->assert_type == AST_EXPR_IS) {
        ast_is_expr_t *is_expr = cond->value;
        return is_expr->binding ? is_expr : NULL;
    }
    if (cond->assert_type == AST_EXPR_BINARY && ((ast_binary_expr_t *) cond->value)->op == AST_OP_AND_AND) {
        ast_binary_expr_t *binary = cond->value;
        ast_is_expr_t *left = linear_binding_is(&binary->left);
        return left ? left : linear_binding_is(&binary->right);
    }
    return NULL;
}

static void linear_if(module_t *m, ast_if_stmt_t *if_stmt) {
    // 编译 condition
    char *if_label_ident = lir_label_ident(m->current_closure, IF_IDENT);
    char *end_label_ident = str_connect(if_label_ident, IF_END_IDENT);
    char *alternate_label_ident = str_connect(if_label_ident, IF_ALTERNATE_IDENT);

    lir_operand_t *cmp_target_label;
    if (if_stmt->alternate->count == 0) {
        cmp_target_label = lir_label_operand(end_label_ident, true);
    } else {
        cmp_target_label = lir_label_operand(alternate_label_ident, true);
    }

    // if f() is T v: the test keeps the value of f() for v
    is_source_t source = {.is_expr = linear_binding_is(&if_stmt->condition), .outer = m->current_closure->is_source};
    if (source.is_expr && !linear_expr_repeatable(source.is_expr->src)) {
        source.value = temp_var_operand_with_alloc(m, source.is_expr->src->type);
    }
    m->current_closure->is_source = &source;
    linear_cond_jump(m, &if_stmt->condition, cmp_target_label, false);
    m->current_closure->is_source = source.outer;

    OP_PUSH(lir_op_label(str_connect(if_label_ident, IF_CONTINUE_IDENT), true));

    // 编译 consequent block
    slice_t *consequent = if_stmt->consequent;
    if (source.value) {
        consequent = linear_bind_source(m, consequent, source.value, source.is_expr->src->type);
    }
    linear_body(m, consequent);
    OP_PUSH(lir_op_bal(lir_label_operand(end_label_ident, true)));

    // 编译 alternate block
    if (if_stmt->alternate->count != 0) {
        OP_PUSH(lir_op_new(LIR_OPCODE_LABEL, NULL, NULL, lir_label_operand(alternate_label_ident, true)));
        linear_body(m, if_stmt->alternate);
    }

    // 追加 end_if 标签
    OP_PUSH(lir_op_new(LIR_OPCODE_LABEL, NULL, NULL, lir_label_operand(end_label_ident, true)));
}

static void linear_select(module_t *m, ast_select_stmt_t *select_stmt) {
    char *select_start_ident = lir_label_ident(m->current_closure, SELECT_IDENT);
    char *select_end_ident = str_connect(select_start_ident, LABEL_END_SUFFIX);
    OP_PUSH(lir_op_label(select_start_ident, true));

    // 创建 call chan_select
    int64_t cases_count = select_stmt->send_count + select_stmt->recv_count;

    // select {} -> RT_CALL_SELECT_BLOCK
    if (cases_count == 0) {
        push_rt_call(m, RT_CALL_SELECT_BLOCK, NULL, 0);
        return;
    }

    /*typedef struct {
        n_chan_t *chan;
        void *msg_ptr;
    } scase;*/
    // 创建栈空间存储 scase 数据, send 放在前面，recv 放在后面
    type_t type_arr = type_array_new(TYPE_ANYPTR, cases_count * 2);
    // 实际上 c 语言不能接收一个数组作为参数，所以传递参数时需要转换为指针
    lir_operand_t *scase_target = temp_var_operand_with_alloc(m, type_arr);
    int64_t send_offset = 0;
    int64_t recv_offset = select_stmt->send_count * POINTER_SIZE * 2;

    // case_index -> ast_select_case
    int64_t *cases_map = mallocz(sizeof(int64_t) * cases_count);

    SLICE_FOR(select_stmt->cases) {
        ast_select_case_t *select_case = SLICE_VALUE(select_stmt->cases);
        if (select_case->is_default) {
            break;
        }

        int64_t casi = 0;

        lir_operand_t *recv_target;
        if (select_case->recv_var) {
            recv_target = linear_var_decl(m, select_case->recv_var);
            // a struct var holds the address the runtime writes to, only a scalar var is written by the runtime
            if (select_case->recv_var->type.storage_kind != STORAGE_KIND_IND) {
                OP_PUSH(lir_op_nop_def(recv_target));
            }
        }

        // 从 on_call 中提取 chan 参数 mov 到 scase_target 中
        ast_call_t *call = select_case->on_call;
        list_t *args = call->args;

        ast_expr_t *chan_expr = ct_list_value(args, 0);
        assert(chan_expr->type.kind == TYPE_CHAN);
        lir_operand_t *chan_target = linear_expr(m, *chan_expr, NULL);

        if (select_case->is_recv) {
            casi = recv_offset / (POINTER_SIZE * 2);

            lir_operand_t *dst_chan = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), scase_target, recv_offset);
            recv_offset += POINTER_SIZE;
            lir_operand_t *dst_msg_ptr = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), scase_target,
                                                               recv_offset);
            recv_offset += POINTER_SIZE;

            OP_PUSH(lir_op_move(dst_chan, chan_target));
            if (select_case->recv_var) {
                assert(recv_target);
                OP_PUSH(lir_op_move(dst_msg_ptr, lea_operand_pointer(m, recv_target)));
            } else {
                OP_PUSH(lir_op_move(dst_msg_ptr, int_operand(0)));
            }
        } else {
            casi = send_offset / (POINTER_SIZE * 2);

            // send
            lir_operand_t *dst_chan = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), scase_target, send_offset);
            send_offset += POINTER_SIZE;
            OP_PUSH(lir_op_move(dst_chan, chan_target));

            // 从 args 第二个参数提取 msg target
            ast_expr_t *msg_expr = ct_list_value(args, 1);
            lir_operand_t *msg_target = linear_expr(m, *msg_expr, NULL);

            // 获取 msg 的 type, 以前剧场 chan_expr 定义的 element type
            lir_operand_t *dst_msg_ptr = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), scase_target,
                                                               send_offset);
            send_offset += POINTER_SIZE;

            OP_PUSH(lir_op_move(dst_msg_ptr, lea_operand_pointer(m, msg_target)));
        }

        cases_map[casi] = _i;
    }

    // int rt_chan_select(scase *cases, int16_t sends_count, int16_t recvs_count, bool _try)
    // select has default, _try = true
    lir_operand_t *chan_select_case_index = temp_var_operand(m, type_kind_new(TYPE_INT));
    lir_var_t *scase_var = scase_target->value;
    scase_var->type = type_kind_new(TYPE_ANYPTR);
    push_rt_call(m, RT_CALL_CHAN_SELECT, chan_select_case_index, 4, scase_target,
                 int16_operand(select_stmt->send_count),
                 int16_operand(select_stmt->recv_count), bool_operand(select_stmt->has_default));

    /*int i = rt_select()
	beq i != 1 -> select_case_1.end
	bl select_case_1
select_case_1:
	// handle body
	bl select_end
select_case_1.end:
	beq i != 2 -> select_case2.end
	bl select_case2
select_case_2:
	// handle body
	bl select_end
select_case_2.end:
	// default handle body
select_end:*/
    for (int i = 0; i < cases_count; ++i) {
        ast_select_case_t *select_case = select_stmt->cases->take[cases_map[i]];
        char *handle_start_ident = lir_label_ident(m->current_closure, str_connect(select_start_ident, CASE_HANDLE));
        lir_op_t *handle_start = lir_op_label(handle_start_ident, true);
        lir_op_t *handle_end = lir_op_label(str_connect(handle_start_ident, LABEL_END_SUFFIX), true);

        // beq i != 1 -> select_case_1.end
        OP_PUSH(lir_op_new(LIR_OPCODE_BEE, chan_select_case_index, int_operand(i), handle_start->output));
        OP_PUSH(lir_op_bal(handle_end->output));
        OP_PUSH(handle_start);
        // handle body
        linear_body(m, select_case->handle_body);
        // bl select end
        OP_PUSH(lir_op_bal(lir_label_operand(select_end_ident, true)););
        OP_PUSH(handle_end);
    }

    // default case
    if (select_stmt->has_default) {
        ast_select_case_t *select_case = select_stmt->cases->take[select_stmt->cases->count - 1];
        linear_body(m, select_case->handle_body);
    }

    // handle end
    OP_PUSH(lir_op_label(select_end_ident, true));
}

// a call moves its arguments and results by the abi, #naked asm has them where its signature says
static void linear_naked_abi_check(module_t *m, ast_fndef_t *fn) {
    LINEAR_ASSERTF(!fn->is_naked || abi_naked(fn), "#naked asm '%s' has other registers than a call, it is called as %s",
                   fn->fn_name, ast_naked_call(fn, "CALL"));
}

/**
 * - 函数参数使用 param var 存储,按约定从左到右(code.result 为 param, code.first 为实参)
 * - code.operand 模仿 phi body 弄成列表的形式！
 * - 可能存在错误需要确认
 * @param c
 * @param expr
 * @return
 */
static lir_operand_t *linear_call_impl(module_t *m, ast_expr_t expr, lir_operand_t *target, bool check_error) {
    ast_call_t *call = expr.value;
    lir_operand_t *fn_target = NULL;
    type_fn_t *type_fn = NULL;
    slice_t *args = slice_new();

    bool is_global_fn = false;
    bool is_box = call->left.type.kind == TYPE_REF;

    if (call->left.assert_type == AST_EXPR_SELECT) {
        do {
            ast_expr_select_t *select = call->left.value;
            type_t select_left_type = select->left.type;
            if (select_left_type.ident_kind != TYPE_IDENT_INTERFACE) {
                break;
            }

            type_interface_t *interface_type = select_left_type.interface;

            // find index
            int index = -1;
            type_t *interface_fn_type = NULL;
            for (int i = 0; i < interface_type->elements->length; ++i) {
                type_t *element = ct_list_value(interface_type->elements, i);
                assert(element->kind == TYPE_FN);
                if (str_equal(element->fn->fn_name, select->key)) {
                    index = i;
                    interface_fn_type = element;
                    break;
                }
            }
            assert(index != -1); // infer 已经校验过了

            // linear select left get union target
            lir_operand_t *interface_target = linear_expr(m, select->left, NULL);

            /**
             * typedef struct {
             *   value_casting value;
             *   n_vtable_t *vtable; // { rtype_t *rtype; void *methods[]; }
             * } n_interface_t;
             */
            lir_operand_t *vtable_target = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
            lir_operand_t *src = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), interface_target,
                                                       offsetof(n_interface_t, vtable));
            OP_PUSH(lir_op_move(vtable_target, src));

            fn_target = temp_var_operand(m, type_kind_new(TYPE_ANYPTR)); // fn target 可以直接调用
            src = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), vtable_target,
                                        offsetof(n_vtable_t, methods) + POINTER_SIZE * index);
            OP_PUSH(lir_op_move(fn_target, src));
            type_fn = interface_fn_type->fn;

            // get self, 不需要进行额外的数据分配， union_casting 中已经进行了数据处理, 直接按照 anyptr 进行数据处理即可
            lir_operand_t *self_target_ptr = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
            src = indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), interface_target, 0);
            OP_PUSH(lir_op_move(self_target_ptr, src));
            slice_push(args, self_target_ptr);

            is_global_fn = true;
        } while (0);
    } else {
        // global ident call optimize to 'call symbol'
        fn_target = global_fn_symbol(m, call->left);
        if (!fn_target) {
            // Calling through (*p) must use the pointed-to fields in place.
            ast_unary_expr_t *unary = call->left.assert_type == AST_EXPR_UNARY ? call->left.value : NULL;
            if (unary && unary->op == AST_OP_IA) {
                fn_target = linear_expr(m, unary->operand, NULL);
            } else {
                fn_target = linear_expr(m, call->left, NULL);
            }
        } else {
            is_global_fn = true;
            linear_naked_abi_check(m, symbol_table_get(((ast_ident *) call->left.value)->literal)->ast_value);
        }

        type_fn = is_box ? call->left.type.ptr->value_type.fn : call->left.type.fn;
    }

    assert(type_fn);
    assert(fn_target);

    // call 所有的参数都丢到 params 变量中
    for (int i = 0; i < type_fn->param_types->length; ++i) {
        if (type_fn->is_rest && i >= type_fn->param_types->length - 1) {
            // is_rest 超载情况处理
            type_t *rest_list_type = ct_list_value(type_fn->param_types, i);
            assertf(rest_list_type->kind == TYPE_VEC, "is_rest param must list type");

            // actual 的参数个数与 formal 的参数一致，并且 actual last type(must list) == formal last type 一致。
            if (call->args->length == type_fn->param_types->length && (call->args->length - 1) == i) {
                ast_expr_t *last_arg = ct_list_value(call->args, i);

                // last param
                if (type_compare(*rest_list_type, last_arg->type)) {
                    lir_operand_t *actual_operand = linear_expr(m, *last_arg, NULL);
                    slice_push(args, actual_operand);
                    break;
                }
            }

            // actual 剩余的所有参数进行 linear_expr 之后 都需要用一个数组收集起来，并写入到 target_operand 中
            int len = call->args->length - i; // 5, 1
            bool is_x = m->is_x;
            lir_operand_t *rest_vec_target = is_x
                                                 ? linear_stack_vec_new(m, *rest_list_type, len, NULL)
                                                 : linear_unsafe_vec_new(m, *rest_list_type, len, NULL);
            type_t vec_element_type = rest_list_type->vec->element_type;

            int index = 0;
            for (int j = i; j < call->args->length; ++j) {
                ast_expr_t *arg = ct_list_value(call->args, j);
                lir_operand_t *rest_src_target = linear_expr(m, *arg, NULL);

                // no check
                lir_operand_t *index_target = int_operand(index);
                bool direct = !linear_need_barrier_ptr(m, vec_element_type) &&
                              vec_element_type.storage_kind != STORAGE_KIND_IND;
                lir_operand_t *arg_dst_target = linear_inline_vec_element_addr_no_check(m, rest_vec_target,
                    index_target, vec_element_type, direct ? &vec_element_type : NULL);

                // 基于 vec_element_type 判断 assign 的 item 类型
                if (linear_need_barrier_ptr(m, vec_element_type)) {
                    // TODO check barrier is enable
                    push_rt_call(m, RT_CALL_WRITE_BARRIER, NULL, 2, arg_dst_target, rest_src_target);
                } else {
                    linear_store(m, vec_element_type, arg_dst_target, rest_src_target);
                }

                index += 1;
            }

            slice_push(args, rest_vec_target);
            break;
        }

        // 普通情况参数处理
        ast_expr_t *actual_expr = ct_list_value(call->args, i);
        lir_operand_t *actual_operand = linear_expr(m, *actual_expr, NULL);
        // a register an asm body names goes in as it is: the argument moves before a call are one parallel
        // move, the allocator reads every source before it writes an argument register
        bool asm_reg = m->current_closure->fndef->is_asm && actual_operand->assert_type == LIR_OPERAND_REG;

        // call args 必须是 VAR 类型，避免 lower 阶段产生额外的 LEA 指令打断并行移动编号
        if (actual_operand->assert_type != LIR_OPERAND_VAR && !asm_reg) {
            lir_operand_t *temp = temp_var_operand(m, actual_expr->type);
            OP_PUSH(lir_op_move(temp, actual_operand));
            actual_operand = temp;
        }
        slice_push(args, actual_operand);
    }

    if (is_box) {
        // a ref<fn(...)> points to {entry, captures}, the captures go in as the env
        type_t ptr = type_kind_new(TYPE_ANYPTR);
        lir_operand_t *entry = temp_var_operand(m, ptr);
        OP_PUSH(lir_op_move(entry, indirect_addr_operand(m, ptr, fn_target, 0)));
        slice_push(args, lea_operand_pointer(m, indirect_addr_operand(m, ptr, fn_target, POINTER_SIZE)));
        fn_target = entry;
    } else if (!is_global_fn && type_fn->env) {
        lir_operand_t *env = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
        OP_PUSH(lir_op_move(env, fn_target));
        slice_push(args, env);
        fn_target = symbol_label_operand(m, type_fn->env->ident);
    } else if (!is_global_fn) {
        type_t ptr = type_kind_new(TYPE_ANYPTR);
        lir_operand_t *entry = temp_var_operand(m, ptr);
        OP_PUSH(lir_op_move(entry, indirect_addr_operand(m, ptr, fn_target, 0)));
        fn_target = entry;
    }

    lir_operand_t *temp = NULL;
    if (call->return_type.kind != TYPE_VOID) {
        temp = temp_var_operand(m, call->return_type);
    }

    // call base_target,params -> target
    OP_PUSH(lir_op_new(LIR_OPCODE_CALL, fn_target, operand_new(LIR_OPERAND_ARGS, args), temp));

    // a catch over this call branches on the errable it returns
    if (!check_error) return temp;

    // 目标函数可能会产生错误才需要进行错误判断，并跳转到对应的 error label 或者 continue label
    if (is_errable_return(type_fn)) {
        char *end = lir_label_ident(m->current_closure, ".result.value");
        OP_PUSH(lir_op_new(LIR_OPCODE_BNE, int_operand(hash_string(ERRABLE_ERROR_TAG)),
                           indirect_addr_operand(m, type_kind_new(TYPE_UINT64), temp, 0), lir_label_operand(end, true)));
        // an .n error gets a trace frame in each fn it passes through; an .x fn keeps no trace, so its
        // error starts one here
        if (!m->current_closure->fndef->is_x) {
            linear_rt_call_at(m, type_fn->is_x ? RT_CALL_CO_THROW_ERROR : RT_CALL_CO_ERROR_TRACE, NULL);
        }
        type_t error_type = errable_error_type(type_fn->return_type);
        linear_return_error(m, error_type, linear_errable_payload(m, temp, error_type));
        OP_PUSH(lir_op_label(end, true));
        temp = linear_errable_payload(m, temp, errable_value_type(type_fn->return_type));
    }

    if (temp) {
        return linear_super_move(m, expr.type, target, temp);
    }

    return target;
}

static lir_operand_t *linear_call(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    return linear_call_impl(m, expr, target, true);
}

static lir_operand_t *linear_logical_or(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    assert(expr.type.kind == TYPE_BOOL);
    // 编译 left, 如果 left 为 true,则直接返回 true
    ast_binary_expr_t *logical_expr = expr.value;
    lir_operand_t *logic_end_operand = lir_label_operand(lir_label_ident(m->current_closure, LOGICAL_OR_IDENT), true);

    // xxx left -> result
    lir_operand_t *left_src = linear_expr(m, logical_expr->left, NULL);
    linear_super_move(m, expr.type, target, left_src);

    // beq result,true -> logic_or_end
    OP_PUSH(lir_op_new(LIR_OPCODE_BEE, bool_operand(true), target, logic_end_operand));

    // mov right -> result
    lir_operand_t *right_src = linear_expr(m, logical_expr->right, NULL);
    linear_super_move(m, expr.type, target, right_src);

    // logic_end:
    OP_PUSH(lir_op_new(LIR_OPCODE_LABEL, NULL, NULL, logic_end_operand));
    return target;
}

static lir_operand_t *linear_logical_and(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    assert(expr.type.kind == TYPE_BOOL);

    // 编译 left, 如果 left 为 true,则直接返回 true
    ast_binary_expr_t *logical_expr = expr.value;

    lir_operand_t *logic_end_operand = lir_label_operand(lir_label_ident(m->current_closure, LOGICAL_AND_IDENT), true);

    // xxx left -> result
    lir_operand_t *left_target = linear_expr(m, logical_expr->left, NULL);
    OP_PUSH(lir_op_move(target, left_target));

    // beq result,true -> logic_or_end
    OP_PUSH(lir_op_new(LIR_OPCODE_BEE, bool_operand(false), target, logic_end_operand));

    // mov right -> result
    lir_operand_t *right_target = linear_expr(m, logical_expr->right, NULL);
    OP_PUSH(lir_op_move(target, right_target));

    // logic_end:
    OP_PUSH(lir_op_new(LIR_OPCODE_LABEL, NULL, NULL, logic_end_operand));
    return target;
}

static lir_operand_t *linear_binary(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_binary_expr_t *binary_expr = expr.value;

    // && and || write their first part into the result before they read the second, and the second can read the
    // place the caller assigns to (node.shrink = !a && node.shrink): a result of the caller's is built in a temp
    // and moved there at the end
    if (binary_expr->op == AST_OP_OR_OR || binary_expr->op == AST_OP_AND_AND) {
        lir_operand_t *result = temp_var_operand_with_alloc(m, expr.type);
        if (binary_expr->op == AST_OP_OR_OR) {
            linear_logical_or(m, expr, result);
        } else {
            linear_logical_and(m, expr, result);
        }
        return linear_super_move(m, expr.type, target, result);
    }

    if (!target) {
        target = temp_var_operand_with_alloc(m, expr.type);
    }

    lir_operand_t *left_target = linear_expr(m, binary_expr->left, NULL);
    lir_operand_t *right_target = linear_expr(m, binary_expr->right, NULL);
    lir_opcode_t opcode = ast_op_convert[binary_expr->op];
    if (is_float(binary_expr->left.type.kind) && ast_op_is_cmp(binary_expr->op)) {
        opcode = ast_op_convert[float_cmp_canonical(binary_expr->op, &left_target, &right_target)];
    }
    if (is_unsigned(binary_expr->left.type.kind)) {
        if (opcode == LIR_OPCODE_SSHR) {
            opcode = LIR_OPCODE_USHR;
        } else if (opcode == LIR_OPCODE_SDIV) {
            opcode = LIR_OPCODE_UDIV;
        } else if (opcode == LIR_OPCODE_SREM) {
            opcode = LIR_OPCODE_UREM;
        } else if (opcode == LIR_OPCODE_SLT) {
            opcode = LIR_OPCODE_USLT;
        } else if (opcode == LIR_OPCODE_SLE) {
            opcode = LIR_OPCODE_USLE;
        } else if (opcode == LIR_OPCODE_SGT) {
            opcode = LIR_OPCODE_USGT;
        } else if (opcode == LIR_OPCODE_SGE) {
            opcode = LIR_OPCODE_USGE;
        }
    }

    if (binary_expr->left.type.kind == TYPE_STRING && binary_expr->right.type.kind == TYPE_STRING) {
        switch (opcode) {
            case LIR_OPCODE_ADD: {
                // the joined string is gc managed storage, as a vec literal is: x mode has no gc heap, nor the
                // coroutine and safepoint the runtime concat looks for
                LINEAR_ASSERTF(!m->is_x, "string concatenation is not supported in .x, use string.alloc with an allocator");
                lir_operand_t *out_ptr = linear_lea_builtin_value_struct(m, target);
                left_target = linear_lea_builtin_value_struct(m, left_target);
                right_target = linear_lea_builtin_value_struct(m, right_target);
                push_rt_call(m, RT_CALL_STRING_CONCAT, NULL, 3, out_ptr, left_target, right_target);
                break;
            }
            case LIR_OPCODE_SEE: {
                left_target = linear_lea_builtin_value_struct(m, left_target);
                right_target = linear_lea_builtin_value_struct(m, right_target);
                push_rt_call(m, RT_CALL_STRING_EE, target, 2, left_target, right_target);
                break;
            }
            case LIR_OPCODE_SNE: {
                left_target = linear_lea_builtin_value_struct(m, left_target);
                right_target = linear_lea_builtin_value_struct(m, right_target);
                push_rt_call(m, RT_CALL_STRING_NE, target, 2, left_target, right_target);
                break;
            }
            case LIR_OPCODE_SGT: {
                left_target = linear_lea_builtin_value_struct(m, left_target);
                right_target = linear_lea_builtin_value_struct(m, right_target);
                push_rt_call(m, RT_CALL_STRING_GT, target, 2, left_target, right_target);
                break;
            }
            case LIR_OPCODE_SGE: {
                left_target = linear_lea_builtin_value_struct(m, left_target);
                right_target = linear_lea_builtin_value_struct(m, right_target);
                push_rt_call(m, RT_CALL_STRING_GE, target, 2, left_target, right_target);
                break;
            }
            case LIR_OPCODE_SLT: {
                left_target = linear_lea_builtin_value_struct(m, left_target);
                right_target = linear_lea_builtin_value_struct(m, right_target);
                push_rt_call(m, RT_CALL_STRING_LT, target, 2, left_target, right_target);
                break;
            }
            case LIR_OPCODE_SLE: {
                left_target = linear_lea_builtin_value_struct(m, left_target);
                right_target = linear_lea_builtin_value_struct(m, right_target);
                push_rt_call(m, RT_CALL_STRING_LE, target, 2, left_target, right_target);
                break;
            }
            default: {
                assertf(false, "not support string operator %d", ast_expr_op_str[binary_expr->op]);
            }
        }

        return target;
    }

    OP_PUSH(lir_op_new(opcode, left_target, right_target, target));

    return target;
}

// a & or an as anyptr gives the address of the value to code the compiler does not follow, so a stack aggregate it
// points into keeps its slot for the whole function (see src/register/stack_merge.c). The address is good until the
// function returns, as in C.
static void linear_stack_pin(module_t *m, lir_operand_t *operand) {
    if (operand->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
        operand = ((lir_indirect_addr_t *) operand->value)->base;
    }

    if (operand->assert_type != LIR_OPERAND_VAR) {
        return;
    }

    lir_var_t *var = operand->value;
    table_set(m->current_closure->stack_pins, var->old, var);
}

/**
 * - (1 + 1)
 * NOT first_param => result_target
 * @param c
 * @param expr
 * @param result_target
 * @return
 */
static lir_operand_t *linear_unary(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_unary_expr_t *unary_expr = expr.value;

    // Preserve the original lvalue for &(*p). Evaluating *p first copies
    // indirect values such as vec and struct headers into a temporary, so a
    // pointer-receiver method would mutate the temporary instead of *p.
    if (unary_expr->op == AST_OP_LA && unary_expr->operand.assert_type == AST_EXPR_UNARY) {
        ast_unary_expr_t *inner_unary = unary_expr->operand.value;
        if (inner_unary->op == AST_OP_IA) {
            lir_operand_t *src = linear_expr(m, inner_unary->operand, NULL);
            if (!target) {
                target = temp_var_operand_with_alloc(m, expr.type);
            }
            return linear_super_move(m, expr.type, target, src);
        }
    }

    lir_operand_t *first = linear_expr(m, unary_expr->operand, NULL);

    // 判断 first 的类型，如果是 imm 数，则直接对 int_value 取反，否则使用 lir minus  指令编译
    // !imm 为异常, parse 阶段已经识别了, [] 有可能
    if (unary_expr->op == AST_OP_NEG && first->assert_type == LIR_OPERAND_IMM) {
        lir_imm_t *imm = first->value;
        assertf(is_number(imm->kind), "only number can neg operate");
        if (is_integer(imm->kind)) {
            lir_fold_normalize(imm->kind, (int64_t) (0 - imm->uint_value), &imm->int_value);
        } else {
            imm->f64_value = 0 - imm->f64_value;
        }

        return linear_super_move(m, expr.type, target, first);
    }

    if (unary_expr->op == AST_OP_NOT) {
        assert(unary_expr->operand.type.kind == TYPE_BOOL);
        if (first->assert_type == LIR_OPERAND_IMM) {
            lir_imm_t *imm = first->value;
            imm->bool_value = !imm->bool_value;
            return linear_super_move(m, expr.type, target, first);
        }

        if (!target) {
            target = temp_var_operand_with_alloc(m, expr.type);
        }

        // bool not to bit xor  !true = xor $1,true
        OP_PUSH(lir_op_new(LIR_OPCODE_XOR, first, bool_operand(true), target));
        return target;
    }


    // neg source -> target
    if (!target) {
        target = temp_var_operand_with_alloc(m, expr.type);
    }

    // &var
    if (unary_expr->op == AST_OP_LA) {
        linear_stack_pin(m, first);

        // 如果是 stack_type, 则直接移动到 target 即可，src 中存放的已经是一个栈指针了，没有必要再 lea 了
        if (unary_expr->operand.type.storage_kind == STORAGE_KIND_IND) {
            // 必须 move target，这同时也是一个类型转换的过程
            OP_PUSH(lir_op_move(target, first));
            return target;
        }

        // super_move 只有 target == null, 此时直接返回 first
        lir_operand_t *src_operand;
        if (first->assert_type == LIR_OPERAND_INDIRECT_ADDR) {
            lir_indirect_addr_t *indirect_addr = first->value;
            if (indirect_addr->offset == 0 && !indirect_addr->index) {
                // indirect addr base 就是指针本身
                src_operand = indirect_addr->base;
            } else {
                src_operand = lea_operand_pointer(m, first);
            }
        } else {
            src_operand = lea_operand_pointer(m, first);
        }


        return linear_super_move(m, expr.type, target, src_operand);
    }


    // *var
    // int a = *b
    // vec<2> a = *b
    // person_t a = *b
    // 所以 target 真的有足够的空间么？target 默认就是 ptr， 无论是不是超过 8byte!
    // first 是个 ptr
    if (unary_expr->op == AST_OP_IA) {
        // checking TODO 性能问题，暂时不启用
        //        if (unary_expr->operand.type.kind == TYPE_PTR) {
        //            push_rt_call(m, RT_CALL_PTR_VALID, NULL, 1, first);
        //            linear_has_panic(m);
        //        }

        if (!target) {
            target = temp_var_operand_with_alloc(m, expr.type);
        }

        // indirect addr first, and mov
        lir_operand_t *src = first;
        if (expr.type.storage_kind != STORAGE_KIND_IND) {
            src = indirect_addr_operand(m, expr.type, first, 0);
        } else if (first->assert_type == LIR_OPERAND_SYMBOL_VAR) {
            // a global holds the pointer, super_move would copy the struct from the global itself
            src = temp_var_operand(m, unary_expr->operand.type);
            OP_PUSH(lir_op_move(src, first));
        }

        return linear_super_move(m, expr.type, target, src);
    }

    lir_opcode_t type = ast_op_convert[unary_expr->op];
    lir_op_t *unary = lir_op_new(type, first, NULL, target);
    OP_PUSH(unary);

    return target;
}

static lir_operand_t *linear_vec_slice(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_vec_slice_t *ast = expr.value;
    char *catch_label = linear_take_catch_panic(m);

    lir_operand_t *vec_target = linear_expr(m, ast->left, NULL);
    lir_operand_t *start_target = linear_expr(m, ast->start, NULL);
    lir_operand_t *end_target = linear_expr(m, ast->end, NULL);

    if (target == NULL) {
        target = temp_var_operand_with_alloc(m, ast->left.type);
    }
    lir_operand_t *out_ptr = linear_lea_builtin_value_struct(m, target);
    vec_target = linear_lea_builtin_value_struct(m, vec_target);
    lir_operand_t *ok = temp_var_operand(m, type_kind_new(TYPE_BOOL));
    type_t t = ast->left.type;
    int64_t element_size = t.kind == TYPE_VEC ? t.vec->element_type.storage_size : type_kind_sizeof(TYPE_UINT8);
    push_rt_call(m, RT_CALL_VEC_SLICE, ok, 6, out_ptr, vec_target, start_target, end_target,
                 int_operand(element_size), bool_operand(catch_label != NULL));

    linear_check_panic(m, catch_label, ok, bool_operand(false));

    return target;
}

/**
 * int a = list[0]
 * string s = list[1]
 */
static lir_operand_t *linear_vec_access(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_vec_access_t *ast = expr.value;
    char *catch_label = linear_take_catch_panic(m);

    lir_operand_t *vec_target = linear_vec_place(m, ast->left);
    lir_operand_t *index_target = linear_expr(m, ast->index, NULL);

    bool direct = expr.type.storage_kind != STORAGE_KIND_IND;
    lir_operand_t *src = linear_inline_vec_element_addr(m, vec_target, index_target, ast->element_type, catch_label,
                                                        direct ? &expr.type : NULL);

    if (!direct) {
        if (target == NULL) {
            //            target = temp_var_operand_with_alloc(m, expr.type);
            assert(src->assert_type == LIR_OPERAND_VAR);
            lir_var_t *src_var = src->value;
            src_var->type = expr.type;
        }
    }

    // bug: probindex[0].index = 1, 所以 target 应该由外部控制，如果没有 target 就返回引用的指针

    // 如果此时 list 发生了 grow, 则该地址会变成一个无效的脏地址，比如 grow(list).foo = list[1]
    // 所以对于 struct 的 access,这里的 target 不应该为 null
    return linear_super_move(m, expr.type, target, src);
}

/**
 * origin [1, foo, bar(), car.done]
 * call runtime.make_list => t1
 * move 1 => t1[0]
 * move foo => t1[1]
 * move bar() => t1[2]
 * move car.done => t1[3]
 * move t1 => target
 * @param c
 * @param new_list
 * @param vec_target
 * @return
 */
static lir_operand_t *linear_vec_new(module_t *m, ast_expr_t expr, lir_operand_t *vec_target) {
    ast_vec_new_t *ast = expr.value;
    type_t t = expr.type;

    vec_target = linear_unsafe_vec_new(m, t, ast->elements->length, vec_target);
    type_t vec_element_type = t.vec->element_type;

    if (ast->elements) {
        for (int i = 0; i < ast->elements->length; ++i) {
            ast_expr_t *item_expr = ct_list_value(ast->elements, i);

            lir_operand_t *index_target = int_operand(i);

            bool direct = !is_gc_alloc(vec_element_type.kind) && vec_element_type.storage_kind != STORAGE_KIND_IND;
            lir_operand_t *item_dst_target = linear_inline_vec_element_addr_no_check(m, vec_target, index_target,
                vec_element_type, direct ? &vec_element_type : NULL);

            lir_operand_t *item_src_target = linear_expr(m, *item_expr, NULL);

            // 基于 vec_element_type 判断 assign 的 item 类型
            if (is_gc_alloc(vec_element_type.kind)) {
                // TODO check barrier is enable
                push_rt_call(m, RT_CALL_WRITE_BARRIER, NULL, 2, item_dst_target, item_src_target);
            } else {
                linear_store(m, vec_element_type, item_dst_target, item_src_target);
            }
        }
    }

    return vec_target;
}

/**
 * int a = list[0]
 * list[0] = a
 *
 * target 不存在时表明需要地址引用, 比如 array_assign 中就调用了 array_access
 */
static lir_operand_t *linear_array_access(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_array_access_t *ast = expr.value;
    char *catch_label = linear_take_catch_panic(m);

    lir_operand_t *array_target = linear_expr(m, ast->left, NULL);
    lir_operand_t *index_target = linear_expr(m, ast->index, NULL);

    // the address of a global array is in a var already, so this global holds a pointer to one
    if (array_target->assert_type == LIR_OPERAND_SYMBOL_VAR) {
        lir_operand_t *pointer = temp_var_operand(m, ast->left.type);
        OP_PUSH(lir_op_move(pointer, array_target));
        array_target = pointer;
    }

    // 自动解构
    type_t arr_type = ast->left.type;
    if (ast->left.type.kind == TYPE_REF || ast->left.type.kind == TYPE_PTR) {
        arr_type = ast->left.type.ptr->value_type;
    }
    // item_targe 的类型是 ptr, 指向了 element_addr,
    bool direct = expr.type.storage_kind != STORAGE_KIND_IND;
    lir_operand_t *item_target = linear_inline_arr_element_addr(m, array_target, index_target, arr_type, catch_label,
                                                                direct ? &expr.type : NULL);

    if (!direct) {
        if (target == NULL) {
            //            target = temp_var_operand_with_alloc(m, expr.type);
            assert(item_target->assert_type == LIR_OPERAND_VAR);
            lir_var_t *item_var = item_target->value;
            item_var->type = expr.type;
        }
    }

    // 如果此时 list 发生了 grow, 则该地址会变成一个无效的脏地址，比如 grow(list).foo = list[1]
    // 所以对于 struct 的 access,这里的 target 不应该为 null
    return linear_super_move(m, expr.type, target, item_target);
}

/**
 * 采用和 struct 一样的在栈上分配的方式,  target 是一个 var，其中保存了栈上的指针
 * 最终返回值是一个中转变量，其指向了 arr 所在的内存区域。
 * @param m
 * @param expr
 * @param target
 * @return
 */
static lir_operand_t *linear_array_new(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_array_new_t *ast = expr.value;
    type_t type_array = expr.type;

    lir_operand_t **early = linear_literal_reads_first(m, target, ast->elements->length, linear_list_part, ast->elements);
    if (!target) {
        target = temp_var_operand_with_alloc(m, type_array);
    }

    bool arr_in_heap = lir_in_heap(m, type_array);
    assert(target && target->assert_type == LIR_OPERAND_VAR);

    lir_operand_t *target_ref = temp_var_operand(m, type_refof(type_array));
    OP_PUSH(lir_op_move(target_ref, target));

    type_t element_type = type_array.array->element_type;
    for (uint64_t i = 0; i < ast->elements->length; ++i) {
        lir_operand_t *item_target = linear_inline_arr_element_addr_not_check(
                m, target_ref, int_operand(i), type_array,
                element_type.storage_kind != STORAGE_KIND_IND ? &element_type : NULL);

        ast_expr_t *item_expr = ct_list_value(ast->elements, i);
        if (early && early[i]) {
            linear_store(m, element_type, item_target, early[i]);
        } else if (arr_in_heap) {
            lir_operand_t *item_src = linear_expr(m, *item_expr, NULL);
            linear_store(m, element_type, item_target, item_src);
        } else {
            linear_expr(m, *item_expr, item_target);
        }
    }

    // the gc gives memory that is zero
    if (!arr_in_heap || element_type.storage_kind != STORAGE_KIND_DIR) {
        linear_default_elements(m, type_array, target_ref, ast->elements->length);
    }

    return target;
}

static void linear_array_repeat_element(module_t *m, type_t type_array, lir_operand_t *target_ref, lir_operand_t *index,
                                        lir_operand_t *value) {
    type_t element_type = type_array.array->element_type;
    lir_operand_t *item_target = linear_inline_arr_element_addr_not_check(
            m, target_ref, index, type_array, element_type.storage_kind != STORAGE_KIND_IND ? &element_type : NULL);
    if (lir_in_heap(m, type_array)) {
        linear_store(m, element_type, item_target, value);
    } else {
        linear_super_move(m, element_type, item_target, value);
    }
}

/**
 * [value; length]: a store for each element, and for a large array as Rust does it: bytes and zeros are a memset, the
 * others a loop
 *
 *  index = 0
 * start:
 *  target[index] = value
 *  index += 1
 *  if index < length goto start
 * end:
 */
static lir_operand_t *linear_array_repeat_new(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_array_repeat_new_t *ast = expr.value;
    type_t type_array = expr.type;

    if (!target) {
        target = temp_var_operand_with_alloc(m, type_array);
    }

    assert(target && target->assert_type == LIR_OPERAND_VAR);

    lir_operand_t *target_ref = temp_var_operand(m, type_refof(type_array));
    OP_PUSH(lir_op_move(target_ref, target));

    lir_operand_t *value = linear_expr(m, ast->default_element, NULL);
    type_t element_type = type_array.array->element_type;
    int64_t length = type_array.array->length;

    if (type_array.storage_size <= LIR_ZERO_INLINE_MAX) {
        for (int64_t i = 0; i < length; ++i) {
            linear_array_repeat_element(m, type_array, target_ref, int_operand(i), value);
        }
        return target;
    }

    if (value->assert_type == LIR_OPERAND_IMM && ((lir_imm_t *) value->value)->uint_value == 0) {
        linear_zero_call(m, target_ref, 0, type_array.storage_size);
        return target;
    }

    if (element_type.storage_kind == STORAGE_KIND_DIR && element_type.storage_size == BYTE) {
        push_rt_call(m, RT_CALL_MEMSET, NULL, 3, target_ref, value, int_operand(length));
        return target;
    }

    char *start_ident = lir_label_ident(m->current_closure, ARRAY_REPEAT_IDENT);
    lir_operand_t *index = temp_var_operand(m, type_kind_new(TYPE_INT));
    OP_PUSH(lir_op_move(index, int_operand(0)));

    OP_PUSH(lir_op_label(start_ident, true));
    linear_array_repeat_element(m, type_array, target_ref, index, value);
    OP_PUSH(lir_op_new(LIR_OPCODE_ADD, index, int_operand(1), index));
    OP_PUSH(lir_op_new(LIR_OPCODE_BLT, index, int_operand(length), lir_label_operand(start_ident, true)));
    OP_PUSH(lir_op_label(str_connect(start_ident, LABEL_END_SUFFIX), true));

    return target;
}

static lir_operand_t *linear_env_access(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    return linear_super_move(m, expr.type, target, linear_env_slot(m, expr));
}

/**
 * foo.bar
 * foo[0].bar
 * foo.bar.car
 * 证明非变量
 * @param c
 * @param ast
 * @param target
 * @return
 */
static lir_operand_t *linear_map_access(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_map_access_t *ast = expr.value;
    char *catch_label = linear_take_catch_panic(m);

    // linear base address left_target
    lir_operand_t *map_target = linear_expr(m, ast->left, NULL);
    map_target = linear_lea_builtin_value_struct(m, map_target);

    // linear key to temp var
    lir_operand_t *key_ref = lea_operand_pointer(m, linear_expr(m, ast->key, NULL));

    lir_operand_t *value_target = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
    push_rt_call(m, RT_CALL_MAP_ACCESS, value_target, 3, map_target, key_ref, bool_operand(catch_label != NULL));

    linear_check_panic(m, catch_label, value_target, int_operand(0));

    if (expr.type.storage_kind != STORAGE_KIND_IND) {
        value_target = indirect_addr_operand(m, expr.type, value_target, 0);
    } else {
        if (target == NULL) {
            assert(value_target->assert_type == LIR_OPERAND_VAR);
            lir_var_t *src_var = value_target->value;
            src_var->type = expr.type;
        }
    }

    return linear_super_move(m, expr.type, target, value_target);
}

/**
 * @param c
 * @param ast
 * @param base_target
 * @return
 */
static lir_operand_t *linear_set_new(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    LINEAR_ASSERTF(!m->is_x, "set literal is not supported in .x");
    ast_set_new_t *ast = expr.value;
    type_t t = expr.type;

    target = linear_default_set(m, t, target);
    lir_operand_t *set_ptr = linear_lea_builtin_value_struct(m, target);

    // 默认值初始化 rt_call map_assign
    for (int i = 0; i < ast->elements->length; ++i) {
        ast_map_element_t *element = ct_list_value(ast->elements, i);
        ast_expr_t key_expr = element->key;
        lir_operand_t *key_target = linear_expr(m, key_expr, NULL);
        lir_operand_t *key_ref = lea_operand_pointer(m, key_target);
        push_rt_call(m, RT_CALL_SET_ADD, NULL, 2, set_ptr, key_ref);
    }

    return target;
}

/**
 * @param c
 * @param ast
 * @param base_target
 * @return
 */
static lir_operand_t *linear_map_new(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    LINEAR_ASSERTF(!m->is_x, "map literal is not supported in .x");
    ast_map_new_t *ast = expr.value;
    type_t map_type = expr.type;

    target = linear_default_map(m, map_type, target);
    lir_operand_t *map_ptr = linear_lea_builtin_value_struct(m, target);

    // 默认值初始化 rt_call map_assign
    for (int i = 0; i < ast->elements->length; ++i) {
        ast_map_element_t *element = ct_list_value(ast->elements, i);
        ast_expr_t key_expr = element->key;
        lir_operand_t *key_ref = lea_operand_pointer(m, linear_expr(m, key_expr, NULL));

        lir_operand_t *value_ptr_target = temp_var_operand_with_alloc(m, type_kind_new(TYPE_ANYPTR));
        push_rt_call(m, RT_CALL_MAP_ASSIGN, value_ptr_target, 2, map_ptr, key_ref);

        if (map_type.map->value_type.storage_kind != STORAGE_KIND_IND) {
            value_ptr_target = indirect_addr_operand(m, map_type.map->value_type, value_ptr_target, 0);
        }

        lir_operand_t *value_src = linear_expr(m, element->value, NULL);
        linear_store(m, map_type.map->value_type, value_ptr_target, value_src);
    }

    return target;
}

/**
 * mov [base+slot,n] => target
 * bar().baz
 * @param c
 * @param ast
 * @param target
 * @return
 */
static lir_operand_t *linear_struct_select(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_struct_select_t *ast = expr.value;

    lir_operand_t *struct_target = linear_expr(m, ast->instance, NULL);
    type_t type_struct = ast->instance.type;
    if (is_struct_ref(type_struct)) {
        type_struct = type_struct.ptr->value_type;
    } else if (is_struct_ptr(type_struct)) {
        type_struct = type_struct.ptr->value_type;
        // TODO inline 校验, 校验失败调用 panic
        //        push_rt_call(m, RT_CALL_PTR_VALID, NULL, 1, struct_target);
        //        linear_has_panic(m);
    }

    assert(type_struct.kind == TYPE_STRUCT);

    uint64_t offset = type_struct_offset(type_struct.struct_, ast->key);

    // 如果 target 存在则进行数据 copy, 否则优先返回引用 operand
    // 对于 scala type 返回 [struct_target+offset|scala type]
    // 对于 big type 使用 lea 加载指针地址，并返回对应的指针类型

    // 先找到存放地址(可以用 indirect addr 算出来, 也可以直接用加法算出来？)
    // 总之先找到存放数据的 addr(这里直接计算出了)
    lir_operand_t *src = indirect_addr_operand(m, expr.type, struct_target, offset);
    if (expr.type.storage_kind == STORAGE_KIND_DIR) {
        vec_part_operand(src, field_vec_part(type_struct, ast->key, &ast->instance));
    }

    if (expr.type.storage_kind == STORAGE_KIND_IND) {
        src = lea_operand_pointer(m, src);
        assert(src->assert_type == LIR_OPERAND_VAR);
        lir_var_t *src_var = src->value;

        // 调整为 expr.type
        src_var->type = expr.type;
    }

    return linear_super_move(m, expr.type, target, src);
}

/**
 * mov [base+slot,n] => target
 * bar().baz
 * @param c
 * @param ast
 * @param target
 * @return
 */
static lir_operand_t *linear_tuple_access(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_tuple_access_t *ast = expr.value;
    linear_take_catch_panic(m); // the index is checked at compile time, so a catch right after it gets nothing

    // may be symbol_var
    lir_operand_t *tuple_target = linear_expr(m, ast->left, NULL);
    type_t t = ast->left.type;
    uint64_t item_size = ast->element_type.storage_size;
    if (t.kind == TYPE_REF || t.kind == TYPE_PTR) {
        t = t.ptr->value_type;
    }
    uint64_t offset = type_tuple_offset(t.tuple, ast->index);

    lir_operand_t *src = indirect_addr_operand(m, ast->element_type, tuple_target, offset);

    // 如果是 struct/arr 的话，src 中存储的应该是指向的 addr, 从而方便 super move
    if (ast->element_type.storage_kind == STORAGE_KIND_IND) {
        src = lea_operand_pointer(m, src);
        assert(src->assert_type == LIR_OPERAND_VAR);
        lir_var_t *src_var = src->value;

        // 调整为 expr.type
        src_var->type = expr.type;
    }

    return linear_super_move(m, ast->element_type, target, src);
}

/**
 * struct_new 初始化时还无法判断当前 struct 是否会出现逃逸行为，所以无法判断应该在栈上还是堆上分配
 *
 * foo.bar = 1
 *
 * person baz = person {
 *  age = 100
 *  sex = true
 * }
 *
 * var a = (person{age=1}).age
 * @param c
 * @param ast
 * @param target
 * @return
 */
static lir_operand_t *linear_struct_new(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_struct_new_t *ast = expr.value;
    type_t t = expr.type;

    // read before the target is created: a temp of its own reads nothing it writes
    lir_operand_t **early =
            linear_literal_reads_first(m, target, ast->properties->length, linear_struct_part, ast);
    if (!target) {
        target = temp_var_operand_with_alloc(m, t);
    }

    assert(target && target->assert_type == LIR_OPERAND_VAR);


    // 快速赋值,由于 struct 的相关属性都存储在 type 中，所以偏移量等值都需要在前端完成计算
    table_t *exists = table_new();
    for (int i = 0; i < ast->properties->length; ++i) {
        struct_property_t *p = ct_list_value(ast->properties, i);

        table_set(exists, p->name, p);

        // struct 的 key.key 是不允许使用表达式的, 计算偏移，进行 move
        uint64_t offset = type_struct_offset(t.struct_, p->name);

        assertf(p->right, "struct new property_expr value empty");
        ast_expr_t *property_expr = p->right;

        lir_operand_t *dst = indirect_addr_operand(m, p->type, target, offset);
        if (p->type.storage_kind == STORAGE_KIND_IND) {
            // foo.bar = person {}
            dst = lea_operand_pointer(m, dst);
        }

        if (early && early[i]) {
            linear_store(m, p->type, dst, early[i]);
        } else if (t.in_heap) {
            lir_operand_t *src = linear_expr(m, *property_expr, NULL);
            linear_store(m, p->type, dst, src);
        } else {
            linear_expr(m, *property_expr, dst);
        }
    }

    linear_struct_fill_default(m, t, target, exists);

    return target;
}

/**
 * var a = (1, a, 1.25)
 * @param c
 * @param ast
 * @param target
 * @return
 */
static lir_operand_t *linear_tuple_new(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_tuple_new_t *ast = expr.value;

    lir_operand_t **early = linear_literal_reads_first(m, target, ast->elements->length, linear_list_part, ast->elements);
    if (!target) {
        target = temp_var_operand_with_alloc(m, expr.type);
    }

    int64_t offset = 0;
    for (int i = 0; i < ast->elements->length; ++i) {
        ast_expr_t *element = ct_list_value(ast->elements, i);

        int64_t element_size = element->type.storage_size;
        int64_t element_align = element->type.align;

        // tuple 和 struct 一样需要对齐，不然没法做 gc_bits
        offset = align_up(offset, element_align);

        // 基于 target 计算 addr
        lir_operand_t *dst = indirect_addr_operand(m, element->type, target, offset);
        if (element->type.storage_kind == STORAGE_KIND_IND) {
            dst = lea_operand_pointer(m, dst);
        }

        if (early && early[i]) {
            linear_store(m, element->type, dst, early[i]);
        } else if (expr.type.in_heap) {
            lir_operand_t *src = linear_expr(m, *element, NULL);
            linear_store(m, element->type, dst, src);
        } else {
            linear_expr(m, *element, dst);
        }

        offset += element_size;
    }

    return target;
}

/**
 * 生成 tagged enum 变体构造的代码
 * 实现方式：创建 payload 数据，然后用 union casting 包装
 */
static lir_operand_t *linear_tagged_union_new(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_tagged_union_t *tagged_new = expr.value;

    int64_t tag_hash = hash_string(tagged_new->tagged_name);
    lir_operand_t *payload_ptr = int_operand(0);
    int64_t payload_type_hash = 0;

    // maybe null
    type_t payload_type = tagged_new->element->type;
    if (payload_type.kind != TYPE_VOID) {
        assert(tagged_new->arg);
        lir_operand_t *payload_operand = linear_expr(m, *tagged_new->arg, NULL);
        if (payload_type.storage_kind == STORAGE_KIND_IND) {
            payload_ptr = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
            OP_PUSH(lir_op_move(payload_ptr, payload_operand));
        } else {
            payload_ptr = lea_operand_pointer(m, payload_operand);
        }

        payload_type_hash = type_hash_use(payload_type);
    }

    if (!target) {
        target = temp_var_operand_with_alloc(m, expr.type);
    }

    lir_operand_t *out_ptr = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
    lir_operand_t *out_src = target;
    if (target->assert_type == LIR_OPERAND_INDIRECT_ADDR || target->assert_type == LIR_OPERAND_SYMBOL_VAR) {
        out_src = lea_operand_pointer(m, target);
    }
    OP_PUSH(lir_op_move(out_ptr, out_src));
    push_rt_call(m, RT_CALL_TAGGED_UNION_CASTING, NULL, 4, out_ptr, int_operand(tag_hash),
                 int_operand(payload_type_hash), payload_ptr);

    return target;
}

static lir_operand_t *linear_new_expr(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    LINEAR_ASSERTF(!m->is_x, "new is not supported in .x, use the new of an allocator");
    // 调用 runtime_malloc 进行内存申请，并将申请的结果返回，其中返回的类型是一个 pointer 结构
    if (!target) {
        target = temp_var_operand(m, expr.type); // 必定是一个指针类型
    }

    ast_new_expr_t *new_expr = expr.value;

    if (new_expr->type.kind == TYPE_FN) {
        // new T(f) of a fn type: the heap {entry, captures}, a call passes the captures as the env
        push_rt_call(m, RT_CALL_GC_MALLOC, target, 1, int_operand(type_hash_use(new_expr->box_type)));
        type_t ptr = type_kind_new(TYPE_ANYPTR);
        type_t fn = new_expr->default_expr->type;
        lir_operand_t *src = linear_expr(m, *new_expr->default_expr, NULL);
        lir_operand_t *entry = temp_var_operand(m, ptr);
        if (fn.fn->env) {
            OP_PUSH(lir_op_lea(entry, symbol_label_operand(m, fn.fn->env->ident)));
            lir_operand_t *dst = lea_operand_pointer(m, indirect_addr_operand(m, fn, target, POINTER_SIZE));
            linear_store(m, fn, dst, src);
        } else {
            OP_PUSH(lir_op_move(entry, indirect_addr_operand(m, ptr, src, 0)));
        }
        OP_PUSH(lir_op_move(indirect_addr_operand(m, ptr, target, 0), entry));
        return target;
    }

    uint64_t rtype_hash = type_hash_use(new_expr->type);
    push_rt_call(m, RT_CALL_GC_MALLOC, target, 1, int_operand(rtype_hash));

    if (new_expr->type.kind == TYPE_STRUCT) {
        // 默认值处理
        type_struct_t *type_struct = new_expr->type.struct_;
        table_t *exists = table_new();
        for (int i = 0; i < new_expr->properties->length; ++i) {
            struct_property_t *p = ct_list_value(new_expr->properties, i);

            table_set(exists, p->name, p);
            // struct 的 key.key 是不允许使用表达式的, 计算偏移，进行 move
            uint64_t offset = type_struct_offset(type_struct, p->name);

            assertf(p->right, "struct new property_expr value empty");
            ast_expr_t *property_expr = p->right;

            lir_operand_t *dst = indirect_addr_operand(m, p->type, target, offset);
            if (p->type.storage_kind == STORAGE_KIND_IND) {
                // foo.bar = person {}
                dst = lea_operand_pointer(m, dst);
            }

            lir_operand_t *src = linear_expr(m, *property_expr, NULL);
            linear_store(m, p->type, dst, src);
        }
        linear_struct_fill_default(m, new_expr->type, target, exists);
    } else {
        if (new_expr->default_expr) {
            lir_operand_t *src = linear_expr(m, *new_expr->default_expr, NULL);
            lir_operand_t *dst;
            if (new_expr->type.storage_kind == STORAGE_KIND_IND) {
                // handle arr
                dst = target;
            } else {
                // indirect ptr operand
                dst = indirect_addr_operand(m, new_expr->type, target, 0);
            }

            linear_store(m, new_expr->type, dst, src);
        }
    }


    return target;
}

static lir_operand_t *linear_default_expr(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    if (!target) {
        target = temp_var_operand_with_alloc(m, expr.type);
    }

    ast_macro_default_expr_t *macro_default_expr = expr.value;
    return linear_default_operand(m, macro_default_expr->target_type, target);
}

static lir_operand_t *linear_sizeof_expr(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_macro_sizeof_expr_t *ast = expr.value;

    if (!target) {
        target = temp_var_operand_with_alloc(m, expr.type);
    }

    uint64_t size = ast->target_type.storage_size;

    OP_PUSH(lir_op_move(target, int_operand(size)));
    return target;
}

static lir_operand_t *linear_offsetof_expr(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_macro_offsetof_expr_t *ast = expr.value;
    uint64_t offset = type_struct_offset(ast->target_type.struct_, ast->field);
    return linear_super_move(m, expr.type, target, int_operand(offset));
}

static lir_operand_t *linear_macro_async(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    assert(target == NULL);
    ast_macro_async_t *async_expr = expr.value;

    lir_operand_t *flag_operand = linear_expr(m, *async_expr->flag_expr, NULL);

    lir_operand_t *entry = global_fn_symbol(m, async_expr->origin_call->left);
    assert(entry);
    lir_operand_t *addr = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
    OP_PUSH(lir_op_lea(addr, entry));
    push_rt_call(m, RT_CALL_COROUTINE_ASYNC2, NULL, 2, addr, flag_operand);
    return NULL;
}

static lir_operand_t *linear_reflect_hash_expr(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_macro_sizeof_expr_t *ast = expr.value;

    if (!target) {
        target = temp_var_operand_with_alloc(m, expr.type);
    }

    OP_PUSH(lir_op_move(target, int_operand(type_hash_use(ast->target_type))));
    return target;
}

static lir_operand_t *linear_is_expr(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_is_expr_t *is_expr = expr.value;
    assert(is_expr->src->type.kind == TYPE_UNION ||
        is_expr->src->type.kind == TYPE_PTR ||
        is_expr->src->type.kind == TYPE_TAGGED_UNION ||
        is_expr->src->type.kind == TYPE_INTERFACE ||
        is_expr->src->type.kind == TYPE_ANY);

    if (!target) {
        target = temp_var_operand_with_alloc(m, expr.type);
    }

    is_source_t *source = m->current_closure->is_source;
    lir_operand_t *src_operand = linear_expr(m, *is_expr->src, source && source->is_expr == is_expr ? source->value : NULL);

    if (is_expr->src->type.kind == TYPE_PTR) {
        // is target 只能只能判断是否为 null
        LINEAR_ASSERTF(is_expr->target_type.kind == TYPE_NULL,
                       "%s is only support null, example: %s is null", type_format(is_expr->src->type),
                       type_format(is_expr->src->type));

        OP_PUSH(lir_op_new(LIR_OPCODE_SEE, src_operand, int_operand(0), target));
        return target;
    }

    if (is_expr->src->type.kind == TYPE_TAGGED_UNION) {
        assert(is_expr->union_tag);
        ast_tagged_union_t *tagged_union = is_expr->union_tag->value;
        lir_operand_t *expected_hash = int_operand(hash_string(tagged_union->tagged_name));
        lir_operand_t *actual_hash = indirect_addr_operand(m, type_kind_new(TYPE_INT64), src_operand, 0);
        OP_PUSH(lir_op_new(LIR_OPCODE_SEE, expected_hash, actual_hash, target));
        return target;
    }

    uint64_t target_rtype_hash = type_hash(is_expr->target_type);
    if (is_expr->src->type.kind == TYPE_INTERFACE) {
        // the hash of the rtype behind the vtable, as interface_is reads it, in place of the call
        lir_operand_t *interface_ptr = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
        OP_PUSH(lir_op_move(interface_ptr, src_operand));
        lir_operand_t *vtable = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
        OP_PUSH(lir_op_move(vtable, indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), interface_ptr,
                                                          offsetof(n_interface_t, vtable))));
        lir_operand_t *rtype = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
        OP_PUSH(lir_op_move(rtype, indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), vtable,
                                                         offsetof(n_vtable_t, rtype))));
        lir_operand_t *actual_hash =
                indirect_addr_operand(m, type_kind_new(TYPE_INT64), rtype, offsetof(rtype_t, hash));
        OP_PUSH(lir_op_new(LIR_OPCODE_SEE, int_operand(target_rtype_hash), actual_hash, target));
    } else if (is_expr->src->type.kind == TYPE_ANY) {
        lir_operand_t *any_ptr = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
        OP_PUSH(lir_op_move(any_ptr, src_operand));
        push_rt_call(m, RT_CALL_ANY_IS, target, 2, any_ptr, int_operand(target_rtype_hash));
    } else {
        lir_operand_t *union_ptr = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
        OP_PUSH(lir_op_move(union_ptr, src_operand));
        push_rt_call(m, RT_CALL_UNION_IS, target, 2, union_ptr, int_operand(target_rtype_hash));
    }

    return target;
}

/**
 * the vtable of a type as an interface: the rtype, then the method addresses in the order the
 * interface declares them. it is a global symbol whose addresses the linker fills in, so every
 * interface value can keep pointing at it. like a string literal, conversions with the same content
 * share one per module, see closure_symbols_merge.
 */
static char *linear_interface_vtable(module_t *m, ast_typedef_stmt_t *typedef_stmt, char *type_ident,
                                     uint64_t rtype_hash, type_interface_t *interface_type, char *impl_args_hash) {
    struct sc_map_sv methods = typedef_stmt->method_table; // a lookup writes to the map, other closures read it too
    slice_t *fn_idents = slice_new();
    char *key = str_connect("v:", itoa(rtype_hash));
    for (int i = 0; i < interface_type->elements->length; ++i) {
        type_t *temp = ct_list_value(interface_type->elements, i);
        assert(temp->kind == TYPE_FN);
        type_fn_t *interface_fn_type = temp->fn;
        assert(interface_fn_type->fn_name);

        // 按照 union type 中的定义顺序写入
        char *fn_ident = str_connect_by(type_ident, interface_fn_type->fn_name, IMPL_CONNECT_IDENT);

        ast_fndef_t *ast_fndef = sc_map_get_sv(&methods, fn_ident);
        assert(ast_fndef);
        if (ast_fndef->is_generics) {
            assert(impl_args_hash);
            fn_ident = str_connect_by(ast_fndef->symbol_name, impl_args_hash, GEN_REWRITE_SEPARATOR);
            ast_fndef = symbol_table_get(fn_ident)->ast_value;
        }
        symbol_t *fn_symbol = symbol_table_get(fn_ident);
        assert(fn_symbol);

        if (ast_fndef->receiver_wrapper_ident) {
            symbol_t *wrapper_fn_symbol = symbol_table_get(ast_fndef->receiver_wrapper_ident);
            assert(wrapper_fn_symbol);

            ast_fndef = wrapper_fn_symbol->ast_value;
            fn_ident = ast_fndef->symbol_name;
        }

        // string self is string, self is ptr,not need receiver_wrapper
        // assert(ast_fndef->self_kind != PARAM_SELF_T);

        if (ast_fndef->linkid) {
            fn_ident = ast_fndef->linkid;
        }

        slice_push(fn_idents, fn_ident);
        key = str_connect_by(key, fn_ident, ",");
    }

    asm_global_symbol_t *vtable = table_get(m->current_closure->const_table, key);
    if (vtable) {
        return vtable->name;
    }

    vtable = closure_symbol_new(m->current_closure, key, true);
    vtable->size = sizeof(n_vtable_t) + fn_idents->count * POINTER_SIZE;
    vtable->alignment = POINTER_SIZE;
    vtable->value = mallocz(vtable->size);
    vtable->relocs = slice_new();

    asm_global_reloc_t *rtype_reloc = NEW(asm_global_reloc_t);
    rtype_reloc->offset = offsetof(n_vtable_t, rtype);
    rtype_reloc->name = SYMBOL_RTYPE_DATA;
    rtype_reloc->addend = ct_rtype_index(rtype_hash);
    ct_rtype_use(rtype_hash);
    slice_push(vtable->relocs, rtype_reloc);

    for (int i = 0; i < fn_idents->count; ++i) {
        asm_global_reloc_t *fn_reloc = NEW(asm_global_reloc_t);
        fn_reloc->offset = offsetof(n_vtable_t, methods) + i * POINTER_SIZE;
        fn_reloc->name = fn_idents->take[i];
        fn_reloc->is_fn = true;
        slice_push(vtable->relocs, fn_reloc);
    }

    return vtable->name;
}

/**
 * @param m
 * @param expr
 * @return
 */
static lir_operand_t *linear_as_expr(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_as_expr_t *as_expr = expr.value;
    char *catch_label = linear_take_catch_panic(m);
    lir_operand_t *src_operand = linear_expr(m, as_expr->src, NULL);

    // 如果 src 和 dst 类型一致，则不需要做任何的处理
    if (type_compare(as_expr->src.type, as_expr->target_type)) {
        return linear_super_move(m, expr.type, target, src_operand);
    }

    lir_operand_t *dst = target;
    if (!target) {
        if (expr.type.kind != TYPE_UNION) {
            target = temp_var_operand_with_alloc(m, expr.type);
        }
    }

    uint64_t src_rtype_hash = type_hash(as_expr->src.type);
    uint64_t target_size = as_expr->target_type.storage_size;
    uint64_t src_size = as_expr->src.type.storage_size;

    // 数值类型转换
    if (is_integer(as_expr->target_type.kind) &&
        as_expr->src.type.kind == TYPE_BOOL) {
        OP_PUSH(lir_op_uext(target, src_operand));
        return target;
    } else if (is_integer(as_expr->target_type.kind) &&
               is_integer(as_expr->src.type.kind)) {
        if (target_size > src_size) {
            if (is_unsigned(as_expr->src.type.kind)) {
                OP_PUSH(lir_op_uext(target, src_operand));
            } else {
                OP_PUSH(lir_op_sext(target, src_operand));
            }
        } else if (target_size < src_size) {
            OP_PUSH(lir_op_trunc(target, src_operand));
        } else if (!lir_same_extension(as_expr->src.type.kind, as_expr->target_type.kind)) {
            OP_PUSH(is_unsigned(as_expr->target_type.kind) ? lir_op_uext(target, src_operand)
                                                           : lir_op_sext(target, src_operand));
        } else {
            OP_PUSH(lir_op_move(target, src_operand));
        }

        return target;
    } else if (is_float(as_expr->target_type.kind) && is_float(as_expr->src.type.kind)) {
        if (target_size > src_size) {
            OP_PUSH(lir_op_new(LIR_OPCODE_FEXT, src_operand, NULL, target));
        } else if (target_size < src_size) {
            OP_PUSH(lir_op_new(LIR_OPCODE_FTRUNC, src_operand, NULL, target));
        } else {
            OP_PUSH(lir_op_move(target, src_operand));
        }
        return target;
    } else if (is_float(as_expr->target_type.kind) && is_unsigned(as_expr->src.type.kind)) {
        OP_PUSH(lir_op_new(LIR_OPCODE_UITOF, src_operand, NULL, target));
        return target;
    } else if (is_float(as_expr->target_type.kind) && is_integer(as_expr->src.type.kind)) {
        OP_PUSH(lir_op_new(LIR_OPCODE_SITOF, src_operand, NULL, target));
        return target;
    } else if (is_unsigned(as_expr->target_type.kind) && is_float(as_expr->src.type.kind)) {
        OP_PUSH(lir_op_new(LIR_OPCODE_FTOUI, src_operand, NULL, target));
        return target;
    } else if (is_signed(as_expr->target_type.kind) && is_float(as_expr->src.type.kind)) {
        OP_PUSH(lir_op_new(LIR_OPCODE_FTOSI, src_operand, NULL, target));
        return target;
    }

    // single type to any type
    if (as_expr->target_type.kind == TYPE_ANY) {
        // union -> any: 直接调用 runtime 处理
        if (as_expr->src.type.kind == TYPE_UNION) {
            if (!target) {
                target = temp_var_operand_with_alloc(m, expr.type);
            }

            lir_operand_t *out_ptr = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
            lir_operand_t *out_src = target;
            if (target->assert_type == LIR_OPERAND_INDIRECT_ADDR || target->assert_type == LIR_OPERAND_SYMBOL_VAR) {
                out_src = lea_operand_pointer(m, target);
            }
            OP_PUSH(lir_op_move(out_ptr, out_src));

            lir_operand_t *union_ptr = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
            OP_PUSH(lir_op_move(union_ptr, src_operand));

            // in .x the any keeps the address of a struct in the union, as a & does
            if (m->is_x) {
                linear_stack_pin(m, src_operand);
            }
            push_rt_call(m, m->is_x ? RT_CALL_UNION_TO_ANY_X : RT_CALL_UNION_TO_ANY, NULL, 2, out_ptr, union_ptr);

            return target;
        }

        lir_operand_t *any_value;
        if (as_expr->src.type.storage_kind == STORAGE_KIND_IND) {
            // in .x any_casting_x keeps the address instead of a copy, as a & does
            if (m->is_x) {
                linear_stack_pin(m, src_operand);
            }
            any_value = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
            OP_PUSH(lir_op_move(any_value, src_operand)); // mov pointer
        } else {
            any_value = lea_operand_pointer(m, src_operand);
        }

        if (!target) {
            target = temp_var_operand_with_alloc(m, expr.type);
        }

        lir_operand_t *out_ptr = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
        lir_operand_t *out_src = target;
        if (target->assert_type == LIR_OPERAND_INDIRECT_ADDR || target->assert_type == LIR_OPERAND_SYMBOL_VAR) {
            out_src = lea_operand_pointer(m, target);
        }
        OP_PUSH(lir_op_move(out_ptr, out_src));
        push_rt_call(m, m->is_x ? RT_CALL_ANY_CASTING_X : RT_CALL_ANY_CASTING, NULL, 3, out_ptr,
                     int_operand(type_hash_use(as_expr->src.type)), any_value);

        return target;
    }

    // single type to union type
    if (as_expr->target_type.kind == TYPE_UNION) {
        assert(as_expr->src.type.kind != TYPE_UNION && as_expr->src.type.kind != TYPE_ANY); // in infer casting
        lir_operand_t *union_value;
        if (as_expr->src.type.storage_kind == STORAGE_KIND_IND) {
            union_value = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
            OP_PUSH(lir_op_move(union_value, src_operand)); // mov pointer
        } else {
            union_value = lea_operand_pointer(m, src_operand);
        }

        if (!target) {
            target = temp_var_operand_with_alloc(m, expr.type);
        }

        lir_operand_t *out_ptr = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
        lir_operand_t *out_src = target;
        if (target->assert_type == LIR_OPERAND_INDIRECT_ADDR || target->assert_type == LIR_OPERAND_SYMBOL_VAR) {
            out_src = lea_operand_pointer(m, target);
        }
        OP_PUSH(lir_op_move(out_ptr, out_src));
        push_rt_call(m, RT_CALL_UNION_CASTING, NULL, 3, out_ptr, int_operand(type_hash_use(as_expr->src.type)), union_value);

        return target;
    }

    // any assert
    if (as_expr->src.type.kind == TYPE_ANY) {
        assert(as_expr->target_type.kind != TYPE_ANY);
        if (as_expr->target_type.storage_kind != STORAGE_KIND_IND) {
            // target 可能总是未 def 导致下面的取值异常, 所以最好使用临时值 assert，然后 mov 到 target
            lir_operand_t *temp = temp_var_operand(m, as_expr->target_type);
            OP_PUSH(lir_op_nop_def(temp));
            lir_operand_t *output_ref = lea_operand_pointer(m, temp);
            uint64_t target_rtype_hash = type_hash_use(as_expr->target_type);
            lir_operand_t *any_ptr = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
            OP_PUSH(lir_op_move(any_ptr, src_operand));
            lir_operand_t *ok = temp_var_operand(m, type_kind_new(TYPE_BOOL));
            push_rt_call(m, RT_CALL_ANY_ASSERT, ok, 4, any_ptr, int_operand(target_rtype_hash), output_ref,
                         bool_operand(catch_label != NULL));
            linear_check_panic(m, catch_label, ok, bool_operand(false));
            OP_PUSH(lir_op_move(target, temp));
            return target;
        } else {
            // VAR target's value is the write address: pass it by value, lea only for I_ADDR/SYMBOL_VAR
            lir_operand_t *output_ref = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
            lir_operand_t *out_src = target;
            if (target->assert_type == LIR_OPERAND_INDIRECT_ADDR ||
                target->assert_type == LIR_OPERAND_SYMBOL_VAR) {
                out_src = lea_operand_pointer(m, target);
            }
            OP_PUSH(lir_op_move(output_ref, out_src));
            uint64_t target_rtype_hash = type_hash_use(as_expr->target_type);
            lir_operand_t *any_ptr = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
            OP_PUSH(lir_op_move(any_ptr, src_operand));
            lir_operand_t *ok = temp_var_operand(m, type_kind_new(TYPE_BOOL));
            push_rt_call(m, RT_CALL_ANY_ASSERT, ok, 4, any_ptr, int_operand(target_rtype_hash), output_ref,
                         bool_operand(catch_label != NULL));
            linear_check_panic(m, catch_label, ok, bool_operand(false));
            return target;
        }
    }

    // union assert
    if (as_expr->src.type.kind == TYPE_UNION) {
        assert(as_expr->target_type.kind != TYPE_UNION);
        if (as_expr->target_type.storage_kind != STORAGE_KIND_IND) {
            // target 可能总是未 def 导致下面的取值异常, 所以最好使用临时值 assert，然后 mov 到 target
            lir_operand_t *temp = temp_var_operand(m, as_expr->target_type);
            OP_PUSH(lir_op_nop_def(temp));
            lir_operand_t *output_ref = lea_operand_pointer(m, temp);
            uint64_t target_rtype_hash = type_hash_use(as_expr->target_type);
            lir_operand_t *union_ptr = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
            OP_PUSH(lir_op_move(union_ptr, src_operand));
            lir_operand_t *ok = temp_var_operand(m, type_kind_new(TYPE_BOOL));
            push_rt_call(m, RT_CALL_UNION_ASSERT, ok, 4, union_ptr, int_operand(target_rtype_hash), output_ref,
                         bool_operand(catch_label != NULL));
            linear_check_panic(m, catch_label, ok, bool_operand(false));
            OP_PUSH(lir_op_move(target, temp));
            return target;
        } else {
            // VAR target's value is the write address: pass it by value, lea only for I_ADDR/SYMBOL_VAR
            lir_operand_t *output_ref = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
            lir_operand_t *out_src = target;
            if (target->assert_type == LIR_OPERAND_INDIRECT_ADDR || target->assert_type == LIR_OPERAND_SYMBOL_VAR) {
                out_src = lea_operand_pointer(m, target);
            }
            OP_PUSH(lir_op_move(output_ref, out_src));
            uint64_t target_rtype_hash = type_hash_use(as_expr->target_type);
            lir_operand_t *union_ptr = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
            OP_PUSH(lir_op_move(union_ptr, src_operand));
            lir_operand_t *ok = temp_var_operand(m, type_kind_new(TYPE_BOOL));
            push_rt_call(m, RT_CALL_UNION_ASSERT, ok, 4, union_ptr, int_operand(target_rtype_hash), output_ref,
                         bool_operand(catch_label != NULL));
            linear_check_panic(m, catch_label, ok, bool_operand(false));
            return target;
        }
    }

    if (as_expr->src.type.kind == TYPE_TAGGED_UNION) {
        lir_operand_t *payload = indirect_addr_operand(m, as_expr->target_type, src_operand, POINTER_SIZE);
        if (as_expr->target_type.storage_kind == STORAGE_KIND_IND) {
            payload = lea_operand_pointer(m, payload);
        }
        return linear_super_move(m, as_expr->target_type, target, payload);
    }

    // interface as
    if (as_expr->src.type.kind == TYPE_INTERFACE) {
        assert(as_expr->target_type.kind != TYPE_INTERFACE);

        lir_operand_t *output_ref;
        if (as_expr->target_type.storage_kind != STORAGE_KIND_IND) {
            // nop_def marks the variable as written by the runtime
            OP_PUSH(lir_op_nop_def(target));
            output_ref = lea_operand_pointer(m, target);
        } else {
            // VAR target's value is the write address: pass it by value, lea only for I_ADDR/SYMBOL_VAR
            output_ref = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
            lir_operand_t *out_src = target;
            if (target->assert_type == LIR_OPERAND_INDIRECT_ADDR || target->assert_type == LIR_OPERAND_SYMBOL_VAR) {
                out_src = lea_operand_pointer(m, target);
            }
            OP_PUSH(lir_op_move(output_ref, out_src));
        }

        uint64_t target_rtype_hash = type_hash_use(as_expr->target_type);
        lir_operand_t *interface_ptr = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
        OP_PUSH(lir_op_move(interface_ptr, src_operand));
        lir_operand_t *ok = temp_var_operand(m, type_kind_new(TYPE_BOOL));
        push_rt_call(m, RT_CALL_INTERFACE_ASSERT, ok, 4, interface_ptr, int_operand(target_rtype_hash), output_ref,
                     bool_operand(catch_label != NULL));
        linear_check_panic(m, catch_label, ok, bool_operand(false));
        return target;
    }

    if (as_expr->target_type.kind == TYPE_INTERFACE) {
        type_interface_t *interface_type = as_expr->target_type.interface;
        lir_operand_t *out_ptr = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
        lir_operand_t *out_src = target;
        if (target->assert_type == LIR_OPERAND_INDIRECT_ADDR || target->assert_type == LIR_OPERAND_SYMBOL_VAR) {
            out_src = lea_operand_pointer(m, target);
        }
        OP_PUSH(lir_op_move(out_ptr, out_src));

        type_t src_type = as_expr->src.type;
        if (src_type.ident_kind != TYPE_IDENT_DEF && (src_type.kind == TYPE_REF || src_type.kind == TYPE_PTR)) {
            src_type = src_type.ptr->value_type;
        }

        assert(src_type.ident_kind == TYPE_IDENT_DEF);

        // find ident
        symbol_t *s = symbol_table_get(src_type.ident);
        assert(s && s->type == SYMBOL_TYPE);
        ast_typedef_stmt_t *typedef_stmt = s->ast_value;
        assert(!typedef_stmt->is_interface);

        // an interface with no methods still needs the rtype, so every conversion has a vtable
        lir_symbol_var_t *vtable_symbol = NEW(lir_symbol_var_t);
        vtable_symbol->ident = linear_interface_vtable(m, typedef_stmt, src_type.ident, src_rtype_hash,
                                                       interface_type, as_expr->impl_args_hash);
        vtable_symbol->t = type_kind_new(TYPE_ANYPTR);
        lir_operand_t *vtable_ref = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
        OP_PUSH(lir_op_lea(vtable_ref, operand_new(LIR_OPERAND_SYMBOL_VAR, vtable_symbol)));

        if (m->is_x) {
            // the pointer .x converts is the value of the interface as it is: two stores, where the runtime call
            // would copy it from memory
            OP_PUSH(lir_op_move(indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), out_ptr,
                                                      offsetof(n_interface_t, value)),
                                src_operand));
            OP_PUSH(lir_op_move(indirect_addr_operand(m, type_kind_new(TYPE_ANYPTR), out_ptr,
                                                      offsetof(n_interface_t, vtable)),
                                vtable_ref));
            return target;
        }

        // infer lets .x convert only a pointer, so the value is boxed in .n only
        lir_operand_t *interface_value;
        if (as_expr->src.type.storage_kind == STORAGE_KIND_IND) {
            interface_value = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
            OP_PUSH(lir_op_move(interface_value, src_operand));
        } else {
            interface_value = lea_operand_pointer(m, src_operand);
        }

        push_rt_call(m, RT_CALL_INTERFACE_CASTING, NULL, 3, out_ptr, vtable_ref, interface_value);
        return target;
    }

    // nullable pointer assert
    if (as_expr->src.type.kind == TYPE_PTR) {
        // ptr<T> as anyptr
        if (as_expr->target_type.kind == TYPE_ANYPTR) {
            OP_PUSH(lir_op_move(target, src_operand));
            return target;
        }

        // ptr<T> as ref<T>
        assert(as_expr->target_type.kind == TYPE_REF);
        push_rt_call(m, RT_CALL_PTR_ASSERT, target, 2, src_operand, bool_operand(catch_label != NULL));
        linear_check_panic(m, catch_label, target, int_operand(0));
        return target;
    }

    // string -> list u8
    if (as_expr->src.type.kind == TYPE_STRING && is_vec_u8(as_expr->target_type)) {
        // a copy in gc managed storage, which x mode does not have
        LINEAR_ASSERTF(!m->is_x, "string as vec<u8> is not supported in .x, copy it into a vec<u8>.alloc");
        // OP_PUSH(lir_op_move(target, src_operand));
        lir_operand_t *out_ptr = linear_lea_builtin_value_struct(m, target);
        src_operand = linear_lea_builtin_value_struct(m, src_operand);
        push_rt_call(m, RT_CALL_STRING_TO_VEC, NULL, 2, out_ptr, src_operand);
        return target;
    }

    // list u8 -> string
    if (is_vec_u8(as_expr->src.type) && as_expr->target_type.kind == TYPE_STRING) {
        // a copy in gc managed storage, which x mode does not have
        LINEAR_ASSERTF(!m->is_x, "vec<u8> as string is not supported in .x, use string.alloc with an allocator");
        //        OP_PUSH(lir_op_move(target, src_operand));
        lir_operand_t *out_ptr = linear_lea_builtin_value_struct(m, target);
        src_operand = linear_lea_builtin_value_struct(m, src_operand);
        push_rt_call(m, RT_CALL_VEC_TO_STRING, NULL, 2, out_ptr, src_operand);
        return target;
    }

    if (as_expr->src.type.kind == TYPE_ENUM && is_integer(as_expr->target_type.kind)) {
        OP_PUSH(lir_op_move(target, src_operand));
        return target;
    }

    // anybody to anyptr
    if (as_expr->target_type.kind == TYPE_ANYPTR) {
        // 如果类型长度匹配直接进行 mov 即可, arr/struct 则直接 move point 即可
        if (as_expr->src.type.storage_kind == STORAGE_KIND_DIR && as_expr->src.type.storage_size < POINTER_SIZE) {
            push_rt_call(m, RT_CALL_ANYPTR_CASTING, target, 1, src_operand);
        } else {
            // the address of a stack struct or array, as a & gives it
            if (as_expr->src.type.storage_kind == STORAGE_KIND_IND) {
                linear_stack_pin(m, src_operand);
            }
            OP_PUSH(lir_op_move(target, src_operand));
        }
        return target;
    }

    // anyptr to anybody without float
    if (as_expr->src.type.kind == TYPE_ANYPTR) {
        assertf(as_expr->src.type.kind != TYPE_FLOAT64, "anyptr cannot casting to float");
        assertf(as_expr->src.type.kind != TYPE_FLOAT32, "anyptr cannot casting to float");

        if (as_expr->target_type.storage_kind == STORAGE_KIND_IND) {
            // the pointer is the address of the value, dst takes a copy of what is there
            lir_operand_t *value = temp_var_operand(m, as_expr->target_type);
            OP_PUSH(lir_op_move(value, src_operand));
            return linear_super_move(m, as_expr->target_type, dst, value);
        } else if (as_expr->target_type.storage_size < POINTER_SIZE) {
            push_rt_call(m, RT_CALL_CASTING_TO_ANYPTR, target, 1, src_operand);
        } else {
            OP_PUSH(lir_op_move(target, src_operand));
        }
        return target;
    }

    assertf(false, "not support as_expr type %s to type %s", type_kind_str[as_expr->src.type.kind],
            type_kind_str[as_expr->target_type.kind]);
    exit(1);
}

// Values of an integer subject that lead to one case, as the kind of the subject holds them.
typedef struct {
    int64_t lo;
    int64_t hi;
    int order; // among the conditions of the match
    lir_operand_t *handle; // the label of the case
} linear_match_range_t;

// Up to this many ranges are tested one after the other
#define MATCH_SEARCH_LEAF 4

// The value of a condition that is an integer literal, which enum members and constants are by now
static bool linear_match_const(ast_expr_t *cond, type_kind kind, int64_t *value) {
    bool neg = false;
    if (cond->assert_type == AST_EXPR_UNARY) {
        ast_unary_expr_t *unary_expr = cond->value;
        if (unary_expr->op != AST_OP_NEG) {
            return false;
        }
        neg = true;
        cond = &unary_expr->operand;
    }
    if (cond->assert_type != AST_EXPR_LITERAL) {
        return false;
    }
    ast_literal_t *literal = cond->value;
    if (!is_integer(literal->kind)) {
        return false;
    }
    char *end;
    uint64_t v = is_unsigned(literal->kind) ? strtoull(literal->value, &end, 0) : (uint64_t) strtoll(literal->value, &end, 0);
    if (*end != '\0') {
        return false;
    }
    return lir_fold_normalize(kind, (int64_t) (neg ? 0 - v : v), value);
}

static int linear_match_range_cmp(const void *a, const void *b, bool is_uint) {
    const linear_match_range_t *x = a, *y = b;
    if (x->lo != y->lo) {
        return (is_uint ? (uint64_t) x->lo < (uint64_t) y->lo : x->lo < y->lo) ? -1 : 1;
    }
    return x->order - y->order;
}

static int linear_match_range_cmp_int(const void *a, const void *b) {
    return linear_match_range_cmp(a, b, false);
}

static int linear_match_range_cmp_uint(const void *a, const void *b) {
    return linear_match_range_cmp(a, b, true);
}

/**
 * The values the cases of a match over an integer of kind list, in ascending order, with those next to each other that
 * lead to the same case as one range. Returns how many there are, 0 when a condition is not a constant.
 */
static int linear_match_ranges(ast_match_t *match_expr, type_kind kind, slice_t *handles, linear_match_range_t **ranges) {
    int count = 0;
    // the last case is where all other values go
    int tested = match_expr->cases->count - 1;
    for (int i = 0; i < tested; ++i) {
        count += ((ast_match_case_t *) match_expr->cases->take[i])->cond_list->length;
    }
    if (count == 0) {
        return 0;
    }

    linear_match_range_t *list = mallocz(count * sizeof(linear_match_range_t));
    int n = 0;
    for (int i = 0; i < tested; ++i) {
        ast_match_case_t *match_case = match_expr->cases->take[i];
        for (int j = 0; j < match_case->cond_list->length; ++j) {
            if (!linear_match_const(ct_list_value(match_case->cond_list, j), kind, &list[n].lo)) {
                free(list);
                return 0;
            }
            list[n].hi = list[n].lo;
            list[n].order = n;
            list[n].handle = handles->take[i];
            ++n;
        }
    }

    qsort(list, n, sizeof(linear_match_range_t), is_unsigned(kind) ? linear_match_range_cmp_uint : linear_match_range_cmp_int);
    int kept = 1;
    for (int i = 1; i < n; ++i) {
        linear_match_range_t *last = &list[kept - 1];
        if (list[i].lo == last->hi) {
            continue; // the case that comes first has the value
        }
        if (list[i].handle == last->handle && (uint64_t) list[i].lo == (uint64_t) last->hi + 1) {
            last->hi = list[i].hi;
            continue;
        }
        list[kept++] = list[i];
    }
    *ranges = list;
    return kept;
}

/**
 * Jumps to the case subject belongs to, and to miss when it belongs to none: a binary search, as Go does it, with a few
 * tests one after the other at its ends.
 */
static void linear_match_search(module_t *m, lir_operand_t *subject, type_kind kind, linear_match_range_t *ranges, int count,
                                lir_operand_t *miss) {
    bool is_uint = is_unsigned(kind);
    lir_opcode_t lt = is_uint ? LIR_OPCODE_BULT : LIR_OPCODE_BLT;
    lir_opcode_t le = is_uint ? LIR_OPCODE_BULE : LIR_OPCODE_BLE;
    if (count > MATCH_SEARCH_LEAF) {
        int half = count / 2;
        lir_op_t *upper = lir_op_label(lir_label_ident(m->current_closure, ".search.upper"), true);
        lir_operand_t *first = integer_operand(ranges[half].lo, kind);
        OP_PUSH(lir_op_new(is_uint ? LIR_OPCODE_BUGE : LIR_OPCODE_BGE, subject, first, upper->output));
        linear_match_search(m, subject, kind, ranges, half, miss);
        OP_PUSH(upper);
        linear_match_search(m, subject, kind, ranges + half, count - half, miss);
        return;
    }

    for (int i = 0; i < count; ++i) {
        linear_match_range_t *range = &ranges[i];
        if (range->lo == range->hi) {
            OP_PUSH(lir_op_new(LIR_OPCODE_BEE, subject, integer_operand(range->lo, kind), range->handle));
            continue;
        }
        // the ranges ascend: what is below this one is in none of those behind it
        OP_PUSH(lir_op_new(lt, subject, integer_operand(range->lo, kind), miss));
        OP_PUSH(lir_op_new(le, subject, integer_operand(range->hi, kind), range->handle));
    }
    OP_PUSH(lir_op_bal(miss));
}

static lir_operand_t *linear_match_expr(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_match_t *match_expr = expr.value;

    char *match_start_ident = lir_label_ident(m->current_closure, MATCH_IDENT);
    char *match_end_ident = str_connect(match_start_ident, LABEL_END_SUFFIX);

    OP_PUSH(lir_op_label(match_start_ident, true));


    bool has_ret = expr.type.kind != TYPE_VOID;

    table_set(m->current_closure->match_has_ret, match_start_ident, (void *) has_ret);
    if (has_ret && !target) {
        target = temp_var_operand_with_alloc(m, expr.type);
    }

    lir_op_t *match_end = lir_op_label(match_end_ident, true);

    stack_push(m->current_closure->ret_labels, match_end->output);
    stack_push(m->current_closure->ret_targets, target);


    lir_operand_t *subject_operand = NULL;
    if (match_expr->subject) {
        subject_operand = temp_var_operand_with_alloc(m, match_expr->subject->type);
        linear_expr(m, *match_expr->subject, subject_operand);
        assert(subject_operand);
    }

    // The tests of all cases come first, then what the cases do. A test that fails goes on to the next op.
    slice_t *handles = slice_new(); // lir_operand_t*, the label of each case
    SLICE_FOR(match_expr->cases) {
        char *handle_ident = lir_label_ident(m->current_closure, str_connect(match_start_ident, CASE_HANDLE));
        slice_push(handles, lir_op_label(handle_ident, true)->output);
    }
    lir_operand_t *last_handle = handles->count > 0 ? handles->take[handles->count - 1] : match_end->output;

    linear_match_range_t *ranges = NULL;
    int range_count = 0;
    if (match_expr->subject && handles->count > 1) {
        type_t subject_type = match_expr->subject->type;
        if (subject_type.kind == TYPE_ENUM) {
            subject_type = subject_type.enum_->element_type;
        }
        if (is_integer(subject_type.kind)) {
            range_count = linear_match_ranges(match_expr, subject_type.kind, handles, &ranges);
        }
        if (range_count > 0) {
            lir_operand_t *value = subject_operand;
            if (match_expr->subject->type.kind == TYPE_ENUM) {
                value = temp_var_operand_with_alloc(m, subject_type);
                OP_PUSH(lir_op_move(value, subject_operand));
            }
            linear_match_search(m, value, subject_type.kind, ranges, range_count, last_handle);
            free(ranges);
        }
    }

    SLICE_FOR(match_expr->cases) {
        ast_match_case_t *match_case = SLICE_VALUE(match_expr->cases);
        // 最后一条分支不需要进行 check, 直接进入 handle body
        if (range_count > 0 || match_case->is_default || _i == match_expr->cases->count - 1) {
            break;
        }

        for (int i = 0; i < match_case->cond_list->length; ++i) {
            // the default value of a struct field is one tree for all that use it, so the tree stays as it is
            ast_expr_t cond_expr = *(ast_expr_t *) ct_list_value(match_case->cond_list, i);

            if (match_expr->subject) {
                assert(subject_operand->assert_type == LIR_OPERAND_VAR);
                ast_expr_t *subject_new_expr = linear_temp_ident_expr(m, cond_expr.line, cond_expr.column,
                                                                      subject_operand, match_expr->subject->type);

                // 不太好改写, 毕竟一个是 a, 一个是 b, 但是也不算难改写。提取 ident 即可
                if (cond_expr.assert_type == AST_EXPR_IS) {
                    ast_is_expr_t *cond = NEW(ast_is_expr_t);
                    *cond = *(ast_is_expr_t *) cond_expr.value;
                    cond->src = subject_new_expr;
                    cond_expr.value = cond;
                    assert(cond_expr.type.kind == TYPE_BOOL);
                } else {
                    // eq expr
                    ast_binary_expr_t *binary_expr = NEW(ast_binary_expr_t);
                    binary_expr->op = AST_OP_EE; // ==
                    binary_expr->left = cond_expr;
                    binary_expr->right = *subject_new_expr;

                    cond_expr.assert_type = AST_EXPR_BINARY;
                    cond_expr.value = binary_expr;
                    cond_expr.type = type_kind_new(TYPE_BOOL);
                }
            }

            lir_operand_t *cond_target = linear_expr(m, cond_expr, NULL);
            OP_PUSH(lir_op_new(LIR_OPCODE_BEE, bool_operand(true), cond_target, handles->take[_i]));
        }
    }
    if (range_count == 0) {
        OP_PUSH(lir_op_bal(last_handle));
    }

    SLICE_FOR(match_expr->cases) {
        ast_match_case_t *match_case = SLICE_VALUE(match_expr->cases);
        lir_symbol_label_t *handle = ((lir_operand_t *) handles->take[_i])->value;
        OP_PUSH(lir_op_label(handle->ident, true));
        slice_t *body = match_case->handle_body;

        if (match_case->insert_auto_as && !linear_expr_repeatable(match_expr->subject)) {
            body = linear_bind_source(m, body, subject_operand, match_expr->subject->type);
        }

        linear_body(m, body);
        // 只要运行了 exec， 就直接结束 case 而不是继续执行。
        OP_PUSH(lir_op_bal(match_end->output));
    }

    match_end->line = m->current_line + 1;
    match_end->column = m->current_column;
    OP_PUSH(match_end);
    stack_pop(m->current_closure->ret_labels);
    stack_pop(m->current_closure->ret_targets);

    return target;
}

static lir_operand_t *linear_block_expr(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_block_expr_t *block_expr = expr.value;

    char *block_start_label = lir_label_ident(m->current_closure, BLOCK_IDENT);
    char *block_end_ident = str_connect(block_start_label, LABEL_END_SUFFIX);
    lir_op_t *block_end_label = lir_op_label(block_end_ident, true);


    if (!target) {
        target = temp_var_operand_with_alloc(m, expr.type);
    }

    OP_PUSH(lir_op_label(block_start_label, true));

    stack_push(m->current_closure->ret_labels, block_end_label->output);
    stack_push(m->current_closure->ret_targets, target);
    linear_body(m, block_expr->body);
    stack_pop(m->current_closure->ret_labels);
    stack_pop(m->current_closure->ret_targets);

    OP_PUSH(block_end_label);

    return target;
}

// The builtin errset a catch right after this expression gets for its panic, NULL when the
// expression hands none over.
static char *linear_panic_errset(ast_expr_t expr) {
    switch (expr.assert_type) {
        case AST_EXPR_VEC_ACCESS:
        case AST_EXPR_ARRAY_ACCESS:
        case AST_EXPR_TUPLE_ACCESS:
        case AST_EXPR_VEC_SLICE:
            return "INDEX_OUT_OF_RANGE";
        case AST_EXPR_MAP_ACCESS:
            return "KEY_NOT_FOUND";
        case AST_EXPR_AS:
            return "TYPE_ASSERT_FAILED";
        default:
            return NULL;
    }
}

static lir_operand_t *linear_catch_expr(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_catch_t *catch_expr = expr.value;
    // 编译 expr, 有异常应该直接就跳转到 catch 了。
    char *catch_start_label = lir_label_ident(m->current_closure, CATCH_IDENT);
    char *catch_end_ident = str_connect(catch_start_label, LABEL_END_SUFFIX);

    bool has_ret = expr.type.kind != TYPE_VOID;

    if (has_ret && !target) {
        target = temp_var_operand_with_alloc(m, expr.type);
    }

    // A catch over an errable<T,E> call branches on the errable that call returns. A catch over an
    // index, map access, slice or `as` takes the panic of that expression as a builtin errset. Nothing
    // else reaches a catch.
    ast_expr_t try_expr = catch_expr->try_expr;
    lir_operand_t *errable = NULL;
    char *panic_errset = linear_panic_errset(try_expr);
    if (try_expr.assert_type == AST_CALL && is_errable_type(((ast_call_t *) try_expr.value)->return_type)) {
        errable = linear_call_impl(m, try_expr, NULL, false);
        OP_PUSH(lir_op_new(LIR_OPCODE_BEE, int_operand(hash_string(ERRABLE_ERROR_TAG)),
                           indirect_addr_operand(m, type_kind_new(TYPE_UINT64), errable, 0), lir_label_operand(catch_start_label, true)));
        linear_super_move(m, expr.type, target, linear_errable_payload(m, errable, expr.type));
    } else if (panic_errset) {
        m->current_closure->catch_panic_label = catch_start_label;
        linear_expr(m, try_expr, target);
        m->current_closure->catch_panic_label = NULL;
    } else {
        linear_expr(m, try_expr, target);
    }

    // 跳过错误处理部分
    lir_op_t *catch_end_label = lir_op_label(catch_end_ident, true);
    OP_PUSH(lir_op_bal(catch_end_label->output));

    OP_PUSH(lir_op_label(catch_start_label, true));

    // catch 中总是会对 target 进行赋值，或者直接退出当前函数，所以不需要进行 default operand 处理
    if (has_ret && has_default_operand(m, expr.type)) {
        linear_default_operand(m, expr.type, target);
        has_ret = false; // 设置了默认值之后可以不进行 break check
    } else if (expr.type.storage_kind != STORAGE_KIND_IND) {
        // An IND value such as a tagged union is copied through target, so target must keep
        // pointing at its storage instead of being redefined here.
        OP_PUSH(lir_op_nop_def(target));
    }

    table_set(m->current_closure->match_has_ret, catch_start_label, (void *) has_ret);

    // 从 catch expr 中获取 err 然后为 err 赋值
    lir_operand_t *err_operand = linear_var_decl(m, &catch_expr->catch_err);

    if (errable) {
        linear_super_move(m, catch_expr->catch_err.type, err_operand,
                          linear_errable_payload(m, errable, catch_expr->catch_err.type));
    } else if (panic_errset) {
        ast_errset_stmt_t *errset = symbol_table_get(panic_errset)->ast_value;
        OP_PUSH(lir_op_move(err_operand, integer_operand(errset->id, TYPE_UINT32)));
    } else {
        OP_PUSH(lir_op_nop_def(err_operand)); // nothing reaches this catch
    }

    stack_push(m->current_closure->ret_labels, catch_end_label->output);
    stack_push(m->current_closure->ret_targets, target);

    linear_body(m, catch_expr->catch_body);

    stack_pop(m->current_closure->ret_labels);
    stack_pop(m->current_closure->ret_targets);

    OP_PUSH(catch_end_label);

    return target;
}

/**
 * @param c
 * @param literal
 * @param target  default is empty
 * @return
 */
static lir_operand_t *linear_literal(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_literal_t *literal = expr.value;
    if (literal->kind == TYPE_STRING) {
        lir_operand_t *imm_c_string_operand = string_operand(literal->value, literal->len);
        return linear_string(m, expr.type, imm_c_string_operand, literal->len, target);
    }

    if (literal->kind == TYPE_NULL) {
        lir_operand_t *src = int_operand(0);
        return linear_super_move(m, expr.type, target, src);
    }

    // 面对像 1.tostr() 这样的表达式的时候，需要创建一个堆分配的 target, expr.type 是 int/bool 等等类型
    if (!m->is_x && expr.type.in_heap && !target) {
        uint64_t rtype_hash = type_hash_use(expr.type);
        lir_operand_t *temp_operand = temp_var_operand(m, type_refof(expr.type));
        push_rt_call(m, RT_CALL_GC_MALLOC, temp_operand, 1, int_operand(rtype_hash));

        target = indirect_addr_operand(m, expr.type, temp_operand, 0);
    }

    if (literal->kind == TYPE_BOOL) {
        bool bool_value = false;
        if (strcmp(literal->value, "true") == 0) {
            bool_value = true;
        }

        lir_operand_t *src = bool_operand(bool_value);
        return linear_super_move(m, expr.type, target, src);
    }

    if (is_integer_or_anyptr(literal->kind)) {
        char *convert_endptr;
        union {
            uint64_t u;
            int64_t s;
        } i;

        type_kind literal_kind = literal->kind;
        if (literal_kind == TYPE_ANYPTR) {
            literal_kind = TYPE_UINT;
        }

        const bool is_uint = is_unsigned(literal_kind);

        if (is_uint) {
            i.u = strtoull(literal->value, &convert_endptr, 0);
        } else {
            i.s = strtoll(literal->value, &convert_endptr, 0);
        }
        if (*convert_endptr != '\0') {
            LINEAR_ASSERTF(false, "covert '%s' to number failed", literal->value)
        }

        lir_imm_t *imm_operand = NEW(lir_imm_t);
        imm_operand->kind = literal_kind;
        if (is_uint) {
            imm_operand->uint_value = i.u;
        } else {
            imm_operand->int_value = i.s;
        }
        lir_operand_t *src = operand_new(LIR_OPERAND_IMM, imm_operand);
        return linear_super_move(m, expr.type, target, src);
    }

    if (literal->kind == TYPE_FLOAT32) {
        lir_imm_t *imm_operand = NEW(lir_imm_t);
        imm_operand->kind = literal->kind;
        imm_operand->f32_value = (float) atof(literal->value);
        lir_operand_t *src = operand_new(LIR_OPERAND_IMM, imm_operand);
        return linear_super_move(m, expr.type, target, src);
    }

    if (literal->kind == TYPE_FLOAT64) {
        lir_imm_t *imm_operand = NEW(lir_imm_t);
        imm_operand->kind = literal->kind;
        imm_operand->f64_value = atof(literal->value);
        lir_operand_t *src = operand_new(LIR_OPERAND_IMM, imm_operand);
        return linear_super_move(m, expr.type, target, src);
    }

    assertf(0, "cannot linear literal, kind=%s", type_kind_str[literal->kind]);
    exit(1);
}

static lir_operand_t *linear_fn_value(module_t *m, ast_fndef_t *fn, lir_operand_t *target) {
    linear_naked_abi_check(m, fn);
    type_t ptr = type_kind_new(TYPE_ANYPTR);
    if (fn->is_async) {
        // The coroutine owns its entry beyond the lifetime of the launching frame.
        target = temp_var_operand(m, ptr);
        if (m->is_x) {
            push_rt_call(m, RT_CALL_MALLOC, target, 1, int_operand(fn->type.storage_size));
        } else {
            push_rt_call(m, RT_CALL_GC_MALLOC, target, 1, int_operand(type_hash_use(fn->type)));
        }
    } else if (!target) {
        target = temp_var_operand_with_alloc(m, fn->type);
    }
    if (!fn->type.fn->env || fn->is_async) {
        lir_operand_t *addr = temp_var_operand(m, ptr);
        OP_PUSH(lir_op_lea(addr, symbol_label_operand(m, fn->linkid ? fn->linkid : fn->symbol_name)));
        OP_PUSH(lir_op_move(indirect_addr_operand(m, ptr, target, 0), addr));
    }
    for (int i = 0; i < fn->captures->length; ++i) {
        ast_capture_t *capture = ct_list_value(fn->captures, i);
        struct_property_t *field = ct_list_value(fn->type.fn->env->properties, i + fn->is_async);
        lir_operand_t *src = linear_expr(m, *capture->source, NULL);
        type_t t = field->type;
        if (capture->shared && capture->source->type.storage_kind != STORAGE_KIND_IND) {
            assert(src->assert_type == LIR_OPERAND_INDIRECT_ADDR);
            src = ((lir_indirect_addr_t *) src->value)->base;
        }
        lir_operand_t *dst = indirect_addr_operand(m, t, target, capture->offset);
        if (t.storage_kind == STORAGE_KIND_IND) dst = lea_operand_pointer(m, dst);
        // an async closure is on the heap, its captures go through the write barrier
        if (fn->is_async) {
            linear_store(m, t, dst, src);
        } else {
            linear_super_move(m, t, dst, src);
        }
    }
    return target;
}

static lir_operand_t *linear_fn_decl(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    return linear_fn_value(m, expr.value, target);
}

static void linear_throw(module_t *m, ast_throw_stmt_t *stmt) {
    lir_operand_t *value = linear_expr(m, stmt->error, NULL);
    // the trace of an .n error starts where it is thrown
    if (!m->current_closure->fndef->is_x) {
        linear_rt_call_at(m, RT_CALL_CO_THROW_ERROR, NULL);
    }
    linear_return_error(m, stmt->error.type, value);
}

static void linear_stmt(module_t *m, ast_stmt_t *stmt) {
    SET_LINE_COLUMN(stmt);

    switch (stmt->assert_type) {
        case AST_STMT_EXPR_FAKE: {
            return linear_expr_fake(m, stmt->value);
        }
        case AST_STMT_SELECT: {
            return linear_select(m, stmt->value);
        }
        case AST_STMT_VARDEF: {
            return linear_vardef(m, stmt->value);
        }
        case AST_STMT_GLOBAL_ASSIGN:
        case AST_STMT_ASSIGN: {
            return linear_assign(m, stmt->value);
        }
        case AST_STMT_VAR_TUPLE_DESTR: {
            return linear_var_tuple_def_stmt(m, stmt->value);
        }
        case AST_STMT_IF: {
            return linear_if(m, stmt->value);
        }
        case AST_STMT_FOR_ITERATOR: {
            ast_for_iterator_stmt_t *for_iter = stmt->value;
            return for_iter->is_range ? linear_for_range(m, for_iter) : linear_for_iterator(m, for_iter);
        }
        case AST_STMT_FOR_COND: {
            return linear_for_cond(m, stmt->value);
        }
        case AST_STMT_BREAK: {
            return linear_break(m);
        }
        case AST_STMT_CONTINUE: {
            return linear_continue(m);
        }
        case AST_STMT_RET: {
            return linear_ret(m, stmt->value);
        }
        case AST_STMT_FOR_TRADITION: {
            return linear_for_tradition(m, stmt->value);
        }
        case AST_FNDEF: {
            linear_fn_decl(m,
                           (ast_expr_t){
                               .line = stmt->line,
                               .assert_type = stmt->assert_type,
                               .value = stmt->value,
                               .target_type = NULL
                           },
                           NULL);
            return;
        }
        case AST_CALL: {
            ast_call_t *call = stmt->value;
            // stmt 中都 call 都是没有返回值的
            linear_call(m,
                        (ast_expr_t){
                            .line = stmt->line,
                            .column = stmt->column,
                            .assert_type = AST_CALL,
                            .type = call->return_type,
                            .target_type = call->return_type,
                            .value = call,
                        },
                        NULL);
            return;
        }
        case AST_CATCH: {
            ast_catch_t *catch = stmt->value;
            linear_catch_expr(m,
                              (ast_expr_t){
                                  .line = stmt->line,
                                  .column = stmt->column,
                                  .assert_type = AST_CATCH,
                                  .type = catch->try_expr.type,
                                  .target_type = catch->try_expr.type,
                                  .value = catch,
                              },
                              NULL);
            return;
        }
        case AST_STMT_RETURN: {
            return linear_return(m, stmt->value);
        }
        case AST_STMT_DEFER: {
            linear_defer_register(m, stmt->value);
            return;
        }
        case AST_STMT_THROW: {
            return linear_throw(m, stmt->value);
        }
        case AST_STMT_TYPEDEF: {
            return;
        }
        default: {
            //            assertf(false, "unknown stmt type=%d", stmt->assert_type);
            // like constdef stmt, just skip it
            return;
        }
    }
}

/**
 * Ternary conditional expression: condition ? consequent : alternate
 * With short-circuit evaluation - only the selected branch is evaluated.
 * Supports bool, nullable (ptr) types for condition.
 */
static lir_operand_t *linear_ternary(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    ast_ternary_expr_t *ternary = expr.value;

    if (!target) {
        target = temp_var_operand_with_alloc(m, expr.type);
    }

    // Generate unique labels for ternary expression
    char *tern_ident = lir_label_ident(m->current_closure, TERNARY_IDENT);
    char *else_label = str_connect(tern_ident, "_ELSE");
    char *end_label = str_connect(tern_ident, "_END");

    // Evaluate condition
    lir_operand_t *cond_operand = linear_expr(m, ternary->condition, NULL);

    // Generate branch based on condition type
    if (ternary->condition.type.kind == TYPE_BOOL) {
        // For bool: branch to else if false
        OP_PUSH(lir_op_new(LIR_OPCODE_BEE, bool_operand(false), cond_operand,
            lir_label_operand(else_label, true)));
    } else {
        // For ptr/anyptr: branch to else if null (compare with 0)
        OP_PUSH(lir_op_new(LIR_OPCODE_BEE, int_operand(0), cond_operand,
            lir_label_operand(else_label, true)));
    }

    // Consequent branch: evaluate 'then' expression and move to target
    lir_operand_t *cons_result = linear_expr(m, ternary->consequent, NULL);
    linear_super_move(m, expr.type, target, cons_result);
    OP_PUSH(lir_op_bal(lir_label_operand(end_label, true)));

    // Alternate branch: evaluate 'else' expression and move to target
    OP_PUSH(lir_op_new(LIR_OPCODE_LABEL, NULL, NULL, lir_label_operand(else_label, true)));
    lir_operand_t *alt_result = linear_expr(m, ternary->alternate, NULL);
    linear_super_move(m, expr.type, target, alt_result);

    // End label
    OP_PUSH(lir_op_new(LIR_OPCODE_LABEL, NULL, NULL, lir_label_operand(end_label, true)));

    return target;
}

/**
 * A register operand that carries the type of its value
 */
static lir_operand_t *linear_asm_hw_operand(reg_t *reg, type_t t) {
    // fp and lr on arm64, sp and fp on riscv64 carry no register file flag, they hold integers
    if (!(reg->flag & (FLAG(LIR_FLAG_ALLOC_INT) | FLAG(LIR_FLAG_ALLOC_FLOAT)))) {
        reg_t *copy = NEW(reg_t);
        *copy = *reg;
        copy->flag |= FLAG(LIR_FLAG_ALLOC_INT);
        reg = copy;
    }

    // a float register is the view of the value's width, xmm0 holds an f64 as its scalar view, an f64x4 as ymm0
    if ((reg->flag & FLAG(LIR_FLAG_ALLOC_FLOAT)) && (is_float(t.map_imm_kind) || is_vector(t.kind))) {
        reg = reg_select(reg->index, is_vector(t.kind) ? t.kind : t.map_imm_kind);
    }

    lir_var_t *var = NEW(lir_var_t);
    var->ident = reg->name;
    var->old = reg->name;
    var->type = t;

    lir_operand_t *operand = operand_new(LIR_OPERAND_REG, reg);
    operand->ref_var = var;
    operand->size = type_value_size(t);
    return operand;
}

/**
 * The view of a general register that is as wide as a value of type t. An amd64 mov takes two registers of one width, so
 * a u32 goes into RCX as ecx, which clears the bits above. The other archs mix their views
 */
static reg_t *linear_asm_reg_view(reg_t *reg, type_t t) {
    int64_t size = type_value_size(t);
    if (BUILD_ARCH != ARCH_AMD64 || !(reg->flag & FLAG(LIR_FLAG_ALLOC_INT)) || reg->size == size) {
        return reg;
    }
    reg_t *view = reg_find(LIR_FLAG_ALLOC_INT, covert_alloc_reg(reg)->index, size);
    return view ? view : reg;
}

static lir_operand_t *linear_asm_reg(module_t *m, ast_expr_t *expr, type_t t) {
    ast_asm_reg_t *reg = expr->value;
    ast_fndef_t *fn = m->current_closure->fndef;
    reg_t *hw = reg->arch ? reg_find_asm(reg->name) : reg_asm_generic(reg->name, t.map_imm_kind);
    LINEAR_ASSERTF(hw || !reg->arch, "unknown register '%s.%s'", reg->arch, reg->name);

    SET_LINE_COLUMN(expr);
    LINEAR_ASSERTF(reg_vector_parts(fn, t.kind) == 1, "%s does not fit register '%s'", type_format(t), reg->name);
    if (hw) {
        return linear_asm_hw_operand(reg->arch ? linear_asm_reg_view(hw, t) : hw, t);
    }

    // a generic register outside the table of this arch is a variable of the function
    LINEAR_ASSERTF(!fn->is_naked,
                   "register '%s' is outside the register table, not allowed in #naked asm", reg->name);
    char *ident = dsprintf("%s.asm.%s", m->current_closure->linkident, reg->name);
    if (!linear_symbol(m, ident)) {
        linear_set_symbol(m, ident, t);
    }
    return lir_var_operand(m, ident);
}

static lir_operand_t *linear_asm_reg_expr(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    lir_operand_t *reg = linear_asm_reg(m, &expr, expr.type);
    return linear_super_move(m, expr.type, target, reg);
}

static lir_operand_t *linear_asm_operand(module_t *m, ast_expr_t *expr);

// [base + index * scale + disp], extra bytes further on: part k of a wide vector lies k registers further
static lir_operand_t *linear_asm_mem(module_t *m, ast_expr_t *expr, type_t t, int64_t extra) {
    ast_asm_mem_t *mem = expr->value;
    lir_operand_t *base = linear_asm_operand(m, mem->base);
    lir_operand_t *result = indirect_addr_operand(m, t, base, mem->disp + extra);
    if (mem->index) {
        lir_indirect_addr_t *addr = result->value;
        addr->index = linear_asm_operand(m, mem->index);
        addr->scale = mem->scale;
    }
    return result;
}

static lir_operand_t *linear_asm_operand(module_t *m, ast_expr_t *expr) {
    SET_LINE_COLUMN(expr);

    switch (expr->assert_type) {
        case AST_EXPR_ASM_REG:
            return linear_asm_reg(m, expr, expr->type);
        case AST_EXPR_ASM_MEM:
            return linear_asm_mem(m, expr, expr->type, 0);
        case AST_EXPR_IDENT: {
            symbol_t *s = linear_symbol(m, ((ast_ident *) expr->value)->literal);
            if (s && s->type == SYMBOL_VAR && s->is_local) {
                ast_var_decl_t *decl = s->ast_value;
                return lir_var_operand(m, decl->ident);
            }
            break;
        }
        case AST_EXPR_AS: {
            // `7 as u8` is an immediate of that width
            ast_as_expr_t *as = expr->value;
            if (as->src.assert_type == AST_EXPR_LITERAL && is_integer(expr->type.kind)) {
                ast_literal_t *literal = as->src.value;
                return integer_operand((int64_t) strtoull(literal->value, NULL, 10), expr->type.map_imm_kind);
            }
            break;
        }
        default:
            break;
    }

    return linear_expr(m, *expr, NULL);
}

static char *linear_asm_label(ast_expr_t *expr) {
    return ((ast_ident *) expr->value)->literal;
}

/**
 * Part k of a vector that takes several hardware registers: the k-th variable of a variable, the
 * memory k registers further on. A generic register cannot hold the whole vector, it becomes a variable
 * of the function like a register outside the table. whole is the type of the vector
 */
static lir_operand_t *linear_asm_vector_part(module_t *m, ast_expr_t *expr, type_t whole, type_t part, int64_t k) {
    SET_LINE_COLUMN(expr);
    int64_t bytes = reg_vector_bytes(m->current_closure->fndef);
    char *ident = NULL;
    switch (expr->assert_type) {
        case AST_EXPR_ASM_MEM:
            return linear_asm_mem(m, expr, part, k * bytes);
        case AST_EXPR_IDENT: {
            symbol_t *s = linear_symbol(m, ((ast_ident *) expr->value)->literal);
            assert(s && s->type == SYMBOL_VAR);
            ast_var_decl_t *decl = s->ast_value;
            ident = decl->ident;
            break;
        }
        case AST_EXPR_ASM_REG: {
            ast_asm_reg_t *reg = expr->value;
            LINEAR_ASSERTF(!reg->arch, "%s does not fit register '%s'", type_format(whole), reg->name);
            ident = dsprintf("%s.asm.%s", m->current_closure->linkident, reg->name);
            break;
        }
        default:
            assert(false);
    }

    char *part_ident = dsprintf("%s.part%d", ident, (int) k);
    if (!linear_symbol(m, part_ident)) {
        linear_set_symbol(m, part_ident, part);
    }
    return lir_var_operand(m, part_ident);
}

/**
 * A vector wider than a hardware register is one op per register wide part, every part works on its own
 * lanes
 */
static void linear_asm_vector_parts(module_t *m, ast_asm_inst_t *inst) {
    asm_inst_t *def = inst->inst;
    slice_t *srcs = inst->srcs;
    int64_t bytes = reg_vector_bytes(m->current_closure->fndef);
    int64_t count = vector_bytes(inst->type.kind) / bytes;
    ast_expr_t *dst = inst->dsts->count > 0 ? ((ast_asm_dst_t *) inst->dsts->take[0])->expr : NULL;

    // BITCAST has a source type of its own, every other line has one type
    ast_expr_t *src = srcs->take[0];
    type_t whole = def->kind == ASM_BITCAST ? src->type : inst->type;
    type_t out_part = type_kind_new(vector_kind_resize(inst->type.kind, bytes));
    type_t part = type_kind_new(vector_kind_resize(whole.kind, bytes));

    for (int64_t k = 0; k < count; ++k) {
        lir_operand_t *out = dst ? linear_asm_vector_part(m, dst, inst->type, out_part, k) : NULL;

        switch (def->kind) {
            case ASM_MOV:
            case ASM_LD:
            case ASM_ST: {
                // `v = 0` clears every part
                if (src->assert_type == AST_EXPR_LITERAL) {
                    OP_PUSH(lir_op_new(LIR_OPCODE_CLR, NULL, NULL, out));
                    break;
                }

                lir_operand_t *a = linear_asm_vector_part(m, src, whole, part, k);
                if (def->code != LIR_OPCODE_MOVE) {
                    OP_PUSH(lir_op_new(def->code, a, NULL, out));
                } else {
                    OP_PUSH(lir_op_move(out, a));
                }
                break;
            }
            case ASM_BITCAST:
                OP_PUSH(lir_op_move(out, linear_asm_vector_part(m, src, whole, part, k)));
                break;
            case ASM_BINARY: {
                lir_operand_t *a = linear_asm_vector_part(m, src, whole, part, k);
                lir_operand_t *b = linear_asm_vector_part(m, srcs->take[1], whole, part, k);
                OP_PUSH(lir_op_new(def->code, a, b, out));
                break;
            }
            default:
                assert(false);
        }
    }
}

/**
 * The integer kind an asm instruction reads an operand in, line is the type of the line. A compare, a division, a right
 * shift and a conversion between int and float have their sign in the name, whatever sign the variable has
 */
static type_kind linear_asm_read_kind(lir_opcode_t code, type_kind own, type_kind line) {
    if (!is_integer(own)) {
        return own;
    }
    switch (code) {
        case LIR_OPCODE_SDIV:
        case LIR_OPCODE_SREM:
        case LIR_OPCODE_SSHR:
        case LIR_OPCODE_SLT:
        case LIR_OPCODE_SLE:
        case LIR_OPCODE_SGT:
        case LIR_OPCODE_SGE:
        case LIR_OPCODE_BLT:
        case LIR_OPCODE_BLE:
        case LIR_OPCODE_BGT:
        case LIR_OPCODE_BGE:
        case LIR_OPCODE_SITOF:
        case LIR_OPCODE_FTOSI:
            return int_kind_of(type_kind_sizeof(own));
        case LIR_OPCODE_UDIV:
        case LIR_OPCODE_UREM:
        case LIR_OPCODE_USHR:
        case LIR_OPCODE_UITOF:
        case LIR_OPCODE_FTOUI:
            return uint_kind_of(type_kind_sizeof(own));
        case LIR_OPCODE_SEE:
        case LIR_OPCODE_SNE:
        case LIR_OPCODE_BEE:
        case LIR_OPCODE_BNE:
        case LIR_OPCODE_AND:
        case LIR_OPCODE_OR:
        case LIR_OPCODE_XOR:
            // no sign, but both operands have to be extended alike
            return line;
        default:
            // the others read no bit above the width and extend their result
            return lir_unsigned_cmp(code) ? uint_kind_of(type_kind_sizeof(own)) : own;
    }
}

/**
 * The integer a read as kind, which is as wide. Where a register keeps a narrow integer extended by its own sign
 * (lir_same_extension), one of the other sign is extended again, into target when there is one
 */
static lir_operand_t *linear_asm_as_kind(module_t *m, lir_operand_t *a, type_kind kind, lir_operand_t *target) {
    if (lir_same_extension(lir_operand_type(a).map_imm_kind, kind)) {
        return a;
    }
    if (a->assert_type == LIR_OPERAND_IMM) {
        int above = 64 - (int) type_kind_sizeof(kind) * 8;
        uint64_t bits = (uint64_t) ((lir_imm_t *) a->value)->int_value << above;
        return integer_operand(is_signed(kind) ? (int64_t) bits >> above : (int64_t) (bits >> above), kind);
    }
    if (!target) {
        target = temp_var_operand(m, type_kind_new(kind));
    }
    OP_PUSH(is_signed(kind) ? lir_op_sext(target, a) : lir_op_uext(target, a));
    return target;
}

static void linear_asm_move(module_t *m, lir_operand_t *dst, lir_operand_t *src) {
    src = linear_asm_as_kind(m, src, lir_operand_type(dst).map_imm_kind, dst);
    if (src != dst) {
        OP_PUSH(lir_op_move(dst, src));
    }
}

/**
 * An instruction that computes, compares or converts. b is NULL for one operand, a branch has its label in out
 */
static void linear_asm_compute(module_t *m, lir_opcode_t code, type_kind line, lir_operand_t *a, lir_operand_t *b,
                               lir_operand_t *out) {
    // a compare with a NaN is false, see float_cmp_canonical
    if (is_float(line) && (code == LIR_OPCODE_SLT || code == LIR_OPCODE_SLE || code == LIR_OPCODE_BLT ||
                           code == LIR_OPCODE_BLE)) {
        lir_operand_t *t = a;
        a = b;
        b = t;
        code = lir_cmp_mirror(code);
    }

    a = linear_asm_as_kind(m, a, linear_asm_read_kind(code, lir_operand_type(a).map_imm_kind, line), NULL);
    // a shift count is read by its low bits
    if (b && code != LIR_OPCODE_USHR && code != LIR_OPCODE_SSHR) {
        b = linear_asm_as_kind(m, b, linear_asm_read_kind(code, lir_operand_type(b).map_imm_kind, line), NULL);
    }

    type_kind out_kind = lir_operand_type(out).map_imm_kind;
    type_kind result_kind = linear_asm_read_kind(code, out_kind, line);
    lir_op_t *op = lir_op_new(code, a, b, out);
    // a compare gives 0 or 1, the same in either sign
    if (lir_op_scc(op) || lir_same_extension(out_kind, result_kind)) {
        OP_PUSH(op);
        return;
    }
    lir_operand_t *result = temp_var_operand(m, type_kind_new(result_kind));
    OP_PUSH(lir_op_new(code, a, b, result));
    linear_asm_move(m, out, result);
}

// f or f(R5, R8) of CALL and JMP: the label of f, and the registers it reads go into reads
static lir_operand_t *linear_asm_callee(module_t *m, ast_expr_t *callee, slice_t *reads) {
    if (callee->assert_type == AST_CALL) {
        ast_call_t *call = callee->value;
        for (int i = 0; i < call->args->length; ++i) {
            slice_push(reads, linear_asm_operand(m, ct_list_value(call->args, i)));
        }
        callee = &call->left;
    }
    return global_fn_symbol(m, *callee);
}

// the registers the signature of #naked asm names
static slice_t *linear_naked_regs(module_t *m, list_t *decls) {
    slice_t *regs = slice_new();
    for (int i = 0; i < decls->length; ++i) {
        slice_push(regs, linear_asm_operand(m, ((ast_var_decl_t *) ct_list_value(decls, i))->reg));
    }
    return regs;
}

// #naked asm ends in a ret, or in a jump to the fn target. The registers reads hold a value there, nothing moves them
static void linear_naked_return(module_t *m, slice_t *reads, lir_operand_t *target) {
    closure_t *c = m->current_closure;
    OP_PUSH(lir_op_new(LIR_OPCODE_RETURN, NULL, operand_new(LIR_OPERAND_ARGS, reads), target));
    OP_PUSH(lir_op_bal(lir_label_operand(c->end_label, false)));
}

/**
 * One asm line is one lir op, and the extensions of the narrow integers it reads or writes in the other sign
 */
static void linear_asm_inst(module_t *m, ast_asm_inst_t *inst) {
    m->current_line = inst->line;
    m->current_column = inst->column;
    closure_t *c = m->current_closure;
    asm_inst_t *def = inst->inst;
    slice_t *srcs = inst->srcs;

    if (is_vector(inst->type.kind) && vector_bytes(inst->type.kind) > OWORD && reg_vector_bytes(c->fndef) > OWORD) {
        c->asm_wide_vector = true;
    }

    if (is_vector(inst->type.kind) && reg_vector_parts(c->fndef, inst->type.kind) > 1) {
        linear_asm_vector_parts(m, inst);
        return;
    }

    lir_operand_t *out = NULL;
    if (inst->dsts->count > 0) {
        out = linear_asm_operand(m, ((ast_asm_dst_t *) inst->dsts->take[0])->expr);
    }

    switch (def->kind) {
        case ASM_NOP:
            OP_PUSH(lir_op_new(def->code, NULL, NULL, NULL));
            return;
        case ASM_JMP: {
            if (inst->label_mask) {
                OP_PUSH(lir_op_bal(lir_label_operand(linear_asm_label(srcs->take[0]), true)));
                return;
            }

            // JMP f without a list hands on the registers this fn got
            ast_expr_t *callee = srcs->take[0];
            slice_t *reads = callee->assert_type == AST_CALL ? slice_new() : linear_naked_regs(m, c->fndef->params);
            lir_operand_t *target = linear_asm_callee(m, callee, reads);
            linear_naked_return(m, reads, target);
            return;
        }
        case ASM_BRANCH: {
            lir_operand_t *a = linear_asm_operand(m, srcs->take[0]);
            lir_operand_t *b = linear_asm_operand(m, srcs->take[1]);
            linear_asm_compute(m, def->code, inst->type.map_imm_kind, a, b,
                               lir_label_operand(linear_asm_label(srcs->take[2]), true));
            return;
        }
        case ASM_RET: {
            if (c->fndef->is_naked) {
                linear_naked_return(m, linear_naked_regs(m, c->fndef->naked_results), NULL);
                return;
            }

            lir_operand_t *src = NULL;
            if (srcs->count > 0) {
                src = linear_asm_as_kind(m, linear_asm_operand(m, srcs->take[0]), inst->type.map_imm_kind, NULL);
            }
            OP_PUSH(lir_op_new(LIR_OPCODE_RETURN, src, NULL, NULL));
            OP_PUSH(lir_op_bal(lir_label_operand(c->end_label, false)));
            return;
        }
        case ASM_CALL: {
            ast_expr_t *call = srcs->take[0];
            lir_operand_t *result = linear_call(m, *call, NULL);
            if (!out) {
                return;
            }

            // a register takes the result straight from the call, the op holds a copy of the result var
            lir_op_t *last = OP(linked_last(c->operations));
            if (out->assert_type == LIR_OPERAND_REG && last->code == LIR_OPCODE_CALL && last->output &&
                last->output->assert_type == LIR_OPERAND_VAR && result->assert_type == LIR_OPERAND_VAR &&
                str_equal(((lir_var_t *) last->output->value)->ident, ((lir_var_t *) result->value)->ident) &&
                lir_same_extension(lir_operand_type(out).map_imm_kind, lir_operand_type(result).map_imm_kind)) {
                last->output = lir_reset_operand(out, LIR_FLAG_OUTPUT);
                return;
            }
            linear_asm_move(m, out, result);
            return;
        }
        case ASM_RAW_CALL: {
            // the call instruction alone: CALL f(R5, R8) reads R5 and R8, the registers before '=' are written,
            // nothing moves, saves or releases them
            slice_t *reads = slice_new();
            lir_operand_t *target = linear_asm_callee(m, srcs->take[0], reads);
            slice_t *writes = slice_new();
            for (int i = 0; i < inst->dsts->count; ++i) {
                slice_push(writes, linear_asm_operand(m, ((ast_asm_dst_t *) inst->dsts->take[i])->expr));
            }

            lir_operand_t *output = writes->count > 0 ? operand_new(LIR_OPERAND_ARGS, writes) : NULL;
            lir_op_t *op = lir_op_new(LIR_OPCODE_CALL, target, operand_new(LIR_OPERAND_ARGS, reads), output);
            op->raw_call = true;
            OP_PUSH(op);
            return;
        }
        case ASM_LEA: {
            ast_expr_t *src = srcs->take[0];
            if (src->assert_type == AST_EXPR_ASM_MEM) {
                OP_PUSH(lir_op_lea(out, linear_asm_operand(m, src)));
                return;
            }

            ast_ident *ident = src->value;
            symbol_t *s = linear_symbol(m, ident->literal);
            if (s->type == SYMBOL_VAR) {
                lir_symbol_var_t *symbol = NEW(lir_symbol_var_t);
                symbol->ident = ident->literal;
                symbol->t = ((ast_var_decl_t *) s->ast_value)->type;
                OP_PUSH(lir_op_lea(out, operand_new(LIR_OPERAND_SYMBOL_VAR, symbol)));
            } else {
                OP_PUSH(lir_op_lea(out, global_fn_symbol(m, *src)));
            }
            return;
        }
        case ASM_ALLOCA: {
            // the slot is made once, a loop gets the same one in every turn
            lir_operand_t *address = temp_var_operand(m, inst->type);
            linear_stack_pin(m, address);
            OP_PUSH(lir_stack_alloc(c, inst->slot, address));
            OP_PUSH(lir_op_move(out, address));
            return;
        }
        case ASM_BITCAST: {
            ast_expr_t *src = srcs->take[0];
            lir_operand_t *a = linear_asm_operand(m, src);
            // the same bits as an integer of the other sign
            if (is_integer(src->type.map_imm_kind) && is_integer(inst->type.map_imm_kind)) {
                linear_asm_move(m, out, a);
                return;
            }
            // the same bits as other lanes, no scalar is as wide as a vector
            if (is_vector(inst->type.kind)) {
                OP_PUSH(lir_op_move(out, a));
                return;
            }
            // the source is in a register, a literal goes into a variable first
            if (!lir_operand_in_reg(a)) {
                lir_operand_t *temp = temp_var_operand(m, src->type);
                OP_PUSH(lir_op_move(temp, a));
                a = temp;
            }
            OP_PUSH(lir_op_new(LIR_OPCODE_BITCAST, a, NULL, out));
            return;
        }
        case ASM_MOV:
        case ASM_LD:
        case ASM_ST: {
            // `v = 0` clears a vector
            ast_expr_t *src = srcs->take[0];
            if (is_vector(inst->type.kind) && src->assert_type == AST_EXPR_LITERAL) {
                OP_PUSH(lir_op_new(LIR_OPCODE_CLR, NULL, NULL, out));
                return;
            }

            // VLD and VST
            if (def->code != LIR_OPCODE_MOVE) {
                OP_PUSH(lir_op_new(def->code, linear_asm_operand(m, src), NULL, out));
                return;
            }
            // memory has the type of the line, so only MOV meets the other sign
            if (def->kind == ASM_MOV) {
                linear_asm_move(m, out, linear_asm_operand(m, src));
                return;
            }
            OP_PUSH(lir_op_move(out, linear_asm_operand(m, src)));
            return;
        }
        case ASM_UNARY:
        case ASM_CONVERT: {
            // FCVT goes either way between f32 and f64, the type of the result says which
            lir_opcode_t code = def->code;
            if (code == LIR_OPCODE_FEXT && inst->type.map_imm_kind == TYPE_FLOAT32) {
                code = LIR_OPCODE_FTRUNC;
            }
            // a bool is one bit in a byte, NOT flips that bit alone
            lir_operand_t *flip = NULL;
            if (code == LIR_OPCODE_NOT && inst->type.kind == TYPE_BOOL) {
                code = LIR_OPCODE_XOR;
                flip = bool_operand(true);
            }
            linear_asm_compute(m, code, inst->type.map_imm_kind, linear_asm_operand(m, srcs->take[0]), flip, out);
            return;
        }
        case ASM_BINARY:
        case ASM_SET: {
            lir_operand_t *a = linear_asm_operand(m, srcs->take[0]);
            lir_operand_t *b = linear_asm_operand(m, srcs->take[1]);
            linear_asm_compute(m, def->code, inst->type.map_imm_kind, a, b, out);
            return;
        }
    }
}

/**
 * An inst call is one RAW_ASM op, the assembler runs the inst on the registers its operands get. A fixed
 * register input is loaded right before the op, a fixed register output is read right after it, a clobbered
 * register is an output nobody reads. An output may share a register with an input, the body of the inst
 * handles that (compare the ids of the operands).
 */
static void linear_asm_macro(module_t *m, ast_asm_inst_t *inst) {
    m->current_line = inst->line;
    m->current_column = inst->column;
    closure_t *c = m->current_closure;
    ast_macro_arm_t *arm = inst->arm;

    lir_raw_asm_t *raw = NEW(lir_raw_asm_t);
    raw->def = inst->macro;
    raw->arm = arm;
    raw->m = c->fndef->module; // m is the copy of linear
    raw->rel_path = c->fndef->rel_path;
    raw->line = inst->line;
    raw->column = inst->column;

    slice_t *inputs = slice_new();
    slice_t *outputs = slice_new();
    slice_t *loads = slice_new(); // lir_op_t*, the fixed register inputs
    slice_t *stores = slice_new(); // lir_op_t*, the fixed register outputs
    lir_operand_t *label = NULL;

    for (int i = 0; i < arm->params->count; ++i) {
        ast_macro_param_t *param = arm->params->take[i];
        ast_expr_t *src = inst->srcs->take[i];
        if (str_equal(param->constraint, "label")) {
            label = lir_label_operand(linear_asm_label(src), true);
            slice_push(inputs, int_operand(0));
            continue;
        }

        // a macro operand is one register
        SET_LINE_COLUMN(src);
        LINEAR_ASSERTF(reg_vector_parts(c->fndef, src->type.kind) == 1, "%s does not fit one register",
                       type_format(src->type));

        lir_operand_t *value = linear_asm_operand(m, src);
        reg_t *fixed = reg_find_fixed(param->constraint);
        if (fixed) {
            // a register source is copied first, so no load reads a register another load wrote
            lir_operand_t *source = value;
            if (value->assert_type == LIR_OPERAND_REG) {
                source = temp_var_operand(m, src->type);
                OP_PUSH(lir_op_move(source, value));
            }

            // the register is only taken from its load to the op, see the uses and defs in interval.c
            // the inst sees the register it names, the value goes in by its own width
            slice_push(loads, lir_op_move(linear_asm_hw_operand(linear_asm_reg_view(fixed, src->type), src->type), source));
            slice_push(inputs, linear_asm_hw_operand(fixed, src->type));
            continue;
        }

        // the macro reads a register: anything but a variable or a register goes into a variable first
        if (value->assert_type != LIR_OPERAND_IMM && value->assert_type != LIR_OPERAND_INDIRECT_ADDR &&
            !lir_operand_in_reg(value)) {
            lir_operand_t *temp = temp_var_operand(m, src->type);
            OP_PUSH(lir_op_move(temp, value));
            value = temp;
        }
        slice_push(inputs, value);
    }

    int dst_index = 0;
    for (int i = 0; i < arm->outputs->count; ++i) {
        ast_macro_param_t *output = arm->outputs->take[i];
        reg_t *fixed = reg_find_fixed(output->constraint);
        // a clobbered register is an output nobody reads, a short fixed interval at the op
        if (str_equal(output->ident, "_")) {
            type_t clobber_type = type_kind_new((fixed->flag & FLAG(LIR_FLAG_ALLOC_FLOAT)) ? TYPE_FLOAT64 : TYPE_UINT64);
            slice_push(outputs, linear_asm_hw_operand(fixed, clobber_type));
            continue;
        }

        ast_asm_dst_t *dst = inst->dsts->take[dst_index++];
        SET_LINE_COLUMN(dst->expr);
        LINEAR_ASSERTF(reg_vector_parts(c->fndef, dst->expr->type.kind) == 1, "%s does not fit one register",
                       type_format(dst->expr->type));
        lir_operand_t *target = linear_asm_operand(m, dst->expr);
        if (fixed) {
            type_t t = dst->expr->type;
            slice_push(outputs, linear_asm_hw_operand(fixed, t));
            slice_push(stores, lir_op_move(target, linear_asm_hw_operand(linear_asm_reg_view(fixed, t), t)));
            continue;
        }

        slice_push(outputs, target);
    }

    for (int i = 0; i < loads->count; ++i) {
        OP_PUSH(loads->take[i]);
    }

    lir_op_t *op = lir_op_new(LIR_OPCODE_RAW_ASM, operand_new(LIR_OPERAND_ARGS, inputs), NULL, label);
    lir_operand_t *results = lir_operand_copy(operand_new(LIR_OPERAND_ARGS, outputs));
    results->pos = LIR_FLAG_OUTPUT;
    set_operand_flag(results);
    op->second = results;
    op->raw = raw;
    OP_PUSH(op);

    for (int i = 0; i < stores->count; ++i) {
        OP_PUSH(stores->take[i]);
    }
}

static void linear_asm_body(module_t *m, ast_fndef_t *fndef) {
    m->current_closure->asm_wide_vector = fndef->asm_vector_bytes > OWORD;
    for (int i = 0; i < fndef->body->count; ++i) {
        ast_stmt_t *stmt = fndef->body->take[i];
        SET_LINE_COLUMN(stmt);

        switch (stmt->assert_type) {
            case AST_STMT_ASM_LABEL: {
                ast_asm_label_t *label = stmt->value;
                OP_PUSH(lir_op_label(label->unique, true));
                break;
            }
            case AST_STMT_ASM: {
                ast_asm_inst_t *inst = stmt->value;
                if (inst->macro) {
                    linear_asm_macro(m, inst);
                } else {
                    linear_asm_inst(m, inst);
                }
                break;
            }
            default:
                linear_stmt(m, stmt);
                break;
        }
    }

    // a body without a result may run off its end, it returns there, and so does #naked asm, its RET names no result
    if (fndef->is_naked) {
        linear_naked_return(m, linear_naked_regs(m, fndef->naked_results), NULL);
    } else if (fndef->return_type.kind == TYPE_VOID) {
        OP_PUSH(lir_op_new(LIR_OPCODE_RETURN, NULL, NULL, NULL));
    }
}

linear_expr_fn expr_fn_table[] = {
    [AST_EXPR_ASM_REG] = linear_asm_reg_expr,
    [AST_EXPR_LITERAL] = linear_literal,
    [AST_EXPR_IDENT] = linear_ident,
    [AST_EXPR_ENV_ACCESS] = linear_env_access,
    [AST_EXPR_BINARY] = linear_binary,
    [AST_EXPR_UNARY] = linear_unary,
    [AST_EXPR_TERNARY] = linear_ternary,
    [AST_EXPR_ARRAY_NEW] = linear_array_new,
    [AST_EXPR_ARRAY_REPEAT_NEW] = linear_array_repeat_new,
    [AST_EXPR_ARRAY_ACCESS] = linear_array_access,
    [AST_EXPR_VEC_NEW] = linear_vec_new,
    [AST_EXPR_VEC_ACCESS] = linear_vec_access,
    [AST_EXPR_VEC_SLICE] = linear_vec_slice,
    [AST_EXPR_MAP_NEW] = linear_map_new,
    [AST_EXPR_MAP_ACCESS] = linear_map_access,
    [AST_EXPR_STRUCT_NEW] = linear_struct_new,
    [AST_EXPR_STRUCT_SELECT] = linear_struct_select,
    [AST_EXPR_TUPLE_NEW] = linear_tuple_new,
    [AST_EXPR_TAGGED_UNION_NEW] = linear_tagged_union_new,
    [AST_EXPR_TUPLE_ACCESS] = linear_tuple_access,
    [AST_EXPR_SET_NEW] = linear_set_new,
    [AST_CALL] = linear_call,
    [AST_FNDEF] = linear_fn_decl,
    [AST_EXPR_AS] = linear_as_expr,
    [AST_EXPR_IS] = linear_is_expr,
    [AST_MACRO_EXPR_DEFAULT] = linear_default_expr,
    [AST_MACRO_EXPR_SIZEOF] = linear_sizeof_expr,
    [AST_MACRO_EXPR_OFFSETOF] = linear_offsetof_expr,
    [AST_MACRO_EXPR_REFLECT_HASH] = linear_reflect_hash_expr,
    [AST_MACRO_ASYNC] = linear_macro_async,
    [AST_EXPR_NEW] = linear_new_expr,
    [AST_CATCH] = linear_catch_expr,
    [AST_MATCH] = linear_match_expr,
    [AST_EXPR_BLOCK] = linear_block_expr,
};

static lir_operand_t *linear_expr(module_t *m, ast_expr_t expr, lir_operand_t *target) {
    SET_LINE_COLUMN((&expr));

    // 特殊处理
    linear_expr_fn fn = expr_fn_table[expr.assert_type];
    assertf(fn, "ast right not support");

    return fn(m, expr, target);
}

static void linear_body(module_t *m, slice_t *body) {
    linear_defer_scope_enter(m);

    for (int i = 0; i < body->count; ++i) {
        ast_stmt_t *stmt = body->take[i];
#ifdef DEBUG_linear
        debug_stmt("linear", *stmt);
#endif
        linear_stmt(m, stmt);
    }

    linear_defer_scope_leave(m);
}

/**
 * 这里主要编译 fn param 和 body, 不编译名称与 env
 * @param m
 * @param fndef
 * @return
 */
static void linear_fndef(module_t *m, closure_t *c) {
    ast_fndef_t *fndef = c->fndef;
    // a module may consist of several source parts, so error paths follow the file declaring this fn
    if (fndef->rel_path) {
        m->rel_path = fndef->rel_path;
    }

    c->end_label = str_connect(c->linkident, LABEL_END_SUFFIX);
    c->error_label = str_connect(c->linkident, LABEL_ERROR_SUFFIX);

    // label name 使用 symbol_name
    OP_PUSH(lir_op_label(c->linkident, false));

    // 编译 fn param -> lir_var_t*
    slice_t *params = slice_new();

    // the parameters of #naked asm are the registers its signature names, nothing moves them
    for (int i = 0; !fndef->is_naked && i < fndef->params->length; ++i) {
        ast_var_decl_t *var_decl = ct_list_value(fndef->params, i);
        assert(var_decl->type.status == REDUCTION_STATUS_DONE);

        slice_push(params, lir_var_operand(m, var_decl->ident)->value);
    }

    // The concrete entry receives the address of its fields after the declared parameters.
    if (fndef->captures->length > 0) {
        char *env_symbol = str_connect(fndef->symbol_name, ".env");
        lir_operand_t *env = unique_var_operand(m, type_kind_new(TYPE_ANYPTR), env_symbol);
        slice_push(params, env->value);
        c->env_operand = env;
    }

    OP_PUSH(lir_op_output(LIR_OPCODE_FN_BEGIN, operand_new(LIR_OPERAND_PARAMS, params)));

    if (!fndef->is_x) {
        OP_PUSH(lir_op_safepoint());
    }

    // Allocate the errable<T,E> once. Success keeps value(T); throw stores error(E).
    if (is_errable_return(fndef->type.fn)) {
        lir_operand_t *errable = temp_var_operand(m, fndef->return_type);
        lir_op_t *allocation = lir_stack_alloc(c, fndef->return_type, errable);
        c->errable_storage = allocation->first;
        OP_PUSH(allocation);
        OP_PUSH(lir_op_move(indirect_addr_operand(m, type_kind_new(TYPE_UINT64), errable, 0),
                            int_operand(hash_string(ERRABLE_VALUE_TAG))));
    }

    // 参数 escape rewrite
    for (int i = 0; !fndef->is_naked && i < fndef->params->length; ++i) {
        ast_var_decl_t *var_decl = ct_list_value(fndef->params, i);
        assert(var_decl->type.status == REDUCTION_STATUS_DONE);
        linear_bind_local_storage(m, var_decl, true);
    }

    if (fndef->is_asm) {
        linear_asm_body(m, fndef);
    } else {
        linear_body(m, fndef->body);
    }

    // bal end_label
    OP_PUSH(lir_op_bal(lir_label_operand(c->end_label, true)));

    OP_PUSH(lir_op_label(c->error_label, true));
    OP_PUSH(lir_op_new(LIR_OPCODE_RETURN, linear_errable_address(m), NULL, NULL)); // 方便 return check
    OP_PUSH(lir_op_bal(lir_label_operand(c->end_label, true))); // bal end

    OP_PUSH(lir_op_label(c->end_label, true));

    if (c->errable_storage && errable_value_type(fndef->return_type).kind == TYPE_VOID) {
        OP_PUSH(lir_op_new(LIR_OPCODE_RETURN, linear_errable_address(m), NULL, NULL));
    }

    //    OP_PUSH(lir_op_safepoint());
    // lower 的时候需要进行特殊的处理(return_operand 为了让 ssa use-def 链条完整)
    OP_PUSH(lir_op_new(LIR_OPCODE_FN_END, NULL, NULL, NULL));
}

typedef struct {
    closure_task_t *tasks;
    ast_fndef_t **fndefs;
} linear_t;

static void linear_pass(void *ctx, closure_t *c) {
    module_t *m = c->module;
    m->current_line = c->fndef->line; // of what no statement stands for, such as a wrapper the compiler made
    m->current_column = c->fndef->column;
    linear_fndef(m, c);
}

static void linear_run(void *ctx, int i) {
    linear_t *l = ctx;
    closure_t *c = lir_closure_new(l->fndefs[i]);
    c->id = i;
    c->new_rtype_aggs = slice_new();
    l->tasks[i].closure = c;
    closure_task_run(&l->tasks[i], linear_pass, NULL);
}

void linear(slice_t *modules) {
    int cap = 0;
    SLICE_FOR(modules) {
        cap += ((module_t *) SLICE_VALUE(modules))->ast_fndefs->count;
    }
    linear_t l = {
            .tasks = mallocz(sizeof(closure_task_t) * (cap + 1)),
            .fndefs = mallocz(sizeof(ast_fndef_t *) * (cap + 1)),
    };
    int n = 0;
    SLICE_FOR(modules) {
        module_t *m = SLICE_VALUE(modules);
        for (int j = 0; j < m->ast_fndefs->count; ++j) {
            ast_fndef_t *fndef = m->ast_fndefs->take[j];
            if (fndef->is_tpl) {
                continue;
            }
            assert(fndef->module == m);
            l.tasks[n].module = m;
            l.fndefs[n++] = fndef;
        }
    }

    ct_rtype_frozen = true;
    parallel_for(n, linear_run, &l);
    ct_rtype_frozen = false;

    for (int i = 0; i < n; ++i) {
        closure_task_t *t = &l.tasks[i];
        int names = closure_task_finish(t);
        closure_symbols_merge(t->module, t->closure, t->first_name, t->first_name + names);
        SLICE_FOR(t->closure->new_rtype_aggs) {
            stack_agg_mark(t->closure, SLICE_VALUE(t->closure->new_rtype_aggs));
        }
        t->closure->new_rtype_aggs = NULL;
        slice_push(t->module->closures, t->closure);
    }
}
