#ifndef NAX_SRC_RTYPE_H_
#define NAX_SRC_RTYPE_H_

#include <inttypes.h>

#include "src/symbol/symbol.h"
#include "utils/custom_links.h"
#include "utils/type.h"

static inline int64_t rtype_builtin_gc_bits(int64_t gc_bits_offset, int64_t *offset, type_t t);

static inline int64_t rtype_array_gc_bits(int64_t gc_bits_offset, int64_t *offset, type_array_t *t);

static int64_t rtype_struct_gc_bits(int64_t gc_bits_offset, int64_t *offset, type_struct_t *t);

static inline int64_t rtype_tuple_gc_bits(int64_t gc_bits_offset, int64_t *offset, type_tuple_t *t);

static inline int64_t rtype_union_gc_bits(int64_t gc_bits_offset, int64_t *offset, int64_t union_size);

static inline int64_t rtype_tagged_union_gc_bits(int64_t gc_bits_offset, int64_t *offset, int64_t tagged_union_size);

static inline rtype_t reflect_type(type_t t);

// the hash of a text that names the type, the text itself is never made
static inline int64_t type_hash(type_t t) {
    if (t.kind == TYPE_FN && t.fn->env) return hash_string(t.fn->env->ident);
    if (t.ident_kind == TYPE_IDENT_DEF || t.ident_kind == TYPE_IDENT_INTERFACE || t.ident_kind == TYPE_IDENT_UNKNOWN) { // 存在 ident 优先基于 ident 计算 hash, 而不是递归解析
        assert(t.ident);
        // TODO param? hash TODO TODO
        if (t.args == NULL || t.args->length == 0) {
            return hash_string(t.ident);
        }

        // t.ident.param1.param2
        uint32_t hash = hash_append(HASH_INIT, t.ident);
        for (int i = 0; i < t.args->length; ++i) {
            type_t *arg = ct_list_value(t.args, i);
            hash = hash_append_int(hash_append(hash, "."), type_hash(*arg));
        }
        return hash;
    }

    if (is_origin_kind(t.kind)) {
        return hash_string(type_kind_str[t.kind]);
    }

    uint32_t hash = HASH_INIT;
    switch (t.kind) {
        case TYPE_REF:
            return hash_append_int(hash_append(hash, "ref."), type_hash(t.ptr->value_type));
        case TYPE_PTR:
            return hash_append_int(hash_append(hash, "ptr."), type_hash(t.ptr->value_type));
        case TYPE_VEC:
            return hash_append_int(hash_append(hash, "vec."), type_hash(t.vec->element_type));
        case TYPE_CHAN:
            return hash_append_int(hash_append(hash, "chan."), type_hash(t.chan->element_type));
        case TYPE_SET:
            return hash_append_int(hash_append(hash, "set."), type_hash(t.set->element_type));
        case TYPE_ARR:
            hash = hash_append_int(hash_append(hash, "arr."), t.array->length);
            return hash_append_int(hash_append(hash, "_"), type_hash(t.array->element_type));
        case TYPE_MAP:
            hash = hash_append_int(hash_append(hash, "map."), type_hash(t.map->key_type));
            return hash_append_int(hash_append(hash, "_"), type_hash(t.map->value_type));
        case TYPE_TUPLE:
            hash = hash_append(hash, "tuple");
            for (int i = 0; i < t.tuple->elements->length; ++i) {
                type_t *element_type = ct_list_value(t.tuple->elements, i);
                hash = hash_append_int(hash_append(hash, "."), type_hash(*element_type));
            }
            return hash;
        case TYPE_STRUCT:
            hash = hash_append(hash, "struct");
            if (t.ident) {
                return hash_append(hash, t.ident);
            }
            for (int i = 0; i < t.struct_->properties->length; ++i) {
                struct_property_t *p = ct_list_value(t.struct_->properties, i);
                hash = hash_append_int(hash_append(hash_append(hash, p->name), "."), type_hash(p->type));
            }
            return hash;
        case TYPE_FN:
            hash = hash_append(hash, t.fn->is_x ? "xfn." : "fn.");
            hash = hash_append_int(hash, type_hash(t.fn->return_type));
            for (int i = 0; i < t.fn->param_types->length; ++i) {
                type_t *param_type = ct_list_value(t.fn->param_types, i);
                hash = hash_append_int(hash_append(hash, "."), type_hash(*param_type));
            }
            return hash;
        case TYPE_UNION:
            hash = hash_append(hash, "union");
            for (int i = 0; i < t.union_->elements->length; ++i) {
                type_t *element_type = ct_list_value(t.union_->elements, i);
                hash = hash_append_int(hash_append(hash, "."), type_hash(*element_type));
            }
            return hash;
        case TYPE_TAGGED_UNION:
            hash = hash_append(hash, "tagged_union");
            for (int i = 0; i < t.tagged_union->elements->length; ++i) {
                tagged_union_element_t *element = ct_list_value(t.tagged_union->elements, i);
                hash = hash_append(hash_append(hash_append(hash, "."), element->tag), ".");
                hash = hash_append_int(hash, type_hash(element->type));
            }
            return hash;
        case TYPE_INTERFACE: // ident right
            hash = hash_append(hash, "interface");
            return t.ident ? hash_append(hash, t.ident) : hash;
        default:
            // 默认情况，返回基于类型种类的哈希 (string, anyptr, ..)
            return hash_string(type_kind_str[t.kind]);
    }
}

