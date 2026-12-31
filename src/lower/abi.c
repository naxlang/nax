#include "abi.h"

#include "amd64_abi.h"
#include "arm64_abi.h"
#include "riscv64_abi.h"

typedef struct {
    abi_field_t *fields;
    int count;
} abi_walk_t;

static type_t abi_uint(int64_t size) {
    assert(size == 1 || size == 2 || size == 4 || size == 8);
    return type_kind_new(uint_kind_of(size));
}

static bool abi_field(type_t t, int64_t offset, void *ctx) {
    abi_walk_t *w = ctx;
    int64_t size = (int64_t) t.storage_size;
    if (t.storage_kind != STORAGE_KIND_IND && (size == 1 || size == 2 || size == 4 || size == 8)) {
        assert(w->count < ABI_FIELDS_MAX);
        w->fields[w->count++] = (abi_field_t) {.offset = offset, .type = t};
        return true;
    }
    // the captures of a closure lie as the fields of a struct, and the convention passes them as those of one
    if (t.kind == TYPE_FN && t.fn && t.fn->env) {
        type_t env = {.kind = TYPE_STRUCT, .struct_ = t.fn->env, .storage_kind = STORAGE_KIND_IND};
        return type_each_field(env, offset, abi_field, ctx);
    }
    for (int64_t end = offset + size; offset < end;) {
        int64_t width = 8;
        while (offset % width != 0 || offset + width > end) {
            width /= 2;
        }
        assert(w->count < ABI_FIELDS_MAX);
        w->fields[w->count++] = (abi_field_t) {.offset = offset, .type = abi_uint(width)};
        offset += width;
    }
    return true;
}

int abi_fields(type_t t, abi_field_t *fields) {
    abi_walk_t w = {.fields = fields, .count = 0};
    type_each_field(t, 0, abi_field, &w);
    return w.count;
}

bool abi_parts(type_t t, abi_parts_t *out) {
    if (!is_abi_struct_like(t)) {
        return false;
    }
    out->count = 0;
    switch (BUILD_ARCH) {
        case ARCH_AMD64:
            return amd64_abi_parts(t, out);
        case ARCH_ARM64:
            return arm64_abi_parts(t, out);
        case ARCH_RISCV64:
            return riscv64_abi_parts(t, out);
        default:
            assert(false && "not support arch");
            return false;
    }
}

static bool abi_named(ast_var_decl_t *decl, bool is_float, uint8_t index) {
    ast_asm_reg_t *named = decl->reg->value;
    reg_t *reg = reg_asm_named(named->arch, named->name);
    return reg && reg->index == index && !(reg->flag & FLAG(LIR_FLAG_ALLOC_FLOAT)) == !is_float;
}

bool abi_naked(ast_fndef_t *fn) {
    static const uint8_t sysv_args[] = {7, 6, 2, 1, 8, 9}; // rdi, rsi, rdx, rcx, r8, r9
    static const uint8_t windows_args[] = {1, 2, 8, 9}; // rcx, rdx, r8, r9
    static const uint8_t amd64_results[] = {0, 2}; // rax, rdx
    bool is_amd64 = BUILD_ARCH == ARCH_AMD64;
    bool is_windows = is_amd64 && BUILD_OS == OS_WINDOWS;
    const uint8_t *args = is_windows ? windows_args : sysv_args;
    // x0, v0 and xmm0 begin a run of 8 registers, a0 and fa0 are x10 and f10
    uint8_t first = BUILD_ARCH == ARCH_RISCV64 ? 10 : 0;

    int ni = 0;
    int nf = 0;
    for (int i = 0; i < fn->params->length; ++i) {
        ast_var_decl_t *param = ct_list_value(fn->params, i);
        bool is_float_arg = is_float(param->type.map_imm_kind);
        // windows counts int and float arguments together
        int n = is_windows ? i : is_float_arg ? nf++ : ni++;
        int count = is_windows ? 4 : is_amd64 && !is_float_arg ? 6 : 8;
        if (is_vector(param->type.kind) || n >= count ||
            !abi_named(param, is_float_arg, is_amd64 && !is_float_arg ? args[n] : first + n)) {
            return false;
        }
    }

    // several results are a tuple, each has a register of its own when it is a part of its own
    int count = fn->naked_results->length;
    abi_field_t fields[ABI_FIELDS_MAX];
    abi_parts_t parts;
    type_t t = fn->type.fn->return_type;
    if (count > 1 && (!abi_parts(t, &parts) || parts.count != count || abi_fields(t, fields) != count)) {
        return false;
    }
    ni = 0;
    nf = 0;
    for (int i = 0; i < count; ++i) {
        ast_var_decl_t *result = ct_list_value(fn->naked_results, i);
        bool is_float_result = is_float(result->type.map_imm_kind);
        if (is_vector(result->type.kind) || (count > 1 && (fields[i].offset != parts.parts[i].offset ||
                                                           is_float_result != parts.parts[i].is_float))) {
            return false;
        }
        int n = is_float_result ? nf++ : ni++;
        if (!abi_named(result, is_float_result, is_amd64 && !is_float_result ? amd64_results[n] : first + n)) {
            return false;
        }
    }
    return true;
}

