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
    c->const_table = table_new();
    c->entry = NULL;
    c->var_defs = slice_new();
    c->blocks = slice_new(); // basic_block_t

    c->ret_targets = stack_new();
    c->ret_labels = stack_new();
    c->continue_labels = stack_new();
    c->break_labels = stack_new();
    c->defer_scopes = stack_new();

    c->var_ids = table_new();
    c->var_count = 0;

    c->match_has_ret = table_new();


    // 在需要使用的时候再初始化
    //    c->closure_vars = slice_new();
    //    c->closure_var_table = table_new();

    c->stack_offset = 0;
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

asm_global_symbol_t *closure_symbol_new(closure_t *c, char *key, bool is_vtable) {
    asm_global_symbol_t *symbol = NEW(asm_global_symbol_t);
    symbol->name = mallocz(strlen(c->module->label_prefix) + 32);
    symbol->const_key = key;
    symbol->is_vtable = is_vtable;
    symbol->is_literal = !is_vtable;
    symbol->const_names = c->module->var_unique_count;
    slice_push(c->asm_symbols, symbol);
    table_set(c->const_table, key, symbol);
    return symbol;
}

void closure_symbols_merge(module_t *m, closure_t *c, int first, int last) {
    int made = 0;
    slice_t *symbols = slice_new();
    SLICE_FOR(c->asm_symbols) {
        asm_global_symbol_t *symbol = SLICE_VALUE(c->asm_symbols);
        char *key = symbol->const_key;
        if (!key) {
            slice_push(symbols, symbol);
            continue;
        }

        asm_global_symbol_t *known = table_get(m->global_symbol_table, key);
        if (known) {
            strcpy(symbol->name, known->name);
            continue;
        }
        int number = m->var_unique_count + (symbol->const_names - first) + made++;
        strcpy(symbol->name, ident_with_count(m->label_prefix, symbol->is_vtable ? "vtable" : "g", number));
        if (!symbol->is_vtable) {
            symbol_table_set_raw_string(m, symbol->name, type_kind_new(TYPE_RAW_STRING), symbol->const_strlen);
        }
        symbol->const_key = NULL;
        table_set(m->global_symbol_table, key, symbol);
        slice_push(symbols, symbol);
    }
    c->asm_symbols = symbols;
    m->var_unique_count += last - first + made;
}

uint32_t lir_var_number(closure_t *c, lir_var_t *var) {
    var->id = (uint32_t) table_count(c->var_ids, var->ident);
    if (!var->id) {
        var->id = ++c->var_count;
        table_set(c->var_ids, var->ident, (void *) (intptr_t) var->id);
    }
    return var->id;
}

op_index_t *op_index_new(closure_t *c) {
    op_index_t *x = NEW(op_index_t);
    x->c = c;
    return x;
}