static inline rtype_t rtype_origin(type_t t) {
    rtype_t rtype = {
            .gc_heap_size = t.storage_size, // 单位 byte
            .hash = type_hash(t),
            .last_ptr = 0,
            .kind = t.kind,
            .hashes_offset = -1,
            .malloc_gc_bits_offset = -1,
    };

    if (rtype.gc_heap_size > 0) {
        rtype.malloc_gc_bits_offset = data_put(NULL, calc_gc_bits_size(rtype.gc_heap_size, POINTER_SIZE));
    }

    return rtype;
}

static inline rtype_t rtype_ptr(type_t t) {
    rtype_t rtype = {
            .gc_heap_size = sizeof(n_ptr_t),
            .hash = type_hash(t),
            .last_ptr = POINTER_SIZE,
            .kind = TYPE_PTR,
            .length = 1,
            .hashes_offset = data_put(NULL, sizeof(int64_t)),
            .malloc_gc_bits_offset = -1,
    };
    // 计算 gc_bits
    rtype.malloc_gc_bits_offset = data_put(NULL, calc_gc_bits_size(rtype.gc_heap_size, POINTER_SIZE));
    bitmap_set(CTDATA(rtype.malloc_gc_bits_offset), 0);

    ((int64_t *) CTDATA(rtype.hashes_offset))[0] = type_hash(t.ptr->value_type);

    return rtype;
}

static inline rtype_t rtype_anyptr(type_t t) {
    rtype_t rtype = {
            .gc_heap_size = sizeof(n_ptr_t),
            .hash = type_hash(t),
            .last_ptr = POINTER_SIZE,
            .kind = TYPE_ANYPTR,
            .hashes_offset = -1,
            .malloc_gc_bits_offset = -1,
    };

    // 计算 gc_bits, 在当前的设计中，anyptr 同样会被 gc 追踪
    rtype.malloc_gc_bits_offset = data_put(NULL, calc_gc_bits_size(rtype.gc_heap_size, POINTER_SIZE));
    bitmap_set(CTDATA(rtype.malloc_gc_bits_offset), 0);

    return rtype;
}


/**
 * hash = type_kind + element_type_hash
 * @param t
 * @return
 */
static inline rtype_t rtype_ref(type_t t) {
    rtype_t rtype = {
            .gc_heap_size = sizeof(n_ptr_t),
            .hash = type_hash(t),
            .last_ptr = POINTER_SIZE,
            .kind = TYPE_REF,
            .length = 1,
            .hashes_offset = data_put(NULL, sizeof(int64_t)),
            .malloc_gc_bits_offset = -1,
    };
    // 计算 gc_bits
    rtype.malloc_gc_bits_offset = data_put(NULL, calc_gc_bits_size(rtype.gc_heap_size, POINTER_SIZE));
    bitmap_set(CTDATA(rtype.malloc_gc_bits_offset), 0);
    ((int64_t *) CTDATA(rtype.hashes_offset))[0] = type_hash(t.ptr->value_type);
    return rtype;
}

/**
 * hash = type_kind
 * @param t
 * @return
 */
static inline rtype_t rtype_string(type_t t) {
    rtype_t rtype = {
            .gc_heap_size = sizeof(n_string_t),
            .hash = type_hash(t),
            .last_ptr = POINTER_SIZE,
            .kind = TYPE_STRING,
            .hashes_offset = -1,
            .malloc_gc_bits_offset = -1,
    };

    rtype.malloc_gc_bits_offset = data_put(NULL, calc_gc_bits_size(rtype.gc_heap_size, POINTER_SIZE));
    bitmap_set(CTDATA(rtype.malloc_gc_bits_offset), 0);

    return rtype;
}

/**
 * hash = type_kind + element_type_hash
 * @param t
 * @return
 */
static inline rtype_t rtype_vec(type_t t) {
    rtype_t rtype = {
            .gc_heap_size = sizeof(n_vec_t),
            .hash = type_hash(t),
            .last_ptr = POINTER_SIZE,
            .kind = TYPE_VEC,
            .length = 1,
            .hashes_offset = data_put(NULL, sizeof(int64_t)),
            .malloc_gc_bits_offset = -1,
    };

    // 计算 gc_bits
    rtype.malloc_gc_bits_offset = data_put(NULL, calc_gc_bits_size(rtype.gc_heap_size, POINTER_SIZE));
    bitmap_set(CTDATA(rtype.malloc_gc_bits_offset), 0);
    ((int64_t *) CTDATA(rtype.hashes_offset))[0] = type_hash(t.vec->element_type);

    return rtype;
}

static inline rtype_t rtype_chan(type_t t) {
    rtype_t rtype = {
            .gc_heap_size = sizeof(n_chan_t),
            .hash = type_hash(t),
            .last_ptr = POINTER_SIZE * 5,
            .kind = TYPE_CHAN,
            .length = 1,
            .hashes_offset = data_put(NULL, sizeof(int64_t)),
            .malloc_gc_bits_offset = -1,
    };

    // 计算 gc_bits
    rtype.malloc_gc_bits_offset = data_put(NULL, calc_gc_bits_size(rtype.gc_heap_size, POINTER_SIZE));

    bitmap_set(CTDATA(rtype.malloc_gc_bits_offset), 0);
    bitmap_set(CTDATA(rtype.malloc_gc_bits_offset), 1);
    bitmap_set(CTDATA(rtype.malloc_gc_bits_offset), 2);
    bitmap_set(CTDATA(rtype.malloc_gc_bits_offset), 3);
    bitmap_set(CTDATA(rtype.malloc_gc_bits_offset), 4);

    ((int64_t *) CTDATA(rtype.hashes_offset))[0] = type_hash(t.chan->element_type);

    return rtype;
}