static lir_operand_t *abi_memory(lir_operand_t *p, int64_t offset, type_t t) {
    lir_indirect_addr_t *addr = NEW(lir_indirect_addr_t);
    addr->base = lir_operand_copy(p);
    addr->offset = offset;
    addr->type = t;
    return operand_new(LIR_OPERAND_INDIRECT_ADDR, addr);
}

static type_t *abi_type_new(type_t t) {
    type_t *r = NEW(type_t);
    *r = t;
    return r;
}

// RETURN p of an aggregate of type t: the fields of p, read right before it, in its second operand
static void abi_explode_return(closure_t *c, linked_t *list, linked_node *node, type_t t) {
    lir_op_t *op = node->value;
    lir_operand_t *p = op->first;
    assert(p->assert_type == LIR_OPERAND_VAR);
    abi_field_t fields[ABI_FIELDS_MAX];
    int n = abi_fields(t, fields);
    slice_t *values = slice_new();
    for (int i = 0; i < n; ++i) {
        lir_operand_t *v = temp_var_operand(c->module, fields[i].type);
        linked_insert_before(list, node, lir_op_move(v, abi_memory(p, fields[i].offset, fields[i].type)));
        slice_push(values, v);
    }
    op->second = lir_reset_operand(operand_new(LIR_OPERAND_ARGS, values), LIR_FLAG_SECOND);
    op->exploded = abi_type_new(t);
}

// CALL -> r of an aggregate of type t: the call gives the fields, stored right after it into a slot r points to
static void abi_explode_call(closure_t *c, linked_t *list, linked_node *node, type_t t) {
    lir_op_t *op = node->value;
    lir_operand_t *r = op->output;
    abi_field_t fields[ABI_FIELDS_MAX];
    int n = abi_fields(t, fields);
    slice_t *vars = slice_new();
    linked_node *at = linked_insert_after(list, node, lir_stack_alloc(c, t, r));
    for (int i = 0; i < n; ++i) {
        lir_operand_t *v = temp_var_operand(c->module, fields[i].type);
        at = linked_insert_after(list, at, lir_op_move(abi_memory(r, fields[i].offset, fields[i].type), v));
        slice_push(vars, v->value);
    }
    op->output = lir_reset_operand(operand_new(LIR_OPERAND_VARS, vars), LIR_FLAG_OUTPUT);
    op->exploded = abi_type_new(t);
}

static void abi_explode_op(closure_t *c, linked_t *list, linked_node *node) {
    lir_op_t *op = node->value;
    abi_parts_t parts;
    if (op->exploded) {
        return;
    }
    if (op->code == LIR_OPCODE_RETURN && op->first && abi_parts(c->fndef->return_type, &parts)) {
        abi_explode_return(c, list, node, c->fndef->return_type);
        return;
    }
    if (lir_op_call(op) && op->output && op->output->assert_type == LIR_OPERAND_VAR &&
        abi_parts(lir_operand_type(op->output), &parts)) {
        abi_explode_call(c, list, node, lir_operand_type(op->output));
    }
}

void abi_explode(closure_t *c) {
    for (linked_node *node = c->operations->front; node != c->operations->rear; node = node->succ) {
        abi_explode_op(c, c->operations, node);
    }
}

static lir_operand_t *abi_op(closure_t *c, linked_t *list, lir_opcode_t code, lir_operand_t *first,
                             lir_operand_t *second, type_t t) {
    lir_operand_t *r = temp_var_operand(c->module, t);
    linked_push(list, lir_op_new(code, first, second, r));
    return r;
}

// the field fills the part alone
static bool abi_alone(abi_part_t *p, abi_field_t *fields, int n, int *index) {
    int found = -1;
    for (int i = 0; i < n; ++i) {
        if (fields[i].offset >= p->offset && fields[i].offset < p->offset + p->size) {
            if (found >= 0) {
                return false;
            }
            found = i;
        }
    }
    *index = found;
    return found >= 0 && fields[found].offset == p->offset && (int64_t) fields[found].type.storage_size == p->size;
}