void op_index_build(op_index_t *x, lir_op_t **ops, const bool *dead, int n, bool nops) {
    closure_t *c = x->c;
    x->ops = ops;
    slice_t *vars = slice_new();
    // the var of each name and the place of its op, in the order of the ops
    struct {
        uint32_t *var;
        uint32_t *at;
        uint32_t cap;
    } op_names = {0};
    uint32_t names = 0;
    for (int i = 0; i < n; ++i) {
        if (dead && dead[i]) {
            continue;
        }
        lir_op_vars(ops[i], LIR_VAR_ANY, vars);
        bool params = ops[i]->code == LIR_OPCODE_FN_BEGIN;
        if (names + (uint32_t) vars->count > op_names.cap) {
            op_names.cap = (names + vars->count) * 2 + 1024;
            op_names.var = realloc(op_names.var, op_names.cap * sizeof(uint32_t));
            op_names.at = realloc(op_names.at, op_names.cap * sizeof(uint32_t));
        }
        for (int k = 0; k < vars->count; ++k) {
            uint32_t id = lir_var_id(c, vars->take[k]);
            if (!params) {
                op_names.var[names] = id;
                op_names.at[names++] = i;
            }
        }
    }

    // every var of the ops has its number now
    x->vars_count = c->var_count + 1;
    if (x->vars_count > x->vars_cap) {
        x->vars_cap = x->vars_count;
        x->vars = calloc(x->vars_cap, sizeof(var_ops_t));
    } else {
        memset(x->vars, 0, x->vars_count * sizeof(var_ops_t));
    }

    // the ops of each var: how many, then where its range starts, then the places. Until the ranges are known `uses` is
    // the last op that named it, + 1
    uint32_t places = 0;
    for (uint32_t k = 0; k < names; ++k) {
        var_ops_t *v = &x->vars[op_names.var[k]];
        v->names++;
        if (v->uses == op_names.at[k] + 1) {
            op_names.var[k] = 0; // a var the op names again
            continue;
        }
        v->uses = op_names.at[k] + 1;
        v->uses_end++;
        places++;
    }
    if (places > x->places_cap) {
        x->places_cap = places;
        x->places = malloc(places * sizeof(uint32_t));
    }
    uint32_t start = 0;
    for (uint32_t id = 1; id < x->vars_count; ++id) {
        var_ops_t *v = &x->vars[id];
        uint32_t count = v->uses_end;
        v->uses = v->uses_end = start;
        start += count;
    }
    for (uint32_t k = 0; k < names; ++k) {
        if (op_names.var[k]) {
            x->places[x->vars[op_names.var[k]].uses_end++] = op_names.at[k];
        }
    }

    for (int i = 0; i < n; ++i) {
        lir_op_t *op = ops[i];
        if ((dead && dead[i]) || !op->output) {
            continue;
        }
        if (op->code == LIR_OPCODE_FN_BEGIN && op->output->assert_type == LIR_OPERAND_PARAMS) {
            slice_t *params = op->output->value;
            for (int k = 0; k < params->count; ++k) {
                x->vars[lir_var_id(c, params->take[k])].params++;
            }
        } else if (op->output->assert_type == LIR_OPERAND_VAR && (nops || op->code != LIR_OPCODE_NOP)) {
            var_ops_t *v = &x->vars[lir_var_id(c, op->output->value)];
            v->defs++;
            v->def = i + 1;
        }
    }
}

derived_t *derived_new(closure_t *c) {
    derived_t *d = NEW(derived_t);
    d->at = var_map_new(c);
    return d;
}

void derived_start(derived_t *d, lir_var_t *root) {
    for (int i = 0; i < d->count; ++i) {
        d->at->at[d->ids[i]] = NULL;
    }
    d->count = 0;
    derived_add(d, root, 0);
}