/**
 * hash = type_kind + count + element_type_hash
 * @param t
 * @return
 */
static inline rtype_t rtype_array(type_t t) {
    int64_t element_size = t.array->element_type.storage_size;

    rtype_t rtype = {
            .gc_heap_size = element_size * t.array->length,
            .hash = type_hash(t),
            .kind = TYPE_ARR,
            .length = t.array->length, // array length 特殊占用
            .hashes_offset = data_put(NULL, sizeof(int64_t)),
            .malloc_gc_bits_offset = -1,
    };

    rtype.malloc_gc_bits_offset = data_put(NULL, calc_gc_bits_size(rtype.gc_heap_size, POINTER_SIZE));

    int64_t offset = 0;
    rtype.last_ptr = rtype_array_gc_bits(rtype.malloc_gc_bits_offset, &offset, t.array);

    ((int64_t *) CTDATA(rtype.hashes_offset))[0] = type_hash(t.array->element_type);

    return rtype;
}

/**
 * hash = type_kind + key_rtype.hash + value_rtype.hash
 * @param t
 * @return
 */
static inline rtype_t rtype_map(type_t t) {
    rtype_t rtype = {
            .gc_heap_size = sizeof(n_map_t),
            .hash = type_hash(t),
            .last_ptr = POINTER_SIZE * 3, // hash_table + key_data + value_data
            .kind = TYPE_MAP,
            .length = 2,
            .hashes_offset = data_put(NULL, sizeof(int64_t) * 2),
            .malloc_gc_bits_offset = -1,
    };

    // 计算 gc_bits
    rtype.malloc_gc_bits_offset = data_put(NULL, calc_gc_bits_size(rtype.gc_heap_size, POINTER_SIZE));
    bitmap_set(CTDATA(rtype.malloc_gc_bits_offset), 0); // hash_table
    bitmap_set(CTDATA(rtype.malloc_gc_bits_offset), 1); // key_data
    bitmap_set(CTDATA(rtype.malloc_gc_bits_offset), 2); // value_data

    ((int64_t *) CTDATA(rtype.hashes_offset))[0] = type_hash(t.map->key_type);
    ((int64_t *) CTDATA(rtype.hashes_offset))[1] = type_hash(t.map->value_type);

    return rtype;
}

/**
 * @param t
 * @return
 */
static inline rtype_t rtype_set(type_t t) {
    rtype_t rtype = {
            .gc_heap_size = sizeof(n_set_t),
            .hash = type_hash(t),
            .last_ptr = POINTER_SIZE * 2, // hash_table + key_data
            .kind = TYPE_SET,
            .length = 1,
            .hashes_offset = data_put(NULL, sizeof(int64_t)),
            .malloc_gc_bits_offset = -1,
    };
    // 计算 gc_bits
    rtype.malloc_gc_bits_offset = data_put(NULL, calc_gc_bits_size(rtype.gc_heap_size, POINTER_SIZE));
    bitmap_set(CTDATA(rtype.malloc_gc_bits_offset), 0); // hash_table
    bitmap_set(CTDATA(rtype.malloc_gc_bits_offset), 1); // key_data

    ((int64_t *) CTDATA(rtype.hashes_offset))[0] = type_hash(t.set->element_type);

    return rtype;
}

static inline rtype_t rtype_interface(type_t t) {
    rtype_t rtype = {
            .gc_heap_size = POINTER_SIZE * 2, // value + vtable
            .hash = type_hash(t),
            .kind = TYPE_INTERFACE,
            .last_ptr = POINTER_SIZE,
            .malloc_gc_bits_offset = data_put(NULL, calc_gc_bits_size(POINTER_SIZE * 2, POINTER_SIZE)),
            .hashes_offset = -1,
    };

    // the vtable is static data, only the value can point into the gc heap
    bitmap_set(CTDATA(rtype.malloc_gc_bits_offset), 0);

    return rtype;
}

static inline rtype_t rtype_tagged_union(type_t t) {
    int64_t tagged_union_size = t.storage_size;
    assert(tagged_union_size > 0);
    int64_t slot_count = align_up(tagged_union_size, POINTER_SIZE) / POINTER_SIZE;

    rtype_t rtype = {
            .gc_heap_size = tagged_union_size,
            .hash = type_hash(t),
            .kind = TYPE_TAGGED_UNION,
            .last_ptr = slot_count * POINTER_SIZE,
            .malloc_gc_bits_offset = data_put(NULL, calc_gc_bits_size(tagged_union_size, POINTER_SIZE)),
            .length = t.tagged_union->elements->length,
            .hashes_offset = -1,
    };

    for (int i = 1; i < slot_count; ++i) {
        bitmap_set(CTDATA(rtype.malloc_gc_bits_offset), i);
    }
    if (t.tagged_union->elements->length > 0) {
        int64_t size = sizeof(int64_t) * t.tagged_union->elements->length;
        int64_t *hashes = mallocz(size);
        for (int i = 0; i < t.tagged_union->elements->length; ++i) {
            tagged_union_element_t *element = ct_list_value(t.tagged_union->elements, i);
            hashes[i] = type_hash(element->type);
        }
        rtype.hashes_offset = data_put((uint8_t *) hashes, size);
    }

    return rtype;
}