// the type of the value a register of part p carries, the type of the field that fills it alone in its own file
static type_t abi_part_type(abi_part_t *p, type_t *alone) {
    if (p->is_float) {
        return type_kind_new(p->size == 4 ? TYPE_FLOAT32 : TYPE_FLOAT64);
    }
    if (alone && !is_float(alone->map_imm_kind)) {
        return *alone;
    }
    return alone ? abi_uint(p->size) : type_kind_new(TYPE_UINT64);
}

/**
 * The type a part of an aggregate of type t is loaded from memory and stored to it in: the field alone in the part
 * when it starts it (the rest is padding), as wide as the store that wrote it so the load is forwarded its value, an
 * integer as wide when a float goes to an integer register; else an integer or a float as wide as the part
 */
static type_t abi_part_memory_type(type_t t, abi_part_t *p) {
    abi_field_t fields[ABI_FIELDS_MAX];
    int n = abi_fields(t, fields);
    int lead = -1;
    for (int i = 0; i < n; ++i) {
        if (fields[i].offset >= p->offset && fields[i].offset < p->offset + p->size) {
            lead = lead == -1 && fields[i].offset == p->offset ? i : -2;
        }
    }
    if (lead >= 0) {
        type_t f = fields[lead].type;
        if (is_float(f.map_imm_kind) == p->is_float) {
            return type_kind_new(f.map_imm_kind);
        }
        if (!p->is_float) {
            return abi_uint(f.storage_size);
        }
    }
    if (p->is_float) {
        return abi_part_type(p, NULL);
    }
    // a part of 3, 5, 6 or 7 bytes as wide as the next power of two: abi_lower_arg reads a copy when that passes the end
    int64_t size = 1;
    while (size < p->size) {
        size *= 2;
    }
    return abi_uint(size);
}

/**
 * The value of part p made of the fields in it, values[i] the value of fields[i]: a field that fills the part is the
 * value, moved to the other register file when it is in the other one; else each field is put in place in an
 * integer with shifts and ors, through the integer file for a float field, and the integer then moved to the float
 * file when p is a float part. A float part no field fills alone is 8 bytes, as no float is under 4 bytes
 */
static lir_operand_t *abi_pack(closure_t *c, linked_t *list, abi_part_t *p, abi_field_t *fields,
                               lir_operand_t **values, int n) {
    int alone;
    if (abi_alone(p, fields, n, &alone)) {
        type_t t = fields[alone].type;
        type_t pt = abi_part_type(p, &t);
        bool same = is_float(t.map_imm_kind) == p->is_float;
        lir_operand_t *v = values[alone];
        assert(v->assert_type == LIR_OPERAND_VAR);
        return same ? v : abi_op(c, list, LIR_OPCODE_BITCAST, v, NULL, pt);
    }

    assert(!p->is_float || p->size == 8);
    type_t word = type_kind_new(TYPE_UINT64);
    lir_operand_t *acc = NULL;
    for (int i = 0; i < n; ++i) {
        abi_field_t *f = &fields[i];
        int64_t size = (int64_t) f->type.storage_size;
        if (f->offset < p->offset || f->offset >= p->offset + p->size) {
            continue;
        }
        assert(f->offset + size <= p->offset + p->size);
        int64_t shift = (f->offset - p->offset) * 8;
        lir_operand_t *v = values[i];
        assert(v->assert_type == LIR_OPERAND_VAR);
        if (is_float(f->type.map_imm_kind)) {
            v = abi_op(c, list, LIR_OPCODE_BITCAST, v, NULL, abi_uint(size));
        }
        if (size < 8) {
            v = abi_op(c, list, LIR_OPCODE_UEXT, v, NULL, word);
        }
        if (shift) {
            v = abi_op(c, list, LIR_OPCODE_USHL, v, int_operand(shift), word);
        }
        acc = acc ? abi_op(c, list, LIR_OPCODE_OR, acc, v, word) : v;
    }
    assert(acc);
    if (!p->is_float) {
        return acc;
    }
    return abi_op(c, list, LIR_OPCODE_BITCAST, acc, NULL, abi_part_type(p, NULL));
}

/**
 * The fields in part p out of v, the value its register carries: vars[i] the var of fields[i]. The reverse of
 * abi_pack. Returns the var the register is moved to
 */
