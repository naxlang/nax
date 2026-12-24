#include "lir.h"
#include "utils/stack.h"


closure_t *lir_closure_new(ast_fndef_t *fndef) {
    closure_t *c = NEW(closure_t);

    if (fndef->linkid) {
        c->linkident = fndef->linkid;
    } else {
        c->linkident = fndef->symbol_name;
    }

    c->operations = linked_new();
    c->text_count = 0;
    c->asm_operations = slice_new();
    c->asm_build_temps = slice_new();
    c->asm_symbols = slice_new();
    c->local_imm_table = table_new();
    c->entry = NULL;
    c->var_defs = slice_new();
    c->blocks = slice_new(); // basic_block_t

    c->ret_targets = stack_new();
    c->ret_labels = stack_new();
    c->continue_labels = stack_new();
    c->break_labels = stack_new();
    c->defer_scopes = stack_new();

    c->ssa_globals = slice_new();
    c->ssa_globals_table = table_new();
    c->ssa_var_blocks = table_new();
    c->ssa_var_block_exists = table_new();

    c->match_has_ret = table_new();

    c->interval_table = table_new();

    // 在需要使用的时候再初始化
    //    c->closure_vars = slice_new();
    //    c->closure_var_table = table_new();

    c->stack_offset = 0;
    c->stack_vars = slice_new();
    c->loop_count = 0;
    c->loop_ends = slice_new();
    c->loop_headers = slice_new();

    c->interval_count = alloc_reg_count() + 1;

    fndef->closure = c;
    c->fndef = fndef;

    c->stack_gc_bits = bitmap_new(1024);
    c->stack_aggs = slice_new();
    c->stack_pins = table_new();
    c->callee_saved = slice_new();
    return c;
}

lir_operand_t *lir_reg_operand(uint8_t index, type_t t) {
    reg_t *reg = reg_select(index, t.map_imm_kind);
    assert(reg);
    return operand_new(LIR_OPERAND_REG, reg);
}

// a copy larger than this becomes one LIR_OPCODE_MEMCPY that the native stage expands, a smaller one stays a move per word
#define LIR_MEMCPY_INLINE_LIMIT 64

// the address o holds in a var: a memory operand or a stack slot is moved to one first.
// 1. 提前进行提取(indirect_addr -> var)，避免后续进行 indirect_addr_operand 时产生垃圾重复指令
// 2. lower 阶段，env values 产生的 indirect_addr 导致更严重的问题，indirect_addr_operand 中使用的 OP_PUSH 指令异常
//    lower 阶段 OP_PUSH 宏不生效。
static lir_operand_t *mov_base(module_t *m, linked_t *result, lir_operand_t *o) {
    if (o->assert_type != LIR_OPERAND_INDIRECT_ADDR && o->assert_type != LIR_OPERAND_STACK) {
        return o;
    }
    lir_operand_t *temp = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
    linked_push(result, lir_op_move(temp, o));
    return temp;
}

linked_t *lir_memory_mov(module_t *m, uint64_t size, lir_operand_t *dst, lir_operand_t *src) {
    linked_t *result = linked_new();
    dst = mov_base(m, result, dst);
    src = mov_base(m, result, src);

    if (size > LIR_MEMCPY_INLINE_LIMIT) {
        // MEMCPY takes both addresses in registers
        if (dst->assert_type != LIR_OPERAND_VAR && dst->assert_type != LIR_OPERAND_REG) {
            lir_operand_t *temp = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
            linked_push(result, lir_op_move(temp, dst));
            dst = temp;
        }
        if (src->assert_type != LIR_OPERAND_VAR && src->assert_type != LIR_OPERAND_REG) {
            lir_operand_t *temp = temp_var_operand(m, type_kind_new(TYPE_ANYPTR));
            linked_push(result, lir_op_move(temp, src));
            src = temp;
        }
        slice_t *inputs = slice_new();
        slice_push(inputs, dst);
        slice_push(inputs, src);
        if (size > LIR_MEMCPY_UNROLL_MAX) {
            lir_operand_t *count = temp_var_operand(m, type_kind_new(TYPE_UINT64));
            linked_push(result, lir_op_move(count, int_operand(size / lir_memcpy_step())));
            slice_push(inputs, count);
        }
        lir_operand_t *data = temp_var_operand(m, type_kind_new(BUILD_ARCH == ARCH_RISCV64 ? TYPE_FLOAT64 : TYPE_V128));
        linked_push(result, lir_op_memcpy(inputs, data, size));
        return result;
    }

    uint64_t remind = size;
    uint64_t offset = 0;
    while (remind > 0) {
        uint64_t count = 0;
        uint64_t item_size = 0; // unit byte
        type_kind kind;
        if (remind >= QWORD) {
            kind = TYPE_UINT64;
            item_size = QWORD;
        } else if (remind >= DWORD) {
            kind = TYPE_UINT32;
            item_size = DWORD;
        } else if (remind >= WORD) {
            kind = TYPE_UINT16;
            item_size = WORD;
        } else {
            kind = TYPE_UINT8;
            item_size = BYTE;
        }

        count = remind / item_size;
        for (int i = 0; i < count; ++i) {
            lir_operand_t *temp_var = temp_var_operand(m, type_kind_new(kind));
            lir_operand_t *temp_src = indirect_addr_operand(m, type_kind_new(kind), src, offset);
            lir_operand_t *temp_dst = indirect_addr_operand(m, type_kind_new(kind), dst, offset);
            linked_push(result, lir_op_move(temp_var, temp_src));
            linked_push(result, lir_op_move(temp_dst, temp_var));
            offset += item_size;
        }

        remind -= count * item_size;
    }

    return result;
}