/**
 * 从类型声明上无法看出 union 第二个值是否需要 GC mark, 所以总是设置需要 GC
 * hash = type_kind
 * @param t
 * @return
 */
static inline rtype_t rtype_union(type_t t) {
    int64_t union_size = t.storage_size;
    assert(union_size > 0);
    int64_t slot_count = align_up(union_size, POINTER_SIZE) / POINTER_SIZE;

    rtype_t rtype = {
            .gc_heap_size = union_size, // rtype + payload
            .hash = type_hash(t),
            .kind = TYPE_UNION,
            .last_ptr = slot_count * POINTER_SIZE,
            .malloc_gc_bits_offset = data_put(NULL, calc_gc_bits_size(union_size, POINTER_SIZE)),
            .length = t.union_->elements->length,
            .hashes_offset = -1,
    };

    for (int i = 0; i < slot_count; ++i) {
        bitmap_set(CTDATA(rtype.malloc_gc_bits_offset), i);
    }
    if (t.union_->elements->length > 0) {
        int64_t size = sizeof(int64_t) * t.union_->elements->length;
        int64_t *hashes = mallocz(size);
        for (int i = 0; i < t.union_->elements->length; ++i) {
            type_t *element_type = ct_list_value(t.union_->elements, i);
            hashes[i] = type_hash(*element_type);
        }
        rtype.hashes_offset = data_put((uint8_t *) hashes, size);
    }

    return rtype;
}

/**
 * any: { rtype_t *rtype; value_casting value; }
 * The runtime type and the dynamically typed payload are both pointers in
 * the representation. The payload is conservatively scanned because its
 * concrete type is only known at runtime.
 */
static inline rtype_t rtype_any(type_t t) {
    int64_t any_size = t.storage_size;
    assert(any_size > 0);

    rtype_t rtype = {
            .gc_heap_size = any_size,
            .hash = type_hash(t),
            .kind = TYPE_ANY,
            .last_ptr = POINTER_SIZE * 2,
            .malloc_gc_bits_offset = data_put(NULL, calc_gc_bits_size(POINTER_SIZE * 2, POINTER_SIZE)),
            .hashes_offset = -1,
            .length = 0,
    };

    int64_t slot_count = align_up(any_size, POINTER_SIZE) / POINTER_SIZE;
    for (int64_t i = 0; i < slot_count; ++i) {
        bitmap_set(CTDATA(rtype.malloc_gc_bits_offset), i);
    }

    return rtype;
}

// Plain function pointers contain code only. Captures have the GC map of their fields.
static inline rtype_t rtype_fn(type_t t) {
    int64_t size = t.storage_size;
    rtype_t rtype = {
            .gc_heap_size = size,
            .hash = type_hash(t),
            .kind = TYPE_FN,
            .malloc_gc_bits_offset = data_put(NULL, calc_gc_bits_size(size, POINTER_SIZE)),
            .hashes_offset = -1,
    };
    int64_t offset = 0;
    if (t.fn->env) rtype.last_ptr = rtype_struct_gc_bits(rtype.malloc_gc_bits_offset, &offset, t.fn->env);
    return rtype;
}

// Arrays, tuples and structs use the same GC map for each embedded value.
static inline int64_t rtype_value_gc_bits(int64_t gc_bits_offset, int64_t *offset, type_t t) {
    switch (t.kind) {
        case TYPE_FN:
            if (t.fn->env) return rtype_struct_gc_bits(gc_bits_offset, offset, t.fn->env);
            *offset += POINTER_SIZE;
            return 0;
        case TYPE_STRUCT:
            return rtype_struct_gc_bits(gc_bits_offset, offset, t.struct_);
        case TYPE_ARR:
            return rtype_array_gc_bits(gc_bits_offset, offset, t.array);
        case TYPE_TUPLE:
            return rtype_tuple_gc_bits(gc_bits_offset, offset, t.tuple);
        case TYPE_UNION:
        case TYPE_ANY:
            return rtype_union_gc_bits(gc_bits_offset, offset, t.storage_size);
        case TYPE_TAGGED_UNION:
            return rtype_tagged_union_gc_bits(gc_bits_offset, offset, t.storage_size);
        case TYPE_STRING:
        case TYPE_VEC:
        case TYPE_MAP:
        case TYPE_SET:
        case TYPE_INTERFACE:
            return rtype_builtin_gc_bits(gc_bits_offset, offset, t);
        default: {
            int64_t bit_index = *offset / POINTER_SIZE;
            *offset += t.storage_size;
            if (!type_is_pointer_heap(t)) return 0;
            bitmap_set(CTDATA(gc_bits_offset), bit_index);
            return *offset;
        }
    }
}

static inline int64_t rtype_array_gc_bits(int64_t gc_bits_offset, int64_t *offset, type_array_t *t) {
    // offset 已经按照 align 对齐过了，这里不需要重复对齐
    int64_t last_ptr_offset = 0;

    for (int i = 0; i < t->length; ++i) {
        int64_t last_ptr_temp_offset = rtype_value_gc_bits(gc_bits_offset, offset, t->element_type);
        if (last_ptr_temp_offset > last_ptr_offset) {
            last_ptr_offset = last_ptr_temp_offset;
        }
    }

    return last_ptr_offset;
}