void derived_add(derived_t *d, lir_var_t *var, int64_t offset) {
    var_map_set(d->at, var, (void *) (intptr_t) (offset * 2 + 1));
    if (d->count == d->cap) {
        d->cap = d->cap * 2 + 8;
        d->ids = realloc(d->ids, d->cap * sizeof(uint32_t));
    }
    d->ids[d->count++] = lir_var_id(d->at->c, var);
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
        lir_operand_t *data = temp_var_operand(m, type_kind_new(BUILD_ARCH == ARCH_RISCV64 ? TYPE_FLOAT64 : TYPE_U8X16));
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

// so many stores are looked at together at most, and so many bytes around them
#define ZERO_MERGE_OPS 512
#define ZERO_MERGE_BYTES 32768

// where op stores an integer constant, NULL for any other op
static lir_indirect_addr_t *const_store(lir_op_t *op, bool *zero) {
    if ((op->code != LIR_OPCODE_CLV && op->code != LIR_OPCODE_MOVE) || op->output->assert_type != LIR_OPERAND_INDIRECT_ADDR) {
        return NULL;
    }
    lir_indirect_addr_t *addr = op->output->value;
    if (addr->index || addr->base->assert_type != LIR_OPERAND_VAR || addr->type.storage_size > QWORD) {
        return NULL;
    }
    *zero = op->code == LIR_OPCODE_CLV;
    if (op->code == LIR_OPCODE_MOVE) {
        lir_imm_t *imm = op->first->value;
        if (op->first->assert_type != LIR_OPERAND_IMM || !(is_integer_or_anyptr(imm->kind) || imm->kind == TYPE_BOOL)) {
            return NULL;
        }
        *zero = imm->kind == TYPE_BOOL ? !imm->bool_value : imm->uint_value == 0;
    }
    return addr;
}

// ops[from, to) are stores of constants to one base, [low, high) the bytes they write. Pushes them with the zeros that lie
// 16 bytes or more side by side written first, 16 bytes at a time, and returns where it stopped: before a zero that goes
// where one of the stores before it wrote something else.
static int merge_zero_window(closure_t *c, linked_t *operations, lir_op_t **ops, int from, int to, int64_t low, int64_t high) {
    enum { ZERO = 1, OTHER = 2 }; // what was written to a byte so far
    uint8_t *bytes = calloc(high - low, 1);
    int end = from;
    for (; end < to; ++end) {
        bool zero;
        lir_indirect_addr_t *addr = const_store(ops[end], &zero);
        uint8_t *at = bytes + (addr->offset - low);
        bool over = false;
        for (int64_t k = 0; k < (int64_t) addr->type.storage_size; ++k) {
            over = over || (at[k] & OTHER);
        }
        if (zero && over) {
            break;
        }
        for (int64_t k = 0; k < (int64_t) addr->type.storage_size; ++k) {
            at[k] |= zero ? ZERO : OTHER;
        }
    }

    lir_operand_t *base = ((lir_indirect_addr_t *) ops[from]->output->value)->base;
    lir_operand_t *none = NULL; // a vector register with nothing in it
    for (int64_t i = 0; i < high - low; ++i) {
        int64_t start = i;
        while (i < high - low && (bytes[i] & ZERO)) {
            i++;
        }
        if (i - start < OWORD) {
            continue;
        }
        if (!none) {
            none = temp_var_operand(c->module, type_kind_new(TYPE_U8X16));
            linked_push(operations, lir_op_with_pos(LIR_OPCODE_CLR, NULL, NULL, none, ops[from]->line, ops[from]->column));
        }
        for (int64_t o = start; o < i; o += OWORD) {
            // the last one ends where the zeros do
            int64_t offset = low + (o + OWORD <= i ? o : i - OWORD);
            lir_operand_t *dst = indirect_addr_operand(c->module, type_kind_new(TYPE_U8X16), base, offset);
            linked_push(operations,
                        lir_op_with_pos(LIR_OPCODE_VSTORE, none, NULL, dst, ops[from]->line, ops[from]->column));
        }
        memset(bytes + start, 0, i - start);
    }

    for (int k = from; k < end; ++k) {
        bool zero;
        lir_indirect_addr_t *addr = const_store(ops[k], &zero);
        if (!zero || (bytes[addr->offset - low] & ZERO)) {
            linked_push(operations, ops[k]);
        }
    }
    free(bytes);
    return end;
}

void lir_merge_zero_stores(closure_t *c, basic_block_t *block) {
    int n;
    lir_op_t **ops = lir_op_array(block->operations, &n);
    linked_t *operations = linked_new();
    int i = 0;
    while (i < n) {
        bool zero;
        lir_indirect_addr_t *first = const_store(ops[i], &zero);
        if (!first) {
            linked_push(operations, ops[i++]);
            continue;
        }

        int64_t low = first->offset, high = low, zeros = 0;
        int end = i;
        for (; end < n && end - i < ZERO_MERGE_OPS; ++end) {
            lir_indirect_addr_t *addr = const_store(ops[end], &zero);
            if (!addr || !lir_operand_equal(addr->base, first->base)) {
                break;
            }
            int64_t from = addr->offset < low ? addr->offset : low;
            int64_t to = addr->offset + (int64_t) addr->type.storage_size;
            to = to > high ? to : high;
            if (to - from > ZERO_MERGE_BYTES) {
                break;
            }
            low = from;
            high = to;
            zeros += zero ? (int64_t) addr->type.storage_size : 0;
        }
        if (zeros >= OWORD) {
            i = merge_zero_window(c, operations, ops, i, end, low, high);
            continue;
        }
        while (i < end) {
            linked_push(operations, ops[i++]);
        }
    }
    free(ops);
    block->operations = operations;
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

void lir_zero_calls(closure_t *c) {
    LINKED_FOR(c->operations) {
        lir_op_t *op = LINKED_VALUE();
        if (op->code != LIR_OPCODE_CLV || op->output->assert_type != LIR_OPERAND_INDIRECT_ADDR) {
            continue;
        }
        int64_t size = ((lir_indirect_addr_t *) op->output->value)->type.storage_size;
        if (size <= LIR_ZERO_INLINE_MAX) {
            continue;
        }
        lir_operand_t *start = temp_var_operand(c->module, type_kind_new(TYPE_ANYPTR));
        lir_op_t *lea = lir_op_lea(start, op->output);
        lea->line = op->line;
        lea->column = op->column;
        linked_insert_before(c->operations, node, lea);
        lir_op_t *call = lir_rtcall(RT_CALL_MEMSET, NULL, 3, start, int_operand(0), int_operand(size));
        call->line = op->line;
        call->column = op->column;
        node->value = call;
    }
}