static lir_operand_t *abi_unpack(closure_t *c, linked_t *list, abi_part_t *p, abi_field_t *fields,
                                 lir_operand_t **vars, int n) {
    int alone;
    if (abi_alone(p, fields, n, &alone)) {
        type_t t = fields[alone].type;
        if (is_float(t.map_imm_kind) == p->is_float) {
            return vars[alone];
        }
        lir_operand_t *v = temp_var_operand(c->module, abi_part_type(p, &t));
        linked_push(list, lir_op_new(LIR_OPCODE_BITCAST, v, NULL, vars[alone]));
        return v;
    }

    assert(!p->is_float || p->size == 8);
    lir_operand_t *v = temp_var_operand(c->module, abi_part_type(p, NULL));
    lir_operand_t *w = v;
    if (p->is_float) {
        w = abi_op(c, list, LIR_OPCODE_BITCAST, v, NULL, abi_uint(8));
    }
    int64_t width = (int64_t) lir_operand_type(w).storage_size;
    for (int i = 0; i < n; ++i) {
        abi_field_t *f = &fields[i];
        int64_t size = (int64_t) f->type.storage_size;
        if (f->offset < p->offset || f->offset >= p->offset + p->size) {
            continue;
        }
        assert(f->offset + size <= p->offset + p->size);
        int64_t shift = (f->offset - p->offset) * 8;
        lir_operand_t *x = shift ? abi_op(c, list, LIR_OPCODE_USHR, w, int_operand(shift), lir_operand_type(w)) : w;
        if (!is_float(f->type.map_imm_kind)) {
            linked_push(list, lir_op_new(size < width ? LIR_OPCODE_TRUNC : LIR_OPCODE_MOVE, x, NULL, vars[i]));
            continue;
        }
        if (size < width) {
            x = abi_op(c, list, LIR_OPCODE_TRUNC, x, NULL, abi_uint(size));
        }
        linked_push(list, lir_op_new(LIR_OPCODE_BITCAST, x, NULL, vars[i]));
    }
    return v;
}

// the fields a RETURN gives made into the values of its registers, in its second operand
static void abi_coerce_return(closure_t *c, linked_t *list, linked_node *node) {
    lir_op_t *op = node->value;
    abi_parts_t parts;
    bool in_regs = abi_parts(*op->exploded, &parts);
    assert(in_regs);
    abi_field_t fields[ABI_FIELDS_MAX];
    int n = abi_fields(*op->exploded, fields);
    slice_t *values = op->second->value;
    assert(values->count == n);

    linked_t *ops = linked_new();
    slice_t *part_values = slice_new();
    for (int i = 0; i < parts.count; ++i) {
        slice_push(part_values, abi_pack(c, ops, &parts.parts[i], fields, (lir_operand_t **) values->take, n));
    }
    for (linked_node *n = ops->front; n != ops->rear; n = n->succ) {
        linked_insert_before(list, node, n->value);
    }
    op->first = NULL;
    op->second = lir_reset_operand(operand_new(LIR_OPERAND_ARGS, part_values), LIR_FLAG_SECOND);
}

// the fields a CALL gives taken out of the values of its registers, which it gives instead
static void abi_coerce_call(closure_t *c, linked_t *list, linked_node *node) {
    lir_op_t *op = node->value;
    abi_parts_t parts;
    bool in_regs = abi_parts(*op->exploded, &parts);
    assert(in_regs);
    abi_field_t fields[ABI_FIELDS_MAX];
    int n = abi_fields(*op->exploded, fields);
    slice_t *vars = op->output->value;
    assert(vars->count == n);
    lir_operand_t *field_vars[ABI_FIELDS_MAX];
    for (int i = 0; i < n; ++i) {
        field_vars[i] = operand_new(LIR_OPERAND_VAR, vars->take[i]);
    }

    linked_t *ops = linked_new();
    slice_t *part_vars = slice_new();
    for (int i = 0; i < parts.count; ++i) {
        lir_operand_t *v = abi_unpack(c, ops, &parts.parts[i], fields, field_vars, n);
        slice_push(part_vars, v->value);
    }
    linked_node *at = node;
    for (linked_node *n = ops->front; n != ops->rear; n = n->succ) {
        at = linked_insert_after(list, at, n->value);
    }
    op->output = lir_reset_operand(operand_new(LIR_OPERAND_VARS, part_vars), LIR_FLAG_OUTPUT);
}