// a type with an ident the recursion check is in, and the one around it
typedef struct type_path_t {
    char *ident;
    struct type_path_t *outer;
} type_path_t;

// the ident of a type that holds itself by value, NULL when there is none
static inline void *type_recycle_check(module_t *m, type_t *t, type_path_t *outer) {
    type_path_t path = {.ident = t->ident, .outer = outer};
    if (t->ident) {
        for (type_path_t *in = outer; in; in = in->outer) {
            if (str_equal(in->ident, t->ident)) { // recycle
                return t->ident;
            }
        }
        outer = &path;
    }

    if (t->kind == TYPE_STRUCT) {
        type_struct_t *s = t->struct_;
        for (int i = 0; i < s->properties->length; ++i) {
            struct_property_t *p = ct_list_value(s->properties, i);
            if (p->type.kind != TYPE_STRUCT && p->type.kind != TYPE_ARR && p->type.kind != TYPE_IDENT) {
                continue; // holds no other type by value
            }

            void *temp = type_recycle_check(m, &p->type, outer);
            if (temp != NULL) {
                return temp;
            }
        }
    } else if (t->kind == TYPE_ARR) {
        return type_recycle_check(m, &t->array->element_type, outer);
    } else if (t->kind == TYPE_IDENT && t->ident_kind != TYPE_IDENT_GENERICS_PARAM) {
        symbol_t *symbol = symbol_table_get(t->ident);
        assert(symbol);
        ast_typedef_stmt_t *typedef_stmt = symbol->ast_value;

        bool stack_pushed = false;
        if (t->args && t->args->length > 0) {
            table_t *args_table = table_new();
            for (int i = 0; i < t->args->length; ++i) {
                type_t *arg = ct_list_value(t->args, i);
                ast_generics_param_t *param = ct_list_value(typedef_stmt->params, i);
                table_set(args_table, param->ident, arg);
            }
            if (m->infer_type_args_stack) {
                stack_push(m->infer_type_args_stack, args_table);
                stack_pushed = true;
            }
        }


        void *temp = type_recycle_check(m, &typedef_stmt->type_expr, outer);
        if (temp != NULL) {
            return temp;
        }

        if (stack_pushed && m->infer_type_args_stack) {
            stack_pop(m->infer_type_args_stack);
        }
    }

    return NULL;
}

// union: { rtype_t *rtype; value_casting value; }
// union value 运行时类型不固定，保守地将 payload 区域按指针槽扫描
static inline int64_t rtype_union_gc_bits(int64_t gc_bits_offset, int64_t *offset, int64_t union_size) {
    if (union_size <= 0) {
        union_size = POINTER_SIZE * 2;
    }

    int64_t slot_count = align_up(union_size, POINTER_SIZE) / POINTER_SIZE;
    int64_t bit_index = *offset / POINTER_SIZE;
    for (int i = 0; i < slot_count; ++i) {
        bitmap_set(CTDATA(gc_bits_offset), bit_index + i);
    }

    int64_t last_ptr_offset = *offset + slot_count * POINTER_SIZE;
    *offset += union_size;

    return last_ptr_offset;
}

// tagged_union: { int64_t tag_hash; value_casting value; }
// tag_hash 不需要 gc，value 运行时类型不固定，保守地扫描 payload 所有槽位
static inline int64_t rtype_tagged_union_gc_bits(int64_t gc_bits_offset, int64_t *offset, int64_t tagged_union_size) {
    if (tagged_union_size <= 0) {
        tagged_union_size = POINTER_SIZE * 2;
    }

    int64_t slot_count = align_up(tagged_union_size, POINTER_SIZE) / POINTER_SIZE;
    int64_t bit_index = *offset / POINTER_SIZE;
    for (int i = 1; i < slot_count; ++i) {
        bitmap_set(CTDATA(gc_bits_offset), bit_index + i);
    }

    int64_t last_ptr_offset = 0;
    if (slot_count > 1) {
        last_ptr_offset = *offset + slot_count * POINTER_SIZE;
    }

    *offset += tagged_union_size;

    return last_ptr_offset;
}

static inline int64_t rtype_builtin_gc_bits(int64_t gc_bits_offset, int64_t *offset, type_t t) {
    int64_t ptr_slots = 0;
    if (t.kind == TYPE_STRING || t.kind == TYPE_VEC) {
        ptr_slots = 1;
    } else if (t.kind == TYPE_MAP) {
        ptr_slots = 3;
    } else if (t.kind == TYPE_SET) {
        ptr_slots = 2;
    } else if (t.kind == TYPE_INTERFACE) {
        // value, the vtable after it is static data
        ptr_slots = 1;
    } else {
        return 0;
    }

    int64_t bit_index = *offset / POINTER_SIZE;
    for (int i = 0; i < ptr_slots; ++i) {
        bitmap_set(CTDATA(gc_bits_offset), bit_index + i);
    }

    int64_t last_ptr_offset = 0;
    if (ptr_slots > 0) {
        last_ptr_offset = *offset + ptr_slots * POINTER_SIZE;
    }

    *offset += t.storage_size;
    return last_ptr_offset;
}