// the scalar fields of a value: lead[o] = 1 + the index in kinds of the field that starts at byte o. A field takes a
// byte at least, so there are at most LIR_MEMCPY_INLINE_LIMIT
typedef struct {
    uint8_t lead[LIR_MEMCPY_INLINE_LIMIT + QWORD];
    type_t kinds[LIR_MEMCPY_INLINE_LIMIT];
    int nkinds;
    int64_t size;
} mov_fields_t;

static bool mov_field(type_t t, int64_t base, void *ctx) {
    mov_fields_t *f = ctx;
    assert(base + (int64_t) t.storage_size <= f->size);
    if (t.storage_kind != STORAGE_KIND_IND) {
        uint64_t n = t.storage_size;
        if (n != 1 && n != 2 && n != 4 && n != 8) {
            return false;
        }
        f->kinds[f->nkinds] = t;
        f->lead[base] = (uint8_t) (++f->nkinds);
        return true;
    }
    // a header of words (string, vec, ...): word fields
    if (t.storage_size % QWORD != 0 || base % QWORD != 0) {
        return false;
    }
    for (uint64_t i = 0; i < t.storage_size; i += QWORD) {
        if (!mov_field(type_kind_new(TYPE_UINT64), base + (int64_t) i, f)) {
            return false;
        }
    }
    return true;
}

// the scalar fields of t, a value of at most LIR_MEMCPY_INLINE_LIMIT bytes. false for a layout it does not know
static bool mov_fields(type_t t, mov_fields_t *f) {
    *f = (mov_fields_t) {.size = (int64_t) t.storage_size};
    return type_each_field(t, 0, mov_field, f);
}

// the type the word at w of the fields mov_fields found moves in: the field when it is the only one in the word, starts
// it and is narrower (the rest is padding), else u64
static type_t mov_word(mov_fields_t *f, uint64_t w) {
    int fields = 0;
    for (uint64_t i = w; i < w + QWORD; ++i) {
        fields += f->lead[i] ? 1 : 0;
    }
    if (fields == 1 && f->lead[w] && f->kinds[f->lead[w] - 1].storage_size < QWORD) {
        return f->kinds[f->lead[w] - 1];
    }
    return type_kind_new(TYPE_UINT64);
}

/**
 * The type to load the word at offset w of a value of type t (at most 16 bytes, handed over in registers) in: an
 * integer as wide as the field of the word when it is the only one and starts the word (the rest is padding), else
 * u64. Each load is then as wide as the store that wrote its field.
 */
type_t lir_word_type(type_t t, uint64_t w) {
    assert(t.storage_size <= 16 && w <= QWORD);
    mov_fields_t f;
    if (!mov_fields(t, &f)) {
        return type_kind_new(TYPE_UINT64);
    }
    // an integer of the width: the word goes to a general register, a float field too
    return type_kind_new(uint_kind_of((int64_t) mov_word(&f, w).storage_size));
}

/**
 * lir_memory_mov of a value of type t. A word that holds one field narrower than it, at its start, and padding (the
 * bool of `{bool, u64}`) moves in the width of that field: a load as wide as the store that wrote it is forwarded the
 * value, a wider one waits for the store to reach the cache, and agg_opt splits the copy into the field it is.
 */
linked_t *lir_memory_mov_type(module_t *m, type_t t, lir_operand_t *dst, lir_operand_t *src) {
    uint64_t size = t.storage_size;
    mov_fields_t f;
    if (size > LIR_MEMCPY_INLINE_LIMIT || size % QWORD != 0 || !mov_fields(t, &f)) {
        return lir_memory_mov(m, size, dst, src);
    }
    bool plain = true;
    for (uint64_t w = 0; w < size && plain; w += QWORD) {
        plain = mov_word(&f, w).storage_size == QWORD;
    }
    if (plain) {
        return lir_memory_mov(m, size, dst, src);
    }

    linked_t *result = linked_new();
    dst = mov_base(m, result, dst);
    src = mov_base(m, result, src);
    for (uint64_t w = 0; w < size; w += QWORD) {
        type_t kind = mov_word(&f, w);
        lir_operand_t *temp_var = temp_var_operand(m, kind);
        linked_push(result, lir_op_move(temp_var, indirect_addr_operand(m, kind, src, w)));
        linked_push(result, lir_op_move(indirect_addr_operand(m, kind, dst, w), temp_var));
    }
    return result;
}

lir_op_t **lir_op_array(linked_t *operations, int *n) {
    lir_op_t **ops = calloc(operations->count + 1, sizeof(lir_op_t *));
    int i = 0;
    LINKED_FOR(operations) {
        ops[i++] = LINKED_VALUE();
    }
    *n = i;
    return ops;
}

bool *lir_loop_spans(lir_op_t **ops, bool *dead, int n) {
    bool *marks = calloc(n + 1, sizeof(bool));
    table_t *pos = table_new();
    for (int i = 0; i < n; ++i) {
        if ((!dead || !dead[i]) && ops[i]->code == LIR_OPCODE_LABEL) {
            table_set(pos, ((lir_symbol_label_t *) ops[i]->output->value)->ident, (void *) (intptr_t) (i + 1));
        }
    }
    for (int i = 0; i < n; ++i) {
        lir_op_t *op = ops[i];
        if ((dead && dead[i]) || op->code == LIR_OPCODE_LABEL || !op->output ||
            op->output->assert_type != LIR_OPERAND_SYMBOL_LABEL) {
            continue;
        }
        char *ident = ((lir_symbol_label_t *) op->output->value)->ident;
        for (int k = (int) (intptr_t) table_get(pos, ident) - 1; k >= 0 && k <= i; ++k) {
            marks[k] = true;
        }
    }
    table_free(pos);
    return marks;
}