void abi_coerce(closure_t *c) {
    for (int i = 0; i < c->blocks->count; ++i) {
        basic_block_t *block = c->blocks->take[i];
        linked_t *list = block->operations;
        for (linked_node *node = list->front; node != list->rear; node = node->succ) {
            // an asm body has no sroa before lower: its aggregates are taken apart here
            abi_explode_op(c, list, node);
            lir_op_t *op = node->value;
            if (!op->exploded) {
                continue;
            }
            if (op->code == LIR_OPCODE_RETURN) {
                abi_coerce_return(c, list, node);
            } else {
                abi_coerce_call(c, list, node);
            }
        }
    }
}

static reg_t *abi_part_reg(abi_part_t *p, type_kind kind, abi_regs_t *regs) {
    uint8_t index = p->is_float ? regs->floats[regs->nf++] : regs->ints[regs->ni++];
    return reg_select(index, kind);
}

void abi_lower_arg(closure_t *c, linked_t *list, type_t t, lir_operand_t *ptr, abi_regs_t *regs, slice_t *use_vars) {
    abi_parts_t parts;
    bool in_regs = abi_parts(t, &parts);
    assert(in_regs);
    type_t types[ABI_PARTS_MAX];
    bool past_end = false;
    for (int i = 0; i < parts.count; ++i) {
        types[i] = abi_part_memory_type(t, &parts.parts[i]);
        past_end |= parts.parts[i].offset + (int64_t) types[i].storage_size > (int64_t) t.storage_size;
    }
    // a load that passes the end of the aggregate reads a copy of it in a slot of whole 8 bytes, as clang's coerced
    // load copies to a temporary as large as the type it loads
    if (past_end) {
        lir_operand_t *copy = lower_temp_var_operand(c, list, t);
        linked_concat(list, lir_memory_mov_type(c->module, t, copy, ptr));
        ptr = copy;
    }
    for (int i = 0; i < parts.count; ++i) {
        abi_part_t *p = &parts.parts[i];
        type_t pt = types[i];
        lir_operand_t *temp = lower_temp_var_with_hint(c, list, pt, abi_part_reg(p, pt.map_imm_kind, regs));
        linked_push(list, lir_op_call_arg_move(temp, abi_memory(ptr, p->offset, pt)));
        slice_push(use_vars, temp->value);
    }
}

void abi_lower_param(closure_t *c, linked_t *list, type_t t, lir_operand_t *dst, abi_regs_t *regs) {
    abi_parts_t parts;
    bool in_regs = abi_parts(t, &parts);
    assert(in_regs);
    for (int i = 0; i < parts.count; ++i) {
        abi_part_t *p = &parts.parts[i];
        type_t pt = abi_part_memory_type(t, p);
        reg_t *reg = abi_part_reg(p, pt.map_imm_kind, regs);
        linked_push(list, lir_op_move(abi_memory(dst, p->offset, pt), operand_new(LIR_OPERAND_REG, reg)));
    }
}

void abi_lower_return(closure_t *c, lir_op_t *op, linked_t *list, abi_regs_t regs) {
    abi_parts_t parts;
    abi_parts(*op->exploded, &parts);
    slice_t *values = op->second->value;
    assert(values->count == parts.count);
    for (int i = 0; i < parts.count; ++i) {
        lir_operand_t *v = values->take[i];
        reg_t *reg = abi_part_reg(&parts.parts[i], lir_operand_type(v).map_imm_kind, &regs);
        linked_push(list, lir_op_move(operand_new(LIR_OPERAND_REG, reg), v));
    }
    op->second = NULL;
    linked_push(list, op);
}

void abi_lower_call_result(closure_t *c, lir_op_t *op, linked_t *list, abi_regs_t result_regs) {
    abi_parts_t parts;
    abi_parts(*op->exploded, &parts);
    slice_t *vars = op->output->value;
    assert(vars->count == parts.count);
    slice_t *regs = slice_new();
    for (int i = 0; i < parts.count; ++i) {
        lir_var_t *v = vars->take[i];
        slice_push(regs, abi_part_reg(&parts.parts[i], v->type.map_imm_kind, &result_regs));
    }
    // the call writes every register of the result before the moves read one
    op->output = parts.count ? lir_reset_operand(operand_new(LIR_OPERAND_REGS, regs), LIR_FLAG_OUTPUT) : NULL;
    linked_push(list, op);
    for (int i = 0; i < parts.count; ++i) {
        linked_push(list, lir_op_move(operand_new(LIR_OPERAND_VAR, vars->take[i]),
                                      operand_new(LIR_OPERAND_REG, regs->take[i])));
    }
}