static inline int64_t rtype_struct_gc_bits(int64_t gc_bits_offset, int64_t *offset, type_struct_t *t) {
    // offset 已经按照 align 对齐过了，这里不需要重复对齐
    int64_t last_ptr_offset = 0;
    for (int i = 0; i < t->properties->length; ++i) {
        struct_property_t *p = ct_list_value(t->properties, i);

        // 属性基础地址对齐
        *offset = align_up(*offset, p->type.align);

        int64_t last_ptr_temp_offset = rtype_value_gc_bits(gc_bits_offset, offset, p->type);
        if (last_ptr_temp_offset > last_ptr_offset) {
            last_ptr_offset = last_ptr_temp_offset;
        }
    }

    // 结构体需要整体需要对齐到 align
    *offset = align_up(*offset, type_struct_alignof(t));

    return last_ptr_offset;
}

static inline int64_t rtype_tuple_gc_bits(int64_t gc_bits_offset, int64_t *offset, type_tuple_t *t) {
    int64_t last_ptr_offset = 0;
    int64_t max_align = 0;
    for (int i = 0; i < t->elements->length; ++i) {
        type_t *element = ct_list_value(t->elements, i);

        int64_t element_align = element->align;
        if (element_align > max_align) {
            max_align = element_align;
        }

        *offset = align_up(*offset, element_align);

        int64_t last_ptr_temp_offset = rtype_value_gc_bits(gc_bits_offset, offset, *element);
        if (last_ptr_temp_offset > last_ptr_offset) {
            last_ptr_offset = last_ptr_temp_offset;
        }
    }

    *offset = align_up(*offset, max_align);
    return last_ptr_offset;
}

/**
 * hash = type_kind + key type hash
 * @param t
 * @return
 */
static inline rtype_t rtype_struct(type_t t) {
    int64_t size = t.storage_size;
    if (size == 0) {
        rtype_t rtype = {
                .gc_heap_size = 1, // 空 struct 默认占用 1 一个字节, 让 gc malloc 可以编译通过
                .hash = type_hash(t),
                .kind = TYPE_STRUCT,
                .malloc_gc_bits_offset = data_put(NULL, calc_gc_bits_size(1, POINTER_SIZE)),
                .length = t.struct_->properties->length,
                .hashes_offset = -1,
                .last_ptr = 0,
        };

        return rtype;
    }

    int64_t gc_bits_offset = data_put(NULL, calc_gc_bits_size(size, POINTER_SIZE));

    int64_t fields_size = sizeof(rtype_field_t) * t.struct_->properties->length;
    rtype_field_t *fields = mallocz(fields_size);

    int64_t offset = 0;
    for (int i = 0; i < t.struct_->properties->length; ++i) {
        struct_property_t *p = ct_list_value(t.struct_->properties, i);
        int64_t field_align = p->type.align;
        int64_t field_size = p->type.storage_size;
        offset = align_up(offset, field_align);

        rtype_field_t field = {
                .name_offset = (int64_t) p->name, // ct_rtypes_collect puts it into the strtable
                .offset = offset,
                .hash = type_hash(p->type),
        };


        offset += field_size;

        fields[i] = field;
    }

    // 假设没有 struct， 可以根据所有 property 计算 gc bits
    offset = 0;
    uint16_t last_ptr_offset = rtype_struct_gc_bits(gc_bits_offset, &offset, t.struct_);

    rtype_t rtype = {
            .gc_heap_size = size,
            .hash = type_hash(t),
            .kind = TYPE_STRUCT,
            .malloc_gc_bits_offset = gc_bits_offset,
            .length = t.struct_->properties->length,
            .last_ptr = last_ptr_offset,
            .hashes_offset = data_put((uint8_t *) fields, fields_size),
    };

    return rtype;
}

/**
 * 参考 struct
 * @param t
 * @return
 */
static inline rtype_t rtype_tuple(type_t t) {
    int64_t offset = 0;
    int64_t max_align = 0;

    int64_t hashes_offset = data_put(NULL, sizeof(int64_t) * t.tuple->elements->length);
    for (int64_t i = 0; i < t.tuple->elements->length; ++i) {
        type_t *element_type = ct_list_value(t.tuple->elements, i);

        int64_t element_size = element_type->storage_size;
        int element_align = element_type->align;
        if (element_align > max_align) {
            max_align = element_align;
        }

        offset = align_up(offset, element_align);
        offset += element_size;

        ((int64_t *) CTDATA(hashes_offset))[i] = type_hash(*element_type);
    }
    int64_t size = align_up(offset, max_align);

    rtype_t rtype = {
            .gc_heap_size = size,
            .hash = type_hash(t),
            .kind = TYPE_TUPLE,
            .malloc_gc_bits_offset = data_put(NULL, calc_gc_bits_size(size, POINTER_SIZE)),
            .length = t.tuple->elements->length,
            .hashes_offset = hashes_offset,
    };

    offset = 0;
    rtype.last_ptr = rtype_tuple_gc_bits(rtype.malloc_gc_bits_offset, &offset, t.tuple);

    return rtype;
}

/**
 * 不写入 rtype 注册表，但每次调用都会往 ct_data 追加 gc bits 和字段表，所以只由 ct_register_rtype 调用
 * @param t
 * @return
 */
static inline rtype_t reflect_type(type_t t) {
    assert(t.kind != TYPE_IDENT);
    rtype_t rtype = {0};

    switch (t.kind) {
        case TYPE_STRING:
            rtype = rtype_string(t);
            break;
        case TYPE_REF:
            rtype = rtype_ref(t);
            break;
        case TYPE_PTR:
            rtype = rtype_ptr(t);
            break;
        case TYPE_ANYPTR:
            rtype = rtype_anyptr(t);
            break;
        case TYPE_VEC:
            rtype = rtype_vec(t);
            break;
        case TYPE_CHAN:
            rtype = rtype_chan(t);
            break;
        case TYPE_ARR:
            rtype = rtype_array(t);
            break;
        case TYPE_MAP:
            rtype = rtype_map(t);
            break;
        case TYPE_SET:
            rtype = rtype_set(t);
            break;
        case TYPE_TUPLE:
            rtype = rtype_tuple(t);
            break;
        case TYPE_STRUCT:
            rtype = rtype_struct(t);
            break;
        case TYPE_FN:
            rtype = rtype_fn(t);
            break;
        case TYPE_UNION:
            rtype = rtype_union(t);
            break;
        case TYPE_ANY:
            rtype = rtype_any(t);
            break;
        case TYPE_TAGGED_UNION:
            rtype = rtype_tagged_union(t);
            break;
        case TYPE_INTERFACE:
            rtype = rtype_interface(t);
            break;
        default:
            rtype = rtype_origin(t);
    }
    if (t.ident) {
        rtype.ident_offset = (uint64_t) t.ident; // ct_rtypes_collect puts it into the strtable
    }

    rtype.storage_kind = type_storage_kind(t);
    rtype.storage_size = type_storage_size(t);

    return rtype;
}

// an empty registry of types
static inline void ct_rtype_init() {
    ct_rtype_list = ct_list_new(sizeof(rtype_t));
    ct_rtype_slots_cap = 1024;
    ct_rtype_slots = mallocz(ct_rtype_slots_cap * sizeof(uint32_t));
    ct_rtype_used = mallocz(ct_rtype_slots_cap * sizeof(atomic_bool));
    ct_rtype_used_early = slice_new();
}

// the index of the registered type with this hash in ct_rtype_list, -1 when there is none
static inline int64_t ct_rtype_find(int64_t hash) {
    uint32_t mask = ct_rtype_slots_cap - 1;
    for (uint32_t i = (uint32_t) hash & mask; ct_rtype_slots[i]; i = (i + 1) & mask) {
        int64_t index = (int64_t) ct_rtype_slots[i] - 1;
        if (((rtype_t *) ct_list_value(ct_rtype_list, index))->hash == hash) {
            return index;
        }
    }
    return -1;
}

static inline void ct_rtype_slot_put(int64_t index) {
    uint32_t mask = ct_rtype_slots_cap - 1;
    uint32_t i = (uint32_t) ((rtype_t *) ct_list_value(ct_rtype_list, index))->hash & mask;
    while (ct_rtype_slots[i]) {
        i = (i + 1) & mask;
    }
    ct_rtype_slots[i] = (uint32_t) index + 1;
}

// the last type of ct_rtype_list gets its slot
static inline void ct_rtype_index_last() {
    int64_t length = (int64_t) ct_rtype_list->length;
    if (length * 2 <= ct_rtype_slots_cap) {
        ct_rtype_slot_put(length - 1);
        return;
    }
    ct_rtype_slots_cap *= 2;
    ct_rtype_slots = mallocz(ct_rtype_slots_cap * sizeof(uint32_t));
    atomic_bool *used = mallocz(ct_rtype_slots_cap * sizeof(atomic_bool));
    memcpy(used, ct_rtype_used, length * sizeof(atomic_bool));
    ct_rtype_used = used;
    for (int64_t index = 0; index < length; ++index) {
        ct_rtype_slot_put(index);
    }
}

static inline void ct_register_rtype(type_t t) {
    if (t.kind == TYPE_IDENT) { // 未递归完成，无法完成注册。
        return;
    }

    int64_t hash = type_hash(t);
    //    log_debug("module %s, add rtype %ld -> %s, exists %d", m->ident, hash, type_format(t), exists);
    if (ct_rtype_find(hash) < 0) {
        assertf(!ct_rtype_frozen, "type %s is not registered before the backend", type_format(t));
        rtype_t rtype = reflect_type(t);
        assert(rtype.gc_heap_size >= 0);
        assert(rtype.hash == hash);
        rtype_push(rtype);
        ct_rtype_index_last();
    }
}

// the index of a registered rtype in ct_rtype_list
static inline int64_t ct_rtype_index(int64_t hash) {
    int64_t index = ct_rtype_find(hash);
    assertf(index >= 0, "rtype %ld is not registered", hash);
    return index;
}

// whether a value of the type holds a pointer the gc traces
static inline bool ct_rtype_has_ptr(type_t t) {
    rtype_t *rtype = ct_list_value(ct_rtype_list, ct_rtype_index(type_hash(t)));
    return rtype->last_ptr > 0;
}

// The checker registers every type it meets, ten thousand in a large program and most of them fn types. The program can
// only ask for those whose hash or place in rt_rtype_data its code and data hold, and for what they are made of: only
// these are written. Every hash that goes into the program passes here, from any thread.
static inline void ct_rtype_use(int64_t hash) {
    int64_t index = ct_rtype_find(hash);
    if (index >= 0) {
        atomic_store_explicit(&ct_rtype_used[index], true, memory_order_relaxed);
        return;
    }
    pthread_mutex_lock(&ct_rtype_used_early_lock);
    slice_push(ct_rtype_used_early, (void *) hash);
    pthread_mutex_unlock(&ct_rtype_used_early_lock);
}

// the hash of a type for the program to look up
static inline int64_t type_hash_use(type_t t) {
    int64_t hash = type_hash(t);
    ct_rtype_use(hash);
    return hash;
}

// the bytes at hashes_offset: the fields of a struct, the hashes of the types within any other
static inline int64_t rtype_hashes_size(rtype_t *rtype) {
    if (rtype->hashes_offset < 0) return 0;
    if (rtype->kind == TYPE_STRUCT) return rtype->length * (int64_t) sizeof(rtype_field_t);
    if (rtype->kind == TYPE_ARR) return sizeof(int64_t); // length counts the elements
    return rtype->length * (int64_t) sizeof(int64_t);
}

// a type the program carries, todo gets its index when it was not known as one
static inline void ct_rtype_collect(slice_t *todo, int64_t hash) {
    int64_t index = ct_rtype_find(hash);
    if (index < 0 || atomic_load_explicit(&ct_rtype_used[index], memory_order_relaxed)) {
        return;
    }
    atomic_store_explicit(&ct_rtype_used[index], true, memory_order_relaxed);
    slice_push(todo, (void *) index);
}

/**
 * Once the program is compiled: ct_rtype_list keeps the rtypes in use, in the order they were registered in, and ct_data
 * and the strtable get what they refer to, in a program with .n code: the gc bits are for its gc and the types within
 * for its reflection, ct_has_fn. Until here ct_data holds what every registered rtype refers to and nothing else.
 * Returns the place in the new list for each index of the old one.
 */
static inline int64_t *ct_rtypes_collect() {
    slice_t *todo = slice_new();
    for (int64_t i = 0; i < ct_rtype_list->length; ++i) {
        rtype_t *rtype = ct_list_value(ct_rtype_list, i);
        bool made_of_others = rtype->kind > TYPE_STRING && rtype->kind <= TYPE_ENUM && rtype->kind != TYPE_ANYPTR;
        if (!made_of_others || atomic_load_explicit(&ct_rtype_used[i], memory_order_relaxed)) {
            atomic_store_explicit(&ct_rtype_used[i], true, memory_order_relaxed); // the runtime picks some by their kind
            slice_push(todo, (void *) i);
        }
    }
    SLICE_FOR(ct_rtype_used_early) {
        ct_rtype_collect(todo, (int64_t) SLICE_VALUE(ct_rtype_used_early));
    }
    for (int i = 0; ct_has_fn && i < todo->count; ++i) { // it grows by the types within
        rtype_t *rtype = ct_list_value(ct_rtype_list, (int64_t) todo->take[i]);
        int64_t size = rtype_hashes_size(rtype);
        uint8_t *hashes = ct_data + rtype->hashes_offset;
        for (int64_t j = 0; rtype->kind == TYPE_STRUCT && j < rtype->length; ++j) {
            ct_rtype_collect(todo, ((rtype_field_t *) hashes)[j].hash);
        }
        for (int64_t j = 0; rtype->kind != TYPE_STRUCT && j < size / (int64_t) sizeof(int64_t); ++j) {
            ct_rtype_collect(todo, ((int64_t *) hashes)[j]);
        }
    }

    uint8_t *registered = ct_data;
    ct_data = NULL;
    list_t *list = ct_list_new(sizeof(rtype_t));
    int64_t *places = mallocz((ct_rtype_list->length + 1) * sizeof(int64_t));
    for (int64_t i = 0; i < ct_rtype_list->length; ++i) {
        if (!atomic_load_explicit(&ct_rtype_used[i], memory_order_relaxed)) {
            places[i] = -1;
            continue;
        }
        rtype_t rtype = *(rtype_t *) ct_list_value(ct_rtype_list, i);
        if (!ct_has_fn) {
            rtype.malloc_gc_bits_offset = -1;
            rtype.hashes_offset = -1;
            rtype.ident_offset = 0;
        }
        if (rtype.ident_offset) rtype.ident_offset = strtable_put((char *) rtype.ident_offset);
        if (rtype.malloc_gc_bits_offset >= 0) {
            rtype.malloc_gc_bits_offset = data_put(registered + rtype.malloc_gc_bits_offset,
                                                   calc_gc_bits_size(rtype.gc_heap_size, POINTER_SIZE));
        }
        int64_t size = rtype_hashes_size(&rtype);
        if (size > 0) {
            uint8_t *from = registered + rtype.hashes_offset;
            rtype.hashes_offset = data_put(from, size);
            for (int64_t j = 0; rtype.kind == TYPE_STRUCT && j < rtype.length; ++j) {
                char *name = (char *) ((rtype_field_t *) from)[j].name_offset;
                ((rtype_field_t *) CTDATA(rtype.hashes_offset))[j].name_offset = strtable_put(name);
            }
        }
        places[i] = list->length;
        ct_list_push(list, &rtype);
    }

    ct_rtype_list = list;
    ct_rtype_count = ct_rtype_list->length;
    ct_rtype_size = ct_rtype_count * sizeof(rtype_t);
    return places;
}

#endif //NAX_SRC_RTYPE_H_
