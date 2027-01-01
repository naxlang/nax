#include "infer.h"
#include "generics.h"
#include "interface.h"

#include <pthread.h>
#include <string.h>

#include "analyzer.h"
#include "global_eval.h"
#include "src/debug/debug.h"
#include "src/error.h"
#include "src/parallel.h"

/**
 * infer works on many fns at a time, on all cores, see infer_modules: on all declarations first, then on the bodies of the
 * fns the program can reach. A fn reads the types, the symbols and the declared fns made before, and writes its own ast.
 * What is shared beyond that:
 *
 * - What a fn adds to the program as a whole, the rtypes, the symbols of specialized fns and these fns themselves, goes
 *   into the log of its item. When all are done the logs are replayed in the order one thread would have worked in, so
 *   the program does not depend on the threads.
 * - A specialized fn, and the body of a fn that returns a fn, is made once under infer_mutex, by whoever needs it first.
 *   It has a log of its own, replayed where the first one in that order needs it.
 * - The typedefs are reduced before the fns, in the order of the program: when two name each other, the result depends
 *   on the one that comes first.
 *
 * The passes before reduce types as well. They have one thread and add everything right away, infer_log is NULL.
 */
typedef enum {
    INFER_RTYPE, // type_t
    INFER_SYMBOL, // symbol_t, see symbol_list
    INFER_FN, // ast_fndef_t, a specialized fn, its body comes after the fns that wait already
    INFER_LOG, // infer_log_t, the work on something others may have needed before
} infer_add_kind_t;

typedef struct {
    infer_add_kind_t kind;
    void *value;
    int64_t hash; // of an rtype
} infer_add_t;

typedef struct infer_log_t {
    infer_add_t *adds;
    int count;
    int capacity;
    bool replayed;
} infer_log_t;

// the work of one thread at a time: a fn with its local fns, a global var or a typedef
typedef struct infer_item_t {
    ast_fndef_t *fn;
    ast_vardef_stmt_t *global_var;
    module_t *module; // of global_var
    infer_log_t log;
    bool again; // it needs something other items work on, so it comes again after them
    module_t *failed; // it holds the error that ended the item, NULL: there was none
} infer_item_t;

static _Thread_local infer_log_t *infer_log; // where the additions go, NULL: into the program
static bool infer_declaring; // the fns are being declared, on all cores
// the field whose default value this thread infers, and those around it
typedef struct infer_default_t {
    void *origin;
    struct infer_default_t *outer;
} infer_default_t;
static _Thread_local infer_default_t *infer_defaults;
static _Thread_local infer_item_t *infer_item;

static pthread_mutex_t infer_mutex = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local int infer_locked; // how many times this thread holds it
static slice_t *infer_waiting; // under infer_mutex: the fns of the program whose bodies nobody has inferred yet

#define REDUCTION_DEPTH_MAX 8 // see reduction_grows

// what is done at the end of a reduction, with the log of the type it is in
typedef struct {
    type_t *part; // a part that waits, or
    struct_property_t *property; // a field with a default value
    infer_log_t *log;
} reduction_late_t;

// What one call of reduction_type comes across. A name that is met behind a pointer while its own type is being reduced stays
// a name until that type is done, then all that wait are reduced, and after them the default values, which may need any type.
typedef struct {
    table_t *made; // the key of a named type -> type_t *, those that are done but for what waits
    slice_t waiting; // reduction_late_t *, the parts with such a name
    slice_t typedefs; // ast_typedef_stmt_t *, done when nothing waits any more
    slice_t defaults; // reduction_late_t *
} reduction_t;

// a named type that is being reduced, and the one around it. The outermost has no name
typedef struct reduction_path_t {
    reduction_t *all;
    char *ident;
    char *key; // the name with the type arguments
    bool inside; // it lies in the one around it, no pointer is between them
    bool is_arg; // what comes is a type argument, which lies in the one around and not in this one
    int depth; // see reduction_grows
    struct reduction_path_t *outer;
} reduction_path_t;

static type_t reduction_type_visited(module_t *m, type_t t, reduction_path_t *path, bool inside);
static void infer_default(module_t *m, struct_property_t *p);
static void reduction_at(module_t *m, type_t *t);
static type_t infer_with_target(module_t *m, ast_expr_t *expr, type_t target_type, bool bind);
static void infer_captures(module_t *m, ast_fndef_t *fn);
static void infer_factory(module_t *caller, ast_fndef_t *fn);
static void infer_declare(ast_fndef_t *fn, linked_t *worklist);

static void infer_lock() {
    if (infer_locked++ == 0) {
        pthread_mutex_lock(&infer_mutex);
    }
}

static void infer_unlock() {
    if (--infer_locked == 0) {
        pthread_mutex_unlock(&infer_mutex);
    }
}

// under infer_mutex: an error ended the item that was at it, or it would have the mutex
static bool infer_was_left(infer_item_t *by) {
    return by && by != infer_item;
}

static void infer_log_push(infer_add_kind_t kind, void *value, int64_t hash) {
    infer_log_t *log = infer_log;
    if (log->count == log->capacity) {
        log->capacity = log->capacity ? log->capacity * 2 : 16;
        log->adds = realloc(log->adds, sizeof(infer_add_t) * log->capacity);
    }
    log->adds[log->count++] = (infer_add_t) {.kind = kind, .value = value, .hash = hash};
}

static void infer_add_rtype(type_t t) {
    if (!infer_log) {
        ct_register_rtype(t);
        return;
    }
    if (t.kind == TYPE_IDENT) {
        return;
    }
    int64_t hash = type_hash(t);
    if (ct_rtype_find(hash) < 0) {
        infer_log_push(INFER_RTYPE, COPY_NEW(type_t, &t), hash);
    }
}

static void infer_add_symbol(symbol_t *symbol) {
    if (!infer_log) {
        symbol_list(symbol);
        return;
    }
    infer_log_push(INFER_SYMBOL, symbol, 0);
}

static void infer_add_fn(module_t *m, ast_fndef_t *fn) {
    slice_push(infer_waiting, fn);
    if (!infer_log) {
        assert(m->temp_worklist);
        linked_push(m->temp_worklist, fn);
        return;
    }
    infer_log_push(INFER_FN, fn, 0);
}

// Code that is in the program names fn, a fn of the source: its body is in the program too
static void infer_reach(ast_fndef_t *fn) {
    if (atomic_load_explicit(&fn->infer.reached, memory_order_relaxed)) {
        return;
    }
    infer_lock();
    if (!fn->infer.reached) {
        fn->infer.reached = true;
        slice_push(infer_waiting, fn);
    }
    infer_unlock();
}

// the item needs what log has the additions of
static void infer_add_log(infer_log_t *log) {
    if (infer_log && log && !log->replayed) {
        infer_log_push(INFER_LOG, log, 0);
    }
}

static void infer_replay(infer_log_t *log, linked_t *worklist) {
    if (log->replayed) {
        return;
    }
    log->replayed = true;
    for (int i = 0; i < log->count; ++i) {
        infer_add_t *add = &log->adds[i];
        switch (add->kind) {
            case INFER_RTYPE:
                if (ct_rtype_find(add->hash) < 0) {
                    ct_register_rtype(*(type_t *) add->value);
                }
                break;
            case INFER_SYMBOL:
                symbol_list(add->value);
                break;
            case INFER_FN:
                linked_push(worklist, add->value);
                break;
            case INFER_LOG:
                infer_replay(add->value, worklist);
                break;
        }
    }
}

// work(arg) as the item, an error ends it and stays in the item
static void infer_run(infer_item_t *item, void (*work)(void *arg), void *arg) {
    jmp_buf *outer = error_catch;
    infer_default_t *defaults = infer_defaults;
    jmp_buf caught;
    error_catch = &caught;
    infer_item = item;
    infer_log = &item->log;
    if (error_setjmp(caught) == 0) {
        work(arg);
    } else {
        item->failed = error_module;
        if (infer_locked) {
            infer_locked = 1;
            infer_unlock();
        }
    }
    infer_item = NULL;
    infer_log = NULL;
    infer_defaults = defaults;
    error_catch = outer;
}

// Only a declared callback is an implicit type parameter. An explicit generic
// parameter such as vec<T>.push(T value) is fixed by its existing substitution.
static bool declares_callback(type_t t) {
    if (t.kind == TYPE_PTR) t = t.ptr->value_type;
    if (t.kind == TYPE_IDENT && t.ident_kind != TYPE_IDENT_GENERICS_PARAM) {
        symbol_t *symbol = symbol_table_get_noref(t.ident);
        if (symbol && symbol->type == SYMBOL_TYPE) t = ((ast_typedef_stmt_t *) symbol->ast_value)->type_expr;
    }
    return t.kind == TYPE_FN;
}

static type_fn_t *callback_type(type_t t) {
    if (t.kind == TYPE_PTR || t.kind == TYPE_REF) t = t.ptr->value_type;
    return t.kind == TYPE_FN ? t.fn : NULL;
}

// fn is a signature, actual any fn of it, a capturing closure too, compared by structure, not by alias
static bool fn_signature_of(type_t fn, type_t actual) {
    if (fn.kind != TYPE_FN || fn.fn->env || actual.kind != TYPE_FN) return false;
    actual.fn = COPY_NEW(type_fn_t, actual.fn);
    actual.fn->env = NULL;
    fn.ident_kind = actual.ident_kind = 0;
    fn.ident = actual.ident = NULL;
    fn.args = actual.args = NULL;
    return type_compare(fn, actual);
}

// The heap struct of a ref<fn(...)>: the entry, then the captures at POINTER_SIZE, where a call passes them.
static type_t fn_box_type(module_t *m, type_t fn) {
    type_struct_t *s = NEW(type_struct_t);
    s->properties = ct_list_new(sizeof(struct_property_t));
    type_t entry_type = reduction_type(m, type_kind_new(TYPE_UINT64));
    struct_property_t entry = {.name = "entry", .type = entry_type, .align = entry_type.align};
    ct_list_push(s->properties, &entry);
    if (fn.fn->env) {
        struct_property_t env = {.name = "env", .type = fn, .align = fn.align};
        ct_list_push(s->properties, &env);
    }
    return reduction_type(m, type_new(TYPE_STRUCT, s));
}

// the signatures around the one being bound, each with the fn it is bound to
typedef struct bind_path_t {
    type_fn_t *expected;
    type_fn_t *actual;
    struct bind_path_t *outer;
} bind_path_t;

static type_t bind_callback_in(type_t expected, type_t actual, bind_path_t *outer) {
    if (expected.kind == TYPE_PTR && actual.kind == TYPE_PTR) {
        return type_ptrof(bind_callback_in(expected.ptr->value_type, actual.ptr->value_type, outer));
    }
    if (expected.kind != TYPE_FN || actual.kind != TYPE_FN || expected.fn->env) return expected;
    // type step_t = fn():step_t returns itself, from where the same two come again nothing is left to bind
    for (bind_path_t *p = outer; p; p = p->outer) {
        if (p->expected == expected.fn && p->actual == actual.fn) return expected;
    }
    bind_path_t path = {.expected = expected.fn, .actual = actual.fn, .outer = outer};
    expected.fn = COPY_NEW(type_fn_t, expected.fn);
    expected.fn->env = actual.fn->env;
    expected.fn->return_type = bind_callback_in(expected.fn->return_type, actual.fn->return_type, &path);
    return expected;
}

// A signature constrains a new binding. Once bound, its concrete type is fixed.
static type_t bind_callback(type_t expected, type_t actual) {
    return bind_callback_in(expected, actual, NULL);
}

// A fn returning errable<T,E> is errable with error type E. `T!` is shorthand for errable<T,errset_t>.
void infer_errable_return(module_t *m, type_fn_t *fn) {
    if (is_errable_type(fn->return_type)) {
        INFER_ASSERTF(!fn->is_errable, "a fn returning errable<T,E> is already errable, `!` is not needed");
        fn->is_errable = true;
        return;
    }
    if (!fn->is_errable) return;

    fn->return_type = reduction_type(m, errable_of(fn->return_type));
}

static type_t reduction_type_ident(module_t *m, type_t t, reduction_path_t *path, bool inside);

static type_fn_t *infer_call_left(module_t *m, ast_call_t *call, type_t target_type);

static list_t *infer_struct_properties(module_t *m, type_struct_t *type_struct, list_t *properties);

static type_t infer_call(module_t *m, ast_call_t *call, type_t target_type, bool check_errable);

static type_fn_t *infer_call_args(module_t *m, ast_call_t *call, type_fn_t *target_type_fn);

static type_t infer_asm_reg_type(module_t *m, ast_expr_t *expr);

static bool infer_asm_int_like(type_t t);

static type_t infer_impl_fn_decl(module_t *m, ast_fndef_t *fndef);

static bool union_type_contains(type_union_t *union_type, type_t sub);

static void infer_ret(module_t *m, ast_ret_stmt_t *stmt);

static type_t infer_tagged_union_new(module_t *m, ast_expr_t *expr, type_t target_type);

static void infer_tagged_union_element(module_t *m, ast_expr_t *expr, type_t target_type);

static bool select_left_is_type(module_t *m, ast_expr_select_t *select, type_t *out_type);

static bool impl_static_symbol_exists(module_t *m, type_t select_left_type, char *method);

static bool try_rewrite_tagged_union_call(module_t *m, ast_expr_t *expr, type_t target_type);

static bool try_rewrite_tagged_union_select(module_t *m, ast_expr_t *expr, type_t target_type);

bool generics_constraints_compare(ast_generics_constraints *left, ast_generics_constraints *right) {
    if (left->elements->length == 0) {
        return true;
    }

    if (right->elements->length == 0) {
        return true;
    }

    // 创建一个标记数组，用于标记left中的类型是否已经匹配
    // 遍历right中的类型，确保每个类型都存在于left中
    for (int i = 0; i < right->elements->length; ++i) {
        type_t *right_type = ct_list_value(right->elements, i);

        // 检查right_type是否存在于left中
        bool type_found = false;
        for (int j = 0; j < left->elements->length; ++j) {
            type_t *left_type = ct_list_value(left->elements, j);
            if (type_compare(*left_type, *right_type)) {
                type_found = true;
                break;
            }
        }
        // 如果right_type不存在于left中，则释放内存并返回false
        if (!type_found) {
            return false;
        }
    }

    return true;
}

static bool interface_alloc_types_contains(module_t *m, type_interface_t *interface_type, type_t src) {
    if (!interface_type || !interface_type->alloc_types || interface_type->alloc_types->length == 0) {
        return false;
    }

    type_t target = src;
    if (target.kind == TYPE_REF || target.kind == TYPE_PTR) {
        target = target.ptr->value_type;
    }
    target = reduction_type(m, target);

    for (int i = 0; i < interface_type->alloc_types->length; ++i) {
        type_t *alloc_type = ct_list_value(interface_type->alloc_types, i);
        type_t reduced_alloc = reduction_type(m, *alloc_type);
        if (type_compare(reduced_alloc, target)) {
            return true;
        }
    }

    return false;
}

static void generics_constraints_check(module_t *m, ast_generics_constraints *constraints, type_t *src) {
    if (constraints->elements->length == 0) {
        return;
    }

    // 对 constraints 进行类型还原, the template keeps them as they are: others specialize it at the same time
    list_t *interfaces = ct_list_new(sizeof(type_t));
    for (int j = 0; j < constraints->elements->length; ++j) {
        type_t *constraint = ct_list_value(constraints->elements, j);
        type_t reduced = reduction_type(m, type_copy(m, *constraint));
        INFER_ASSERTF(reduced.kind == TYPE_INTERFACE,
                      "generic constraints only support interface '&' constraints");
        ct_list_push(interfaces, &reduced);
    }

    for (int i = 0; i < interfaces->length; ++i) {
        type_t *expect_interface_type = ct_list_value(interfaces, i);
        assert(expect_interface_type->ident_kind == TYPE_IDENT_INTERFACE);
        assert(expect_interface_type->kind == TYPE_INTERFACE);

        type_t temp_target_type = *src;
        if (src->kind == TYPE_REF || src->kind == TYPE_PTR) {
            temp_target_type = src->ptr->value_type;
        }

        if (generics_constraint_deny_type(m, *expect_interface_type, temp_target_type)) {
            char *interface_name = expect_interface_type->ident
                                       ? expect_interface_type->ident
                                       : type_format(*expect_interface_type);
            INFER_ASSERTF(false, "type '%s' denied by '%s' interface", type_format(temp_target_type),
                          interface_name);
        }

        // expect_interface_type 包含 deny_types 且未命中 deny 时，约束通过
        if (expect_interface_type->interface->deny_types &&
            expect_interface_type->interface->deny_types->length > 0) {
            continue;
        }

        if (interface_alloc_types_contains(m, expect_interface_type->interface, temp_target_type)) {
            continue;
        }


        assert(temp_target_type.ident);
        symbol_t *s = symbol_table_get(temp_target_type.ident);
        if (!s) {
            // maybe builtin type
            if (expect_interface_type->interface->elements->length > 0) {
                INFER_ASSERTF(false, "type '%s' not impl '%s' interface", temp_target_type.ident,
                              expect_interface_type->ident);
            }

            // empty interface
            continue;
        }


        assert(s && s->type == SYMBOL_TYPE);
        ast_typedef_stmt_t *typedef_stmt = s->ast_value;
        bool found = check_impl_interface_contains(m, typedef_stmt, expect_interface_type);
        // 禁止鸭子类型
        INFER_ASSERTF(found, "type '%s' not impl '%s' interface", temp_target_type.ident,
                      expect_interface_type->ident);
    }
}

static type_t *select_fn_param(type_fn_t *type_fn, uint8_t index, bool is_spread) {
    assert(type_fn);
    if (type_fn->is_rest && index >= type_fn->param_types->length - 1) {
        // is_rest handle
        type_t *last_param_type = ct_list_value(type_fn->param_types, type_fn->param_types->length - 1);

        // is_rest 最后一个参数的 type 不是 list 可以直接报错了, 而不是返回 NULL
        assert(last_param_type->kind == TYPE_VEC);

        // call(arg1, arg2, ...[]) -> fn call(int arg1, int arg2, ...[int] arg3)
        if (is_spread) {
            return last_param_type;
        }

        return &last_param_type->vec->element_type;
    }

    if (index >= type_fn->param_types->length) {
        return NULL;
    }

    return ct_list_value(type_fn->param_types, index);
}

static type_t *select_generics_fn_param(ast_fndef_t *temp_fn, uint8_t index, bool is_spread) {
    assert(temp_fn->is_generics);
    if (temp_fn->rest_param && index >= temp_fn->params->length - 1) {
        ast_var_decl_t *last_param = ct_list_value(temp_fn->params, temp_fn->params->length - 1);
        //        type_t *last_param_type = last_param->type;

        // is_rest 最后一个参数的 type 不是 list 可以直接报错了, 而不是返回 NULL
        assert(last_param->type.kind == TYPE_VEC);

        // call(arg1, arg2, ...[]) -> fn call(int arg1, int arg2, ...[int] arg3)
        if (is_spread) {
            return &last_param->type;
        }

        return &last_param->type.vec->element_type;
    }

    if (index >= temp_fn->params->length) {
        return NULL;
    }

    ast_var_decl_t *param = ct_list_value(temp_fn->params, index);

    return &param->type;
}


static bool union_type_contains(type_union_t *union_type, type_t sub) {
    assert(sub.kind != TYPE_UNION);

    for (int i = 0; i < union_type->elements->length; ++i) {
        type_t *t = ct_list_value(union_type->elements, i);
        if (type_compare(*t, sub)) {
            return true;
        }
    }

    return false;
}

bool type_union_compare(type_union_t *dst, type_union_t *src, table_t *visited) {
    // 创建一个标记数组，用于标记left中的类型是否已经匹配
    // 遍历right中的类型，确保每个类型都存在于left中
    for (int i = 0; i < src->elements->length; ++i) {
        type_t *right_type = ct_list_value(src->elements, i);

        // 检查right_type是否存在于left中
        bool type_found = false;
        for (int j = 0; j < dst->elements->length; ++j) {
            type_t *left_type = ct_list_value(dst->elements, j);
            if (type_compare_visited(*left_type, *right_type, visited)) {
                type_found = true;
                break;
            }
        }
        // 如果right_type不存在于left中，则释放内存并返回false
        if (!type_found) {
            return false;
        }
    }

    return true;
}

bool type_generics(type_t dst, type_t src, table_t *generics_param_table) {
    assertf(dst.kind != TYPE_UNKNOWN && src.kind != TYPE_UNKNOWN, "type unknown cannot infer");

    // type param special, 基于 src 计算 dst param, reduction 完成后 dst.kind 会被修改
    if (ident_is_generics_param(&dst)) {
        assert(src.status == REDUCTION_STATUS_DONE);
        assert(generics_param_table);

        char *param_ident = dst.ident;
        type_t *target_type = table_get(generics_param_table, param_ident);
        if (target_type) {
            dst = *target_type;
        } else {
            target_type = NEW(type_t);
            memmove(target_type, &src, sizeof(type_t));
            table_set(generics_param_table, param_ident, target_type);
            dst = *target_type;
        }

        return true;
    }

    // 类型不一致，无法处理
    if (dst.kind != src.kind) {
        return false;
    }

    // 具名类型的内部只能引用自身的 args，所以没有 args 时没有任何可以推导的参数，ident 相同时推导 args 即可。
    // 不能展开内部结构，例如 type node_t = struct{ptr<node_t> next}，其 reduction 后的类型是一个环。
    // dst 与 src 是否匹配由后续对实参的类型检查负责。
    if (dst.ident_kind == TYPE_IDENT_DEF) {
        if (!dst.args || dst.args->length == 0) {
            return true;
        }

        if (src.ident_kind == TYPE_IDENT_DEF && str_equal(dst.ident, src.ident)) {
            assert(src.args && src.args->length == dst.args->length);
            for (int i = 0; i < dst.args->length; ++i) {
                type_t *dst_arg = ct_list_value(dst.args, i);
                type_t *src_arg = ct_list_value(src.args, i);
                if (!type_generics(*dst_arg, *src_arg, generics_param_table)) {
                    return false;
                }
            }

            return true;
        }
    }

    if (dst.kind == TYPE_UNION) {
        type_union_t *dst_union = dst.union_;
        type_union_t *src_union = src.union_;
        if (dst_union->elements->length != src_union->elements->length) {
            return false;
        }

        for (int i = 0; i < dst_union->elements->length; i++) {
            type_t *dst_item = ct_list_value(dst_union->elements, i);
            type_t *src_item = ct_list_value(src_union->elements, i);
            if (!type_generics(*dst_item, *src_item, generics_param_table)) {
                return false;
            }
        }

        return true;
    }

    if (dst.kind == TYPE_MAP) {
        type_map_t *left_map_decl = dst.map;
        type_map_t *right_map_decl = src.map;

        if (!type_generics(left_map_decl->key_type, right_map_decl->key_type, generics_param_table)) {
            return false;
        }

        if (!type_generics(left_map_decl->value_type, right_map_decl->value_type, generics_param_table)) {
            return false;
        }

        return true;
    }

    if (dst.kind == TYPE_SET) {
        type_set_t *left_decl = dst.set;
        type_set_t *right_decl = src.set;

        if (!type_generics(left_decl->element_type, right_decl->element_type, generics_param_table)) {
            return false;
        }

        return true;
    }

    if (dst.kind == TYPE_CHAN) {
        type_chan_t *left_decl = dst.chan;
        type_chan_t *right_decl = src.chan;
        return type_generics(left_decl->element_type, right_decl->element_type, generics_param_table);
    }

    if (dst.kind == TYPE_VEC) {
        type_vec_t *left_list_decl = dst.vec;
        type_vec_t *right_list_decl = src.vec;
        return type_generics(left_list_decl->element_type, right_list_decl->element_type, generics_param_table);
    }

    if (dst.kind == TYPE_ARR) {
        type_array_t *left_array_decl = dst.array;
        type_array_t *right_array_decl = src.array;
        if (left_array_decl->length != right_array_decl->length) {
            return false;
        }
        return type_generics(left_array_decl->element_type, right_array_decl->element_type, generics_param_table);
    }

    if (dst.kind == TYPE_TUPLE) {
        type_tuple_t *left_tuple = dst.tuple;
        type_tuple_t *right_tuple = src.tuple;

        if (left_tuple->elements->length != right_tuple->elements->length) {
            return false;
        }
        for (int i = 0; i < left_tuple->elements->length; ++i) {
            type_t *left_item = ct_list_value(left_tuple->elements, i);
            type_t *right_item = ct_list_value(right_tuple->elements, i);
            if (!type_generics(*left_item, *right_item, generics_param_table)) {
                return false;
            }
        }
        return true;
    }

    if (dst.kind == TYPE_FN) {
        type_fn_t *left_type_fn = dst.fn;
        type_fn_t *right_type_fn = src.fn;
        if (!type_generics(left_type_fn->return_type, right_type_fn->return_type, generics_param_table)) {
            return false;
        }

        if (left_type_fn->param_types->length != right_type_fn->param_types->length) {
            return false;
        }

        if (left_type_fn->is_rest != right_type_fn->is_rest) {
            return false;
        }

        if (left_type_fn->is_errable != right_type_fn->is_errable) {
            return false;
        }

        if (left_type_fn->is_x != right_type_fn->is_x) {
            return false;
        }

        for (int i = 0; i < left_type_fn->param_types->length; ++i) {
            type_t *left_formal_type = ct_list_value(left_type_fn->param_types, i);
            type_t *right_formal_type = ct_list_value(right_type_fn->param_types, i);
            if (!type_generics(*left_formal_type, *right_formal_type, generics_param_table)) {
                return false;
            }
        }
        return true;
    }

    if (dst.kind == TYPE_STRUCT) {
        type_struct_t *left_struct = dst.struct_;
        type_struct_t *right_struct = src.struct_;
        if (left_struct->properties->length != right_struct->properties->length) {
            return false;
        }

        for (int i = 0; i < left_struct->properties->length; ++i) {
            struct_property_t *left_property = ct_list_value(left_struct->properties, i);
            struct_property_t *right_property = ct_list_value(right_struct->properties, i);

            // key 比较
            if (!str_equal(left_property->name, right_property->name)) {
                return false;
            }

            // type 比较
            if (!type_generics(left_property->type, right_property->type, generics_param_table)) {
                return false;
            }
        }

        return true;
    }

    if (dst.kind == TYPE_REF || dst.kind == TYPE_PTR) {
        type_t left_pointer = dst.ptr->value_type;
        type_t right_pointer = src.ptr->value_type;
        return type_generics(left_pointer, right_pointer, generics_param_table);
    }

    return true;
}

bool type_compare_no_ident(type_t dst, type_t src) {
    dst.ident = NULL;
    src.ident = NULL;
    dst.ident_kind = 0;
    src.ident_kind = 0;
    return type_compare(dst, src);
}

bool type_compare(type_t dst, type_t src) {
    table_t *visited = table_new();

    return type_compare_visited(dst, src, visited);
}

static bool type_compare_ident_args_visited(list_t *dst_args, list_t *src_args, table_t *visited) {
    int dst_len = dst_args ? dst_args->length : 0;
    int src_len = src_args ? src_args->length : 0;

    // NULL 与空列表视为等价
    if (dst_len != src_len) {
        return false;
    }

    for (int i = 0; i < dst_len; ++i) {
        type_t *dst_arg = ct_list_value(dst_args, i);
        type_t *src_arg = ct_list_value(src_args, i);
        if (!type_compare_visited(*dst_arg, *src_arg, visited)) {
            return false;
        }
    }

    return true;
}

/**
 * reduction 阶段就应该完成 cross left kind 的定位.
 * @param dst
 * @param src
 * @return
 */
bool type_compare_visited(type_t dst, type_t src, table_t *visited) {
    assertf(dst.status == REDUCTION_STATUS_DONE, "type '%s' not reduction", type_format(dst));
    assertf(src.status == REDUCTION_STATUS_DONE, "type '%s' not reduction", type_format(src));
    assertf(dst.kind != TYPE_UNKNOWN && src.kind != TYPE_UNKNOWN, "type unknown cannot infer");

    // all_t 可以匹配任何类型
    if (dst.ident_kind == TYPE_IDENT_BUILTIN && str_equal(dst.ident, ALL_T_IDENT)) {
        return true;
    }

    // fn_t 可以匹配任意 fn 类型
    if (dst.ident_kind == TYPE_IDENT_BUILTIN && str_equal(dst.ident, FN_T_IDENT) && src.kind == TYPE_FN) {
        return true;
    }

    // integer_t 可以匹配任意 int 类型
    if (dst.ident_kind == TYPE_IDENT_BUILTIN && str_equal(dst.ident, INTEGER_T_IDENT) && is_integer(src.kind)) {
        return true;
    }

    if (dst.ident_kind == TYPE_IDENT_BUILTIN && str_equal(dst.ident, FLOATER_T_IDENT) && is_float(src.kind)) {
        return true;
    }

    // ptr<t> 可以赋值为 null 以及 ref<t> 两种类型的值
    // 但是不能通过 as 转换为 ref<T> 和 null
    if (dst.kind == TYPE_PTR) {
        if (src.kind == TYPE_NULL) {
            return true;
        }

        if (src.kind == TYPE_REF) {
            type_t dst_ptr = dst.ptr->value_type;
            type_t src_ptr = src.ptr->value_type;
            return type_compare_visited(dst_ptr, src_ptr, visited);
        }
    }


    if (dst.kind == TYPE_FN && src.kind == TYPE_FN && dst.fn->env != src.fn->env) return false;

    // TYPE_IDENT_DEF 采用名义类型比较：ident + args
    bool dst_nominal = (dst.ident_kind == TYPE_IDENT_DEF && dst.kind != TYPE_UNION);
    bool src_nominal = (src.ident_kind == TYPE_IDENT_DEF && src.kind != TYPE_UNION);
    if (dst_nominal || src_nominal) {
        if (dst.ident == NULL || src.ident == NULL) {
            return false;
        }

        if (!str_equal(dst.ident, src.ident)) {
            return false;
        }

        if (!type_compare_ident_args_visited(dst.args, src.args, visited)) {
            return false;
        }

        return true;
    }

    // ident 递归打断
    if (dst.ident_kind == TYPE_IDENT_DEF) {
        if (table_exist(visited, dst.ident)) {
            return true;
        }

        table_set(visited, dst.ident, (void *) true);
    }


    if (dst.kind != src.kind) {
        return false;
    }

    if (ident_is_generics_param(&dst)) {
        if (!ident_is_generics_param(&src)) {
            return false;
        }

        return str_equal(dst.ident, src.ident);
    }

    // any 可以批判任何类型，即使右值是 any 或者 union，union 需要经过特殊的 union_to_any 转换
    if (dst.kind == TYPE_ANY) {
        return true;
    }

    if (dst.kind == TYPE_UNION) {
        type_union_t *left_union_decl = dst.union_;
        type_union_t *right_union_decl = src.union_;

        return type_union_compare(left_union_decl, right_union_decl, visited);
    }

    if (dst.kind == TYPE_TAGGED_UNION) {
        type_tagged_union_t *left = dst.tagged_union;
        type_tagged_union_t *right = src.tagged_union;

        if (left->elements->length != right->elements->length) {
            return false;
        }
        for (int i = 0; i < left->elements->length; ++i) {
            tagged_union_element_t *left_element = ct_list_value(left->elements, i);
            tagged_union_element_t *right_element = ct_list_value(right->elements, i);

            // key 比较
            if (!str_equal(left_element->tag, right_element->tag)) {
                return false;
            }

            // type 比较
            if (!type_compare_visited(left_element->type, right_element->type, visited)) {
                return false;
            }
        }

        return true;
    }

    if (dst.kind == TYPE_MAP) {
        type_map_t *left_map_decl = dst.map;
        type_map_t *right_map_decl = src.map;

        if (!type_compare_visited(left_map_decl->key_type, right_map_decl->key_type, visited)) {
            return false;
        }

        if (!type_compare_visited(left_map_decl->value_type, right_map_decl->value_type, visited)) {
            return false;
        }

        return true;
    }

    if (dst.kind == TYPE_SET) {
        type_set_t *left_decl = dst.set;
        type_set_t *right_decl = src.set;

        if (!type_compare_visited(left_decl->element_type, right_decl->element_type, visited)) {
            return false;
        }

        return true;
    }

    if (dst.kind == TYPE_CHAN) {
        type_chan_t *left_decl = dst.chan;
        type_chan_t *right_decl = src.chan;
        return type_compare_visited(left_decl->element_type, right_decl->element_type, visited);
    }

    if (dst.kind == TYPE_VEC) {
        type_vec_t *left_list_decl = dst.vec;
        type_vec_t *right_list_decl = src.vec;
        return type_compare_visited(left_list_decl->element_type, right_list_decl->element_type, visited);
    }

    if (dst.kind == TYPE_ARR) {
        type_array_t *left_array_decl = dst.array;
        type_array_t *right_array_decl = src.array;
        if (left_array_decl->length != right_array_decl->length) {
            return false;
        }
        return type_compare_visited(left_array_decl->element_type, right_array_decl->element_type, visited);
    }

    if (dst.kind == TYPE_TUPLE) {
        type_tuple_t *left_tuple = dst.tuple;
        type_tuple_t *right_tuple = src.tuple;

        if (left_tuple->elements->length != right_tuple->elements->length) {
            return false;
        }
        for (int i = 0; i < left_tuple->elements->length; ++i) {
            type_t *left_item = ct_list_value(left_tuple->elements, i);
            type_t *right_item = ct_list_value(right_tuple->elements, i);
            if (!type_compare_visited(*left_item, *right_item, visited)) {
                return false;
            }
        }
        return true;
    }

    if (dst.kind == TYPE_FN) {
        type_fn_t *left_type_fn = dst.fn;
        type_fn_t *right_type_fn = src.fn;
        if (!type_compare_visited(left_type_fn->return_type, right_type_fn->return_type, visited)) {
            return false;
        }

        if (left_type_fn->param_types->length != right_type_fn->param_types->length) {
            return false;
        }

        if (left_type_fn->is_rest != right_type_fn->is_rest) {
            return false;
        }

        if (left_type_fn->is_errable != right_type_fn->is_errable) {
            return false;
        }

        if (left_type_fn->is_x != right_type_fn->is_x) {
            return false;
        }

        for (int i = 0; i < left_type_fn->param_types->length; ++i) {
            type_t *left_formal_type = ct_list_value(left_type_fn->param_types, i);
            type_t *right_formal_type = ct_list_value(right_type_fn->param_types, i);
            if (!type_compare_visited(*left_formal_type, *right_formal_type, visited)) {
                return false;
            }
        }
        return true;
    }

    if (dst.kind == TYPE_STRUCT) {
        type_struct_t *left_struct = dst.struct_;
        type_struct_t *right_struct = src.struct_;
        if (left_struct->properties->length != right_struct->properties->length) {
            return false;
        }

        for (int i = 0; i < left_struct->properties->length; ++i) {
            struct_property_t *left_property = ct_list_value(left_struct->properties, i);
            struct_property_t *right_property = ct_list_value(right_struct->properties, i);

            // key 比较
            if (!str_equal(left_property->name, right_property->name)) {
                return false;
            }

            // type 比较
            if (!type_compare_visited(left_property->type, right_property->type, visited)) {
                return false;
            }
        }

        return true;
    }

    if (dst.kind == TYPE_REF || dst.kind == TYPE_PTR) {
        type_t left_pointer = dst.ptr->value_type;
        type_t right_pointer = src.ptr->value_type;
        return type_compare_visited(left_pointer, right_pointer, visited);
    }

    return true;
}

/**
 * foo(a) -> fn foo<T, U>
 * table_t 响应
 * @param m
 * @param temp_fn
 * @param call
 * @param return_target_type
 * @return
 */
static table_t *generics_args_table(module_t *m, ast_fndef_t *temp_fn, ast_call_t *call, type_t return_target_type) {
    assert(temp_fn->is_generics);

    // 进行参数解析，可以顺便使用 type_compare 了！
    table_t *args_table = table_new();
    int explicit_args_len = call->generics_args ? call->generics_args->length : 0;
    INFER_ASSERTF(explicit_args_len <= temp_fn->generics_params->length, "too many generics args");

    // 先按顺序灌入显式泛型参数，剩余参数再自动推导（支持 impl 类型参数前缀 + 方法参数推导）
    for (int i = 0; i < explicit_args_len; i++) {
        type_t *arg_type = ct_list_value(call->generics_args, i);
        reduction_at(m, arg_type);
        ast_generics_param_t *param = ct_list_value(temp_fn->generics_params, i);
        table_set(args_table, param->ident, arg_type);
    }

    if (explicit_args_len < temp_fn->generics_params->length) {
        // 避免脏数据污染 is_tpl 导致后续的 copy 异常
        ct_stack_t *stash_stack = m->infer_type_args_stack;
        m->infer_type_args_stack = NULL;

        // skip formal self param
        int formal_param_offset = 0;
        if (temp_fn->is_impl &&
            !temp_fn->is_static &&
            temp_fn->self_kind != PARAM_SELF_NULL &&
            !call->inject_self_arg) {
            formal_param_offset = 1;
        }

        for (int i = 0; i < call->args->length; i++) {
            bool is_spread = call->spread && (i == call->args->length - 1);

            ast_expr_t *arg = ct_list_value(call->args, i);
            // A nested generic call still needs its caller's type arguments.
            m->infer_type_args_stack = stash_stack;
            type_t arg_type = infer_right_expr(m, arg, type_kind_new(TYPE_UNKNOWN));
            m->infer_type_args_stack = NULL;

            type_t *formal_type = select_generics_fn_param(temp_fn, i + formal_param_offset, is_spread);
            INFER_ASSERTF(formal_type, "too many arguments");

            // copy 出来专用于 infer, 避免对 is_tpl 造成污染(is_tpl.status = done, 会导致后续的 copy 异常)
            type_t temp_type = type_copy(m, *formal_type);
            temp_type = reduction_type(m, temp_type);

            bool generics = type_generics(temp_type, arg_type, args_table);
            INFER_ASSERTF(generics, "cannot generics type from %s to %s", type_format(arg_type),
                          type_format(temp_type));
        }

        // 下面几个 target 类型对推导没有任何之之实质性帮助，所以直接跳过
        if (return_target_type.kind != TYPE_UNKNOWN &&
            return_target_type.kind != TYPE_VOID &&
            return_target_type.kind != TYPE_UNION &&
            return_target_type.kind != TYPE_ANY &&
            return_target_type.kind != TYPE_NULL) {
            type_t temp_type = type_copy(m, temp_fn->return_type);
            temp_type = reduction_type(m, temp_type);

            bool generics = type_generics(temp_type, return_target_type, args_table);
            INFER_ASSERTF(generics, "cannot generics type from %s", type_format(temp_type));
        }

        m->infer_type_args_stack = stash_stack;
    }

    // 判断泛型参数是否全部推断完成，并做约束校验
    for (int i = 0; i < temp_fn->generics_params->length; i++) {
        ast_generics_param_t *param = ct_list_value(temp_fn->generics_params, i);
        INFER_ASSERTF(table_exist(args_table, param->ident), "cannot infer generics param '%s'", param->ident);

        type_t *arg_type = table_get(args_table, param->ident);

        // TODO 这里只需要判断 contains
        generics_constraints_check(m, &param->constraints, arg_type);
    }

    return args_table;
}

static bool can_assign_to_interface(type_t t) {
    if (t.kind == TYPE_INTERFACE) {
        return false;
    }

    if (t.kind == TYPE_ANY) {
        return false;
    }

    // void 在泛型约束中可以赋值给 any
    if (t.kind == TYPE_VOID || t.kind == TYPE_NULL) {
        return false;
    }

    return true;
}

static bool can_assign_to_union(type_t t) {
    if (t.kind == TYPE_UNION || t.kind == TYPE_ANY) {
        return false;
    }

    // void 在泛型约束中可以赋值给 any
    if (t.kind == TYPE_VOID) {
        return false;
    }

    return true;
}

static bool can_assign_to_any(type_t t) {
    if (t.kind == TYPE_ANY) {
        return false;
    }

    if (t.kind == TYPE_VOID) {
        return false;
    }

    return true;
}

/**
 * 直接根据 arg 进行 hash
 * @param args
 * @return
 */
static char *generics_impl_args_hash(module_t *m, list_t *args) {
    char *str = "fn.";
    for (int i = 0; i < args->length; ++i) {
        type_t *arg_type = ct_list_value(args, i);
        reduction_at(m, arg_type);

        str = str_connect(str, itoa(type_hash(*arg_type)));
    }

    return itoa(hash_string(str));
}

static char *generics_args_hash(module_t *m, list_t *generics_params, table_t *arg_table) {
    char *str = "fn.";

    for (int i = 0; i < generics_params->length; ++i) {
        ast_generics_param_t *param = ct_list_value(generics_params, i);
        type_t *t = table_get(arg_table, param->ident);
        INFER_ASSERTF(t, "cannot infer generics param '%s'", param->ident);
        str = str_connect(str, itoa(type_hash(*t)));
    }

    return itoa(hash_string(str));
}

static char *rewrite_ident_use(module_t *m, char *old) {
    assert(m->current_fn);
    if (!m->current_fn->generics_args_hash) {
        return old;
    }

    //    assertf(!str_char(old, '#'), "repeat rewrite");
    return str_connect_by(old, m->current_fn->generics_args_hash, GEN_REWRITE_SEPARATOR);
}

static void rewrite_typedef(module_t *m, ast_typedef_stmt_t *stmt) {
    assert(m->current_fn);

    // 如果不存在 params_hash 表示当前 fndef 不存在基于泛型的重写，所以 alias 也不需要进行重写
    if (!m->current_fn->generics_args_hash) {
        return;
    }

    stmt->ident = str_connect_by(stmt->ident, m->current_fn->generics_args_hash, GEN_REWRITE_SEPARATOR);
    symbol_table_set(stmt->ident, SYMBOL_TYPE, stmt, true);
}

// A type declared in a generic fn is a type of its own in each specialized one, named by its hash. A type that comes with
// a type argument belongs to another fn and keeps its name.
static char *rewrite_type_use(module_t *m, char *ident) {
    ast_fndef_t *fn = m->current_fn;
    if (!fn || !fn->generics_args_hash) {
        return ident;
    }
    symbol_t *symbol = symbol_table_get_noref(ident);
    if (!symbol || !symbol->is_local) {
        return ident;
    }
    for (; fn && fn->generics_args_hash; fn = fn->callback_base) {
        char *own = str_connect_by(ident, fn->generics_args_hash, GEN_REWRITE_SEPARATOR);
        if (symbol_table_get_noref(own)) {
            return own;
        }
    }
    return ident;
}

static void rewrite_var_decl(module_t *m, ast_var_decl_t *var_decl) {
    assert(m->current_fn);
    if (!m->current_fn->generics_args_hash) {
        return;
    }

    var_decl->ident = str_connect_by(var_decl->ident, m->current_fn->generics_args_hash, GEN_REWRITE_SEPARATOR);

    // 进行符号表重新添加
    symbol_table_set(var_decl->ident, SYMBOL_VAR, var_decl, true);
}

static void infer_body(module_t *m, slice_t *body) {
    for (int i = 0; i < body->count; ++i) {
#ifdef DEBUG_INFER
        debug_stmt("INFER", body->list[i]);
#endif

        // switch 结构导向优化
        infer_stmt(m, body->take[i]);
    }
}

/**
 * 判断该类型是否能够帮助 var 进行推导
 * @param t
 * @return
 */
static bool type_confirmed(type_t t) {
    if (t.kind == TYPE_UNKNOWN) {
        return false;
    }

    // var a = []  这样就完全不知道是个啥。。。
    if (t.kind == TYPE_VEC) {
        type_vec_t *l = t.vec;
        if (l->element_type.kind == TYPE_UNKNOWN) {
            return false;
        }
    }

    if (t.kind == TYPE_MAP) {
        type_map_t *m = t.map;
        if (m->key_type.kind == TYPE_UNKNOWN) {
            return false;
        }
        if (m->value_type.kind == TYPE_UNKNOWN) {
            return false;
        }
    }

    if (t.kind == TYPE_SET) {
        type_set_t *m = t.set;
        if (m->element_type.kind == TYPE_UNKNOWN) {
            return false;
        }
    }

    if (t.kind == TYPE_TUPLE) {
        type_tuple_t *tuple = t.tuple;
        for (int i = 0; i < tuple->elements->length; ++i) {
            type_t *element_type = ct_list_value(tuple->elements, i);
            if (element_type->kind == TYPE_UNKNOWN) {
                return false;
            }
        }
    }

    return true;
}

/**
 * A shift of a value of type t. The CPU reads the low bits of a count only, so x << 32 of 32 bits would leave x as it is
 */
static void infer_shift_count(module_t *m, ast_expr_t *count, type_t t) {
    if (count->assert_type == AST_EXPR_AS) {
        count = &((ast_as_expr_t *) count->value)->src;
    }
    if (count->assert_type != AST_EXPR_LITERAL) {
        return;
    }
    int64_t n = literal_int64(((ast_literal_t *) count->value)->value, NULL);
    INFER_ASSERTF(n >= 0 && n < type_sizeof(t) * 8, "shift count %" PRId64 " out of range for type '%s'", n, type_format(t));
}

// What an index asks for, integer_t: an integer of any width. A number literal in an index is of this type.
static bool is_any_integer(type_t t) {
    return t.ident_kind == TYPE_IDENT_BUILTIN && str_equal(t.ident, INTEGER_T_IDENT);
}

// Infers a value that meets one of the joined type in a binary, a ternary or a match. An integer of another width that
// meets any integer is made an int: both are then of the same width.
static type_t infer_joined(module_t *m, ast_expr_t *expr, type_t joined) {
    type_t type = infer_right_expr(m, expr, joined);
    if (is_any_integer(joined) && !is_any_integer(type)) {
        *expr = ast_type_as(*expr, joined);
        return joined;
    }
    return type;
}

/**
 * @param expr
 * @return
 */
static type_t infer_binary(module_t *m, ast_binary_expr_t *expr, type_t target_type) {
    assert(target_type.kind != TYPE_UNION && target_type.kind != TYPE_ANY);

    type_t left_target_type = type_kind_new(TYPE_UNKNOWN);
    if (ast_is_arithmetic_op(expr->op)) {
        left_target_type = target_type;
    }

    // +/-/*/ ，由做表达式的类型决定, 并且如果左右表达式类型不一致，则抛出异常
    // A number literal on the left with nothing to type it takes the type of the right side, as one on the right takes
    // the left's: 10 * k is of k's type, as k * 10 is.
    // An index asks for any integer (integer_t), which types such a literal no more than nothing does. A shift's
    // count says nothing of the type shifted.
    bool any_integer = is_any_integer(left_target_type);
    if ((!is_number(left_target_type.kind) || any_integer) && expr->op != AST_OP_LSHIFT &&
        expr->op != AST_OP_RSHIFT && ast_is_number_literal(&expr->left) && !ast_is_number_literal(&expr->right)) {
        type_t right_first = infer_right_expr(m, &expr->right, any_integer ? left_target_type : type_kind_new(TYPE_UNKNOWN));
        if (is_number(right_first.kind)) left_target_type = right_first;
    }
    // A numeric operand inherits the type of a captured variable, never its storage.
    if (is_number(left_target_type.kind)) left_target_type.in_heap = false;
    type_t left_type = infer_right_expr(m, &expr->left, left_target_type);
    INFER_ASSERTF(left_type.kind != TYPE_UNKNOWN, "unknown binary expr left type");

    type_t right_target_type = type_kind_new(TYPE_UNKNOWN);
    if (left_type.kind != TYPE_UNION && left_type.kind != TYPE_ANY) {
        right_target_type = left_type;
    }
    if (is_number(right_target_type.kind)) right_target_type.in_heap = false;
    type_t right_type = infer_joined(m, &expr->right, right_target_type);

    // left type 和 right type 必须相同
    if (!type_compare(left_type, right_type)) {
        INFER_ASSERTF(false, "binary type inconsistency, left is '%s', right is '%s'", type_origin_format(left_type),
                      type_origin_format(right_type));
    }

    // 目前 binary 的两侧符号只支持 int 和 float
    if (is_number(left_type.kind)) {
        // 右值也必须是 number
        INFER_ASSERTF(is_number(right_type.kind),
                      "binary operator '%s' only support number operand, actual '%s %s %s'",
                      ast_expr_op_str[expr->op],
                      type_format(left_type),
                      ast_expr_op_str[expr->op],
                      type_format(right_type));
    }

    if (left_type.kind == TYPE_STRING) {
        // 右值必须是 string
        INFER_ASSERTF(right_type.kind == TYPE_STRING,
                      "binary operator '%s' only support string operand, actual '%s %s %s'",
                      ast_expr_op_str[expr->op],
                      type_format(left_type),
                      ast_expr_op_str[expr->op],
                      type_format(right_type));
    }

    if (is_bool_operand_operator(expr->op)) {
        INFER_ASSERTF(left_type.kind == TYPE_BOOL && right_type.kind == TYPE_BOOL,
                      "binary operator '%s' only bool operand",
                      ast_expr_op_str[expr->op]);
    }

    // 位运算只能支持整形
    if (is_integer_operator(expr->op)) {
        INFER_ASSERTF(is_integer(left_type.kind) && is_integer(right_type.kind),
                      "binary operator '%s' only integer operand",
                      ast_expr_op_str[expr->op]);
    }

    if (expr->op == AST_OP_LSHIFT || expr->op == AST_OP_RSHIFT) {
        infer_shift_count(m, &expr->right, left_type);
    }

    if (ast_is_arithmetic_op(expr->op)) {
        return left_type;
    }

    if (ast_is_logic_op(expr->op)) {
        return type_kind_new(TYPE_BOOL);
    }

    INFER_ASSERTF(false, "unknown operator '%s'", ast_expr_op_str[expr->op]);
    exit(1);
}

/**
 *
 * 支持 integer/floater 类型之间相互进行转换
 * 支持 string 与 `[u8]` 类型之间相互转换
 * 支持 anyptr 与任意类型(除了 floater)之间相互转换
 * 后续联合类型断言也使用 as 语法
 *
 * 类型断言 type assert
 * i8|i16|i32 bar = 24
 * i16 foo = bar as i16
 * @param m
 * @param type_as
 * @return
 */
static type_t infer_as_expr(module_t *m, ast_expr_t *expr) {
    ast_as_expr_t *as_expr = expr->value;
    // An integer literal cast to an integer type is of that type, as in Rust: 0x9e3779b97f4a7c15 as u64
    type_t src_target = type_kind_new(TYPE_UNKNOWN);
    if (!as_expr->union_tag && as_expr->src.assert_type == AST_EXPR_LITERAL &&
        is_integer(((ast_literal_t *) as_expr->src.value)->kind)) {
        type_t target_type = reduction_type(m, as_expr->target_type);
        if (is_integer(target_type.kind)) src_target = target_type;
    }
    type_t src_type = infer_expr(m, &as_expr->src, src_target, type_kind_new(TYPE_UNKNOWN));
    INFER_ASSERTF(src_type.kind != TYPE_UNKNOWN, "unknown as source type");
    as_expr->src.type = src_type;

    // as union tag
    if (as_expr->union_tag) {
        INFER_ASSERTF(as_expr->src.type.kind == TYPE_TAGGED_UNION, "unexpected as expr");
        infer_tagged_union_element(m, as_expr->union_tag, as_expr->src.type);
        ast_tagged_union_t *tag = as_expr->union_tag->value;
        reduction_at(m, &tag->element->type);
        as_expr->target_type = tag->element->type;

        return tag->element->type;
    }

    type_t target_type = reduction_type(m, as_expr->target_type);
    as_expr->target_type = target_type;

    // anyptr 可以 as 为任意类型
    if (as_expr->src.type.kind == TYPE_ANYPTR && !is_float(target_type.kind)) {
        return target_type;
    }

    // A capturing closure is its fields, so its code address means nothing without them. libc.to_cfn reads
    // the first word of the value, which would be a captured field.
    INFER_ASSERTF(!(as_expr->src.type.kind == TYPE_FN && as_expr->src.type.fn->env && target_type.kind == TYPE_ANYPTR),
                  "cannot cast a capturing closure to anyptr, take its address with &closure");

    // 任意类型都可以 as anyptr
    if (!is_float(as_expr->src.type.kind) && target_type.kind == TYPE_ANYPTR) {
        return target_type;
    }

    // any 可以 as 为任意类型(除了 union)
    if (as_expr->src.type.kind == TYPE_ANY) {
        INFER_ASSERTF(target_type.kind != TYPE_UNION, "cannot convert any type to union type");
        return target_type;
    }

    // union(any) 可以 as 为任意类型
    if (as_expr->src.type.kind == TYPE_UNION) {
        INFER_ASSERTF(target_type.kind != TYPE_UNION, "cannot convert union type to union type");

        // target_type 必须包含再 union 中
        INFER_ASSERTF(union_type_contains(as_expr->src.type.union_, target_type),
                      "type '%s' not contains in union type",
                      type_format(target_type));

        return target_type;
    }

    // interface 可以 as 为任意类型(前提是实现了 interface)
    if (as_expr->src.type.kind == TYPE_INTERFACE) {
        type_t temp_target_type = target_type;
        if (target_type.kind == TYPE_REF || target_type.kind == TYPE_PTR) {
            temp_target_type = target_type.ptr->value_type;
        }

        INFER_ASSERTF(temp_target_type.ident && temp_target_type.ident_kind == TYPE_IDENT_DEF,
                      "type '%s' not impl interface '%s'",
                      type_format(temp_target_type), type_format(src_type));

        // 检测 target type 是否实现了 src interface type，并且编译时需要进行特殊处理
        symbol_t *s = symbol_table_get(temp_target_type.ident);
        assert(s && s->type == SYMBOL_TYPE);
        ast_typedef_stmt_t *typedef_stmt = s->ast_value;

        bool found = check_impl_interface_contains(m, typedef_stmt, &src_type);
        // 禁止鸭子类型
        INFER_ASSERTF(found, "type '%s' not impl '%s' interface", src_type.ident, src_type.ident);

        return target_type;
    }

    // 特殊类型转换 string -> [u8]
    if (as_expr->src.type.kind == TYPE_STRING && is_vec_u8(target_type)) {
        return target_type;
    }

    if (is_vec_u8(as_expr->src.type) && target_type.kind == TYPE_STRING) {
        return target_type;
    }

    // number 之间可以相互进行类型转换
    if (is_number(as_expr->src.type.kind) && is_number(target_type.kind)) {
        return target_type;
    }

    if (target_type.kind == TYPE_FN && as_expr->src.type.kind == TYPE_FN) {
        target_type = reduction_type(m, bind_callback(target_type, as_expr->src.type));
        as_expr->target_type = target_type;
    }

    // 任意类型都可以转换为 typedef ident 类型，只要原始 kind 类型匹配即可.
    if (target_type.ident_kind == TYPE_IDENT_DEF) {
        char *ident = target_type.ident;
        type_ident_kind ident_kind = target_type.ident_kind;
        list_t *args = target_type.args;

        // 原始类型匹配
        if (type_compare_no_ident(target_type, as_expr->src.type)) {
            as_expr->src.type.ident = ident;
            as_expr->src.type.ident_kind = ident_kind;
            as_expr->src.type.args = args;
            return target_type;
        }
    }

    // ident 可以转换为 builtin 类型, 从而继承 builtin 的 impl fn, 在 self arg 传参时需要处理
    if (as_expr->src.type.ident_kind == TYPE_IDENT_DEF && target_type.ident_kind == TYPE_IDENT_BUILTIN) {
        if (type_compare_no_ident(target_type, as_expr->src.type)) {
            as_expr->src.type.ident = target_type.ident;
            as_expr->src.type.ident_kind = target_type.ident_kind;
            as_expr->src.type.args = target_type.args;
            return target_type;
        }
    }

    // enum origin cast
    if (as_expr->src.type.kind == TYPE_ENUM) {
        type_enum_t *enum_type = as_expr->src.type.value;

        if (type_compare(enum_type->element_type, target_type)) {
            return target_type;
        }
    }


    INFER_ASSERTF(false, "cannot casting to '%s'", type_format(target_type));
    return target_type;
}

static type_t infer_new_expr(module_t *m, ast_new_expr_t *new_expr) {
    new_expr->type = reduction_type(m, new_expr->type);

    if (new_expr->type.kind == TYPE_STRUCT) {
        type_struct_t *type_struct = new_expr->type.struct_;
        if (new_expr->properties) {
            new_expr->properties = infer_struct_properties(m, type_struct, new_expr->properties);
        } else {
            // set default properties
            new_expr->properties = infer_struct_properties(m, type_struct, ct_list_new(sizeof(struct_property_t)));
        }
    } else if (new_expr->type.kind == TYPE_FN) {
        // new T(f): f, any fn of the signature T, a closure too, moves to the heap with its entry
        INFER_ASSERTF(new_expr->default_expr, "new %s needs the fn to store", type_format(new_expr->type));
        type_t fn = infer_right_expr(m, new_expr->default_expr, type_kind_new(TYPE_UNKNOWN));
        INFER_ASSERTF(fn_signature_of(new_expr->type, fn), "type inconsistency, expect=%s, actual=%s",
                      type_format(new_expr->type), type_format(fn));
        new_expr->box_type = fn_box_type(m, fn);
    } else {
        // only scalar type can use new
        INFER_ASSERTF(new_expr->type.storage_kind != STORAGE_KIND_PTR,
                      "'new' operator can only be used with scalar types");
        if (new_expr->default_expr) {
            infer_right_expr(m, new_expr->default_expr, new_expr->type);
        }
    }


    return reduction_type(m, type_refof(new_expr->type));
}


// a value the gc manages, or one that can hold such a value
static bool type_holds_gc_value(type_t t) {
    switch (t.kind) {
        case TYPE_STRING:
        case TYPE_VEC:
        case TYPE_MAP:
        case TYPE_SET:
        case TYPE_REF:
        case TYPE_CHAN:
        case TYPE_COROUTINE_T:
        case TYPE_ANY:
        case TYPE_INTERFACE:
            return true;
        case TYPE_FN:
            return !t.fn->is_x || (t.fn->env && type_holds_gc_value((type_t) {.kind = TYPE_STRUCT, .struct_ = t.fn->env}));
        case TYPE_ARR:
            return type_holds_gc_value(t.array->element_type);
        case TYPE_TUPLE:
            for (int i = 0; i < t.tuple->elements->length; ++i) {
                if (type_holds_gc_value(*(type_t *) ct_list_value(t.tuple->elements, i))) {
                    return true;
                }
            }
            return false;
        case TYPE_UNION:
            for (int i = 0; i < t.union_->elements->length; ++i) {
                if (type_holds_gc_value(*(type_t *) ct_list_value(t.union_->elements, i))) {
                    return true;
                }
            }
            return false;
        case TYPE_STRUCT:
            for (int i = 0; i < t.struct_->properties->length; ++i) {
                struct_property_t *p = ct_list_value(t.struct_->properties, i);
                if (type_holds_gc_value(p->type)) {
                    return true;
                }
            }
            return false;
        case TYPE_TAGGED_UNION:
            for (int i = 0; i < t.tagged_union->elements->length; ++i) {
                tagged_union_element_t *e = ct_list_value(t.tagged_union->elements, i);
                if (type_holds_gc_value(e->type)) {
                    return true;
                }
            }
            return false;
        default:
            return false;
    }
}

/**
 * change to block expr
 * @param m
 * @param pVoid
 * @return
 */
static type_t infer_async(module_t *m, ast_expr_t *expr, type_t target_type) {
    ast_macro_async_t *co_expr = expr->value;

    // Generic calls need the types of the copied arguments to select an instance.
    ast_call_t *origin = co_expr->origin_call;
    if (origin->left.assert_type == AST_EXPR_IDENT) {
        symbol_t *symbol = symbol_table_get_noref(((ast_ident *) origin->left.value)->literal);
        if (symbol && symbol->type == SYMBOL_FN && ((ast_fndef_t *) symbol->ast_value)->is_generics &&
            !origin->generics_args) {
            for (int i = 0; i < co_expr->args_copy_stmts->count; ++i) {
                ast_stmt_t *stmt = co_expr->args_copy_stmts->take[i];
                ast_vardef_stmt_t *arg = stmt->value;
                arg->var_decl.type = infer_right_expr(m, arg->right, type_kind_new(TYPE_UNKNOWN));
            }
        }
    }
    type_fn_t *type_fn = infer_call_left(m, origin, type_kind_new(TYPE_UNKNOWN));

    // go is the only way .x calls .n. the arguments and the result cross in memory the gc does not see
    if (m->is_x) {
        INFER_ASSERTF(!type_fn->is_x, "go in .x can only start a .n fn, '%s' is .x",
                      type_fn->fn_name ? type_fn->fn_name : "lambda");

        // the params, then the value the fn returns
        int64_t count = type_fn->param_types->length;
        for (int i = 0; i <= count; ++i) {
            type_t t = type_fn->return_type;
            if (i < count) {
                t = *(type_t *) ct_list_value(type_fn->param_types, i);
            } else if (is_errable_return(type_fn)) {
                t = errable_value_type(t);
            }
            INFER_ASSERTF(!type_holds_gc_value(t), "go in .x cannot pass or return gc type '%s'", type_format(t));
        }
    }

    int self_count = origin->inject_self_arg ? 1 : 0; // the receiver of a method, the copies are of the args after it
    for (int i = 0; i < co_expr->args_copy_stmts->count; ++i) {
        ast_stmt_t *stmt = co_expr->args_copy_stmts->take[i];
        assert(stmt->assert_type == AST_STMT_VARDEF);
        ast_vardef_stmt_t *vardef = stmt->value;
        bool is_spread = origin->spread && (i + self_count == origin->args->length - 1);
        type_t *arg_type = select_fn_param(type_fn, i + self_count, is_spread);
        vardef->var_decl.type = *arg_type;
    }

    infer_body(m, co_expr->args_copy_stmts);

    if (co_expr->flag_expr == NULL) {
        co_expr->flag_expr = ast_int_expr(expr->line, expr->column, 0);
    }

    infer_right_expr(m, co_expr->flag_expr, type_kind_new(TYPE_INT));

    // The call runs inside the .n coroutine entry, even when launched by .x.
    type_fn = infer_call_args(m, origin, type_fn);
    origin->return_type = type_fn->return_type;
    co_expr->return_type = type_fn->return_type;
    // the runtime takes the error of a coroutine from the errable<void,errset_t> its fn returns, so only
    // a fn():void! runs without a wrapping closure
    bool is_errable_void = false;
    if (is_errable_return(type_fn)) {
        is_errable_void = errable_value_type(co_expr->return_type).kind == TYPE_VOID &&
                          str_equal(errable_error_type(co_expr->return_type).ident, ERRSET_IDENT);
        co_expr->return_type = errable_value_type(co_expr->return_type);
    }

    // a go statement: nobody holds the future, so there is none
    bool detached = m->fake_stmt_expr == expr;

    // 快速线路: 无参数，无返回值处理，无挟持外部变量，可以作为纯函数进行快速 coroutine 触发
    ast_expr_t *callee = &origin->left;
    if (detached && is_errable_void && origin->args->length == 0 &&
        callee->assert_type == AST_EXPR_IDENT &&
        symbol_table_get(((ast_ident *) callee->value)->literal)->type == SYMBOL_FN) {
        return type_kind_new(TYPE_UNKNOWN);
    }

    // -------------------------------------------- 消除 ast_async_t, 直接改造成 call async----------------------------------------------------------

    // Only coroutine entries cross the runtime boundary with a code pointer.
    bool discard = co_expr->return_type.kind == TYPE_VOID || detached;
    ast_fndef_t *entry = discard ? co_expr->closure_fn_void : co_expr->closure_fn;
    infer_fn_decl(m, entry, type_kind_new(TYPE_UNKNOWN));
    infer_captures(m, entry);
    ast_expr_t first_arg = {
        .line = expr->line,
        .column = expr->column,
        .assert_type = AST_FNDEF,
        .type = type_kind_new(TYPE_ANYPTR),
        .value = entry,
    };
    char *async_ident = m->is_x ? BUILTIN_CALL_X_ASYNC : BUILTIN_CALL_ASYNC;
    if (detached) async_ident = BUILTIN_CALL_ASYNC_DETACHED;

    ast_call_t *call_expr = NEW(ast_call_t);
    call_expr->left = *ast_ident_expr(expr->line, expr->column, async_ident);

    call_expr->args = ct_list_new(sizeof(ast_expr_t));
    ct_list_push(call_expr->args, &first_arg); // ast_fndef
    ct_list_push(call_expr->args, co_expr->flag_expr);

    // 泛型参数
    if (!detached) {
        call_expr->generics_args = ct_list_new(sizeof(type_t));
        ct_list_push(call_expr->generics_args, &co_expr->return_type);
    }

    ast_expr_t *new_call_expr = NEW(ast_expr_t);
    new_call_expr->line = expr->line;
    new_call_expr->column = expr->column;
    new_call_expr->assert_type = AST_CALL;
    new_call_expr->value = call_expr;

    type_t result_type = infer_right_expr(m, new_call_expr, type_kind_new(TYPE_UNKNOWN));

    // change to block
    ast_block_expr_t *block_expr = NEW(ast_block_expr_t);

    block_expr->body = co_expr->args_copy_stmts;

    // add break expr
    ast_stmt_t *ret_stmt = NEW(ast_stmt_t);
    ret_stmt->line = new_call_expr->line;
    ret_stmt->column = new_call_expr->column;

    ast_ret_stmt_t *_ret = NEW(ast_ret_stmt_t);
    _ret->expr = *new_call_expr;
    ret_stmt->assert_type = AST_STMT_RET;
    ret_stmt->value = _ret;

    stack_push(m->current_fn->ret_target_types, &target_type);
    infer_ret(m, _ret);
    stack_pop(m->current_fn->ret_target_types);

    slice_push(block_expr->body, ret_stmt);

    expr->assert_type = AST_EXPR_BLOCK;
    expr->value = block_expr;

    return call_expr->return_type;
}

/**
 * @param m
 * @param match
 * @param target_type
 * @return
 */
static type_t infer_match(module_t *m, ast_match_t *match, type_t target_type) {
    // target 约束了 exec 的返回类型
    // subject 约束 case 的类型

    // 不存在 subject_type 时，case 的类型必须是 bool，否则和 subject_type 一致，其中 is xxx 特殊处理
    type_t subject_type = type_kind_new(TYPE_BOOL);
    if (match->subject) {
        subject_type = infer_right_expr(m, match->subject, type_kind_new(TYPE_UNKNOWN));
        INFER_ASSERTF(type_confirmed(subject_type), "match subject type not confirm");
    }

    stack_push(m->current_fn->ret_target_types, &target_type);

    table_t *exhaustive_table = table_new(); // key is hash for union, or value for enum

    bool has_default = false;

    // 类型一致
    SLICE_FOR(match->cases) {
        ast_match_case_t *match_case = SLICE_VALUE(match->cases);
        if (match_case->is_default) {
            has_default = true;
            goto DEFAULT_HANDLE;
        }

        for (int i = 0; i < match_case->cond_list->length; ++i) {
            ast_expr_t *cond_expr = ct_list_value(match_case->cond_list, i);

            // union/any 只能使用 is 匹配类型, 而不能进行值匹配
            if (subject_type.kind == TYPE_UNION || subject_type.kind == TYPE_TAGGED_UNION || subject_type.kind ==
                TYPE_ANY) {
                INFER_ASSERTF(cond_expr->assert_type == AST_EXPR_IS,
                              "match 'union' only support 'is' assert");
            }

            if (cond_expr->assert_type == AST_EXPR_IS) {
                INFER_ASSERTF(
                    subject_type.kind == TYPE_UNION || subject_type.kind == TYPE_INTERFACE || subject_type.kind ==
                    TYPE_TAGGED_UNION || subject_type.kind == TYPE_ANY,
                    "%s cannot use 'is' operator",
                    type_format(subject_type));

                ast_is_expr_t *match_is_expr = cond_expr->value;

                // 需要关联 subject
                if (subject_type.kind == TYPE_TAGGED_UNION) {
                    ast_is_expr_t *is_expr = cond_expr->value;
                    INFER_ASSERTF(is_expr->union_tag, "tagged union match is not match")
                    assert(match_is_expr->union_tag->assert_type == AST_EXPR_TAGGED_UNION_ELEMENT);
                    infer_tagged_union_element(m, is_expr->union_tag, subject_type);


                    infer_right_expr(m, cond_expr, type_kind_new(TYPE_BOOL));

                    ast_tagged_union_t *tagged_element = match_is_expr->union_tag->value;
                    table_set(exhaustive_table, tagged_element->tagged_name, cond_expr);
                } else {
                    infer_right_expr(m, cond_expr, type_kind_new(TYPE_UNKNOWN));
                    table_set(exhaustive_table, itoa(type_hash(match_is_expr->target_type)), cond_expr);
                }
                assert(cond_expr->type.kind == TYPE_BOOL);
            } else if (subject_type.kind == TYPE_ENUM) {
                if (cond_expr->assert_type == AST_EXPR_SELECT) {
                    ast_expr_select_t *select = cond_expr->value;
                    table_set(exhaustive_table, select->key, cond_expr);
                }

                infer_right_expr(m, cond_expr, subject_type);
            } else {
                infer_right_expr(m, cond_expr, subject_type);
            }
        }

    DEFAULT_HANDLE:
        infer_body(m, match_case->handle_body);
    }

    // default check
    if (!has_default) {
        do {
            if (subject_type.kind == TYPE_UNION) {
                for (int i = 0; i < subject_type.union_->elements->length; i++) {
                    type_t *element_type = ct_list_value(subject_type.union_->elements, i);
                    if (!table_exist(exhaustive_table, itoa(type_hash(*element_type)))) {
                        ANALYZER_ASSERTF(has_default,
                                         "match expression lacks a default case '_' and union element type lacks, for example 'is %s'",
                                         type_origin_format(*element_type))
                    }
                }

                break; // union completed
            }

            if (subject_type.kind == TYPE_TAGGED_UNION) {
                for (int i = 0; i < subject_type.tagged_union->elements->length; ++i) {
                    tagged_union_element_t *element = ct_list_value(subject_type.union_->elements, i);
                    if (!table_exist(exhaustive_table, element->tag)) {
                        ANALYZER_ASSERTF(has_default,
                                         "match expression lacks a default case '_' and tagged union element type lacks, for example 'is %s'",
                                         element->tag);
                    }
                }

                break;
            }

            // enum 穷尽检查
            if (subject_type.kind == TYPE_ENUM) {
                type_enum_t *type_enum = subject_type.enum_;
                for (int i = 0; i < type_enum->properties->length; i++) {
                    enum_property_t *prop = ct_list_value(type_enum->properties, i);
                    // tagged enum 使用 name 作为 key，简单 enum 使用 value 作为 key
                    if (!table_exist(exhaustive_table, prop->name)) {
                        ANALYZER_ASSERTF(has_default,
                                         "match expression lacks a default case '_' and enum value lacks, for example '%s'",
                                         prop->name)
                    }
                }

                break; // enum completed
            }

            ANALYZER_ASSERTF(has_default, "match expression lacks a default case '_'")
        } while (0);
    }

    stack_pop(m->current_fn->ret_target_types);
    return target_type;
}

static type_t infer_catch(module_t *m, ast_catch_t *catch_expr) {
    // A catch takes the error of the errable<T,E> call it follows: that call is inferred with its
    // error check off, and the calls in its arguments propagate as usual. As in infer_async,
    // infer_call_left runs first to see the fn and again in infer_call; a tagged union constructor
    // is not a call.
    ast_expr_t *try_expr = &catch_expr->try_expr;
    type_fn_t *type_fn = NULL;
    if (try_expr->assert_type == AST_CALL && !try_rewrite_tagged_union_call(m, try_expr, type_kind_new(TYPE_UNKNOWN))) {
        type_fn = infer_call_left(m, try_expr->value, type_kind_new(TYPE_UNKNOWN));
    }
    bool by_value = type_fn && is_errable_return(type_fn);

    type_t t;
    if (by_value) {
        t = infer_call(m, try_expr->value, type_kind_new(TYPE_UNKNOWN), false);
        try_expr->type = t;
    } else {
        t = infer_right_expr(m, try_expr, type_kind_new(TYPE_UNKNOWN));
    }

    // an index, map access, slice or `as` hands its panic to the catch right after it as a builtin errset
    type_t error_type = by_value ? errable_error_type(type_fn->return_type) : type_ident_new(ERRSET_IDENT, TYPE_IDENT_DEF);
    catch_expr->catch_err.type = reduction_type(m, error_type);

    rewrite_var_decl(m, &catch_expr->catch_err);


    stack_push(m->current_fn->ret_target_types, &t);
    infer_body(m, catch_expr->catch_body);
    stack_pop(m->current_fn->ret_target_types);

    return t;
}

static type_t infer_macro_default_expr(module_t *m, ast_macro_default_expr_t *expr) {
    expr->target_type = reduction_type(m, expr->target_type);
    return expr->target_type;
}

static type_t infer_is_expr(module_t *m, ast_is_expr_t *is_expr) {
    if (is_expr->src) {
        type_t t = infer_right_expr(m, is_expr->src, type_kind_new(TYPE_UNKNOWN));
        INFER_ASSERTF(t.kind == TYPE_UNION || t.kind == TYPE_TAGGED_UNION || t.kind == TYPE_INTERFACE ||
                      t.kind == TYPE_ANY,
                      "%s cannot use 'is' operator", type_format(t));

        if (is_expr->union_tag) {
            INFER_ASSERTF(t.kind == TYPE_TAGGED_UNION, "unexpected is expr");
            infer_tagged_union_element(m, is_expr->union_tag, t);
        }
    }

    if (is_expr->target_type.kind > 0) {
        is_expr->target_type = reduction_type(m, is_expr->target_type);
    }

    return type_kind_new(TYPE_BOOL);
}

static type_t infer_sizeof_expr(module_t *m, ast_macro_sizeof_expr_t *sizeof_expr, type_t target_type) {
    sizeof_expr->target_type = reduction_type(m, sizeof_expr->target_type);

    // literal 自动检测
    if (is_integer(target_type.kind) || target_type.kind == TYPE_ANYPTR) {
        return target_type;
    }

    return type_kind_new(TYPE_INT);
}

static type_t infer_reflect_hash_expr(module_t *m, ast_macro_reflect_hash_expr_t *reflect_expr) {
    reflect_expr->target_type = reduction_type(m, reflect_expr->target_type);
    return type_kind_new(TYPE_INT);
}

static type_t infer_type_eq_expr(module_t *m, ast_expr_t *expr) {
    ast_macro_type_eq_expr_t *type_eq = expr->value;

    type_eq->left_type = reduction_type(m, type_eq->left_type);
    type_eq->right_type = reduction_type(m, type_eq->right_type);

    bool eq = type_compare(type_eq->left_type, type_eq->right_type);
    ast_expr_t *bool_expr = ast_bool_expr(expr->line, expr->column, eq);

    // 直接改写 literal 表达式
    expr->value = bool_expr->value;
    expr->assert_type = bool_expr->assert_type;

    return type_kind_new(TYPE_BOOL);
}

// The address of a local scalar is taken, by a & or by the call of a method with a *self
static void mark_address_taken(ast_expr_t *operand) {
    if (operand->assert_type != AST_EXPR_IDENT || operand->type.storage_kind != STORAGE_KIND_DIR) {
        return;
    }
    symbol_t *s = symbol_table_get(((ast_ident *) operand->value)->literal);
    if (s->is_local && s->type == SYMBOL_VAR) {
        ((ast_var_decl_t *) s->ast_value)->address_taken = true;
    }
}

/**
 * unary
 * @param expr
 * @return
 */
static type_t infer_unary(module_t *m, ast_unary_expr_t *expr, type_t target_type) {
    INFER_ASSERTF(target_type.kind != TYPE_VOID, "operator cannot use void as target type");

    if (expr->op == AST_OP_NOT) {
        // bool 支持各种类型的 implicit type convert
        return infer_right_expr(m, &expr->operand, type_kind_new(TYPE_BOOL));
    }

    type_t operand_target_type = type_kind_new(TYPE_UNKNOWN);
    if (expr->op == AST_OP_NEG) {
        operand_target_type = target_type;
    }

    type_t operand_type = infer_right_expr(m, &expr->operand, operand_target_type);

    if ((expr->op == AST_OP_NEG) && !is_number(operand_type.kind)) {
        INFER_ASSERTF(false, "neg(-) must use in number，actual '%s'", type_format(operand_type));
    }

    // &var
    if (expr->op == AST_OP_LA) {
        INFER_ASSERTF(expr->operand.assert_type != AST_EXPR_LITERAL && expr->operand.assert_type != AST_CALL,
                      "cannot load address of an literal or call");

        mark_address_taken(&expr->operand);
        return type_ptrof(operand_type);
    }

    // *var
    if (expr->op == AST_OP_IA) {
        INFER_ASSERTF(operand_type.kind == TYPE_REF || operand_type.kind == TYPE_PTR,
                      "cannot dereference non-pointer type '%s'", type_format(operand_type));
        // a ref<fn(...)> holds the entry and the captures, not a fn value
        INFER_ASSERTF(operand_type.kind != TYPE_REF || operand_type.ptr->value_type.kind != TYPE_FN,
                      "cannot dereference '%s', call it as r()", type_format(operand_type));

        return operand_type.ptr->value_type;
    }

    return operand_type;
}

/**
 * Infer type for ternary conditional expression: condition ? consequent : alternate
 * Condition supports:
 * - bool type: used directly
 * - nullable type (T?): truthy if non-null, falsy if null
 * - pointer type (ptr<T>): truthy if non-null, falsy if null
 * Both branches must have compatible types.
 *
 * @param expr ternary expression
 * @param target_type expected result type
 * @return unified type of both branches
 */
static type_t infer_ternary(module_t *m, ast_ternary_expr_t *expr, type_t target_type) {
    // Infer condition type - it should be bool, or a nullable/pointer type for truthy/falsy check
    type_t cond_type = infer_right_expr(m, &expr->condition, type_kind_new(TYPE_UNKNOWN));

    // Validate condition type: must be bool, or ptr (for null check), or any nullable type
    bool valid_condition = cond_type.kind == TYPE_BOOL ||
                           cond_type.kind == TYPE_PTR ||
                           cond_type.kind == TYPE_ANYPTR;

    INFER_ASSERTF(valid_condition,
                  "ternary condition must be bool or nullable/pointer type, got '%s'",
                  type_format(cond_type));

    // Infer consequent with target_type hint
    type_t cons_type = infer_with_target(m, &expr->consequent, target_type, true);

    // Infer alternate with consequent type as hint for type unification
    type_t alt_type = infer_joined(m, &expr->alternate, cons_type);

    // Both branches must have compatible types
    INFER_ASSERTF(type_compare(cons_type, alt_type),
                  "ternary branches must have compatible types: '%s' vs '%s'",
                  type_format(cons_type), type_format(alt_type));

    return cons_type;
}

/**
 * use ident
 * @param expr
 * @return
 */
static type_t infer_ident(module_t *m, ast_ident *ident) {
    char *unique_ident = ident->literal;
    symbol_t *symbol = symbol_table_get(unique_ident);
    INFER_ASSERTF(symbol, "ident %s not found", unique_ident);

    // 引用了 local symbol 时则尝试对 ident 进行改写, 能够改写的前提是当前 infer 的 fn 是泛型 fn
    if (symbol->is_local) {
        ident->literal = rewrite_ident_use(m, ident->literal);
        // 基于重写过后的符号重新定位 symbol
        symbol = symbol_table_get(ident->literal);
        INFER_ASSERTF(symbol, "ident %s not found", ident->literal);
    }

    if (symbol->type == SYMBOL_VAR) {
        ast_var_decl_t *symbol_var = symbol->ast_value;

        reduction_at(m, &symbol_var->type); // 对全局符号表中的类型进行类型还原
        INFER_ASSERTF(symbol_var->type.kind != TYPE_UNKNOWN, "type of '%s' not confirmed", ident->display_literal);
        return symbol_var->type;
    }

    // 比如 print 和 println 都已经注册在了符号表中
    if (symbol->type == SYMBOL_FN) {
        ast_fndef_t *fndef = symbol->ast_value;
        if (fndef->is_generics) {
            INFER_ASSERTF(false, "generics fn `%s` cannot be passed as ident", fndef->fn_name)
        }
        if (fndef->is_local || fndef->generics_args_hash) {
            infer_fn_decl(m, fndef, type_kind_new(TYPE_UNKNOWN));
        } else {
            infer_declare(fndef, m->temp_worklist);
            infer_reach(fndef);
        }
        infer_factory(m, fndef);
        return fndef->type;
    }

    // an errset is a global name, linear turns it into its id
    if (symbol->type == SYMBOL_ERRSET) {
        return reduction_type(m, type_ident_new(ERRSET_IDENT, TYPE_IDENT_DEF));
    }

    INFER_ASSERTF(false, "unable to recognize symbol type");
    exit(1);
}

/**
 * arr or vec repeat new
 */
static type_t infer_vec_repeat_new(module_t *m, ast_expr_t *expr, type_t target_type) {
    ast_vec_repeat_new_t *repeat_new = expr->value;

    if (target_type.kind == TYPE_ARR) {
        expr->assert_type = AST_EXPR_ARRAY_REPEAT_NEW;


        type_array_t *type_array = NEW(type_array_t);

        type_array->element_type = target_type.array->element_type;

        // check default type
        infer_right_expr(m, &repeat_new->default_element, type_array->element_type);

        // check len type
        infer_right_expr(m, &repeat_new->length_expr, type_kind_new(TYPE_INT));
        INFER_ASSERTF(repeat_new->length_expr.assert_type == AST_EXPR_LITERAL,
                      "array length of the declaration must be a constant");
        ast_literal_t *literal = repeat_new->length_expr.value;
        int length = atoi(literal->value);

        INFER_ASSERTF(length > 0, "array length must be greater than 0");

        type_array->length = length;

        // 严格限定类型为 array
        type_t result = type_new(TYPE_ARR, type_array);
        result.status = REDUCTION_STATUS_UNDO;
        result.ident = target_type.ident; // literal new ident 直接继承
        result.ident_kind = target_type.ident_kind;
        result.args = target_type.args;

        return reduction_type(m, result);
    }

    type_vec_t *type_vec = NEW(type_vec_t);
    type_vec->element_type = type_kind_new(TYPE_UNKNOWN);
    if (target_type.kind == TYPE_VEC) {
        type_vec->element_type = target_type.vec->element_type;
    }

    // vec new change to vec_new call
    type_vec->element_type = infer_right_expr(m, &repeat_new->default_element, type_vec->element_type);

    ast_expr_select_t *select_expr = NEW(ast_expr_select_t);
    select_expr->left = *ast_ident_expr(expr->line, expr->column, "vec");
    select_expr->key = "new";
    select_expr->type_args = ct_list_new(sizeof(type_t));
    ct_list_push(select_expr->type_args, &type_vec->element_type);

    ast_expr_t select_ast = {0};
    select_ast.line = expr->line;
    select_ast.column = expr->column;
    select_ast.assert_type = AST_EXPR_SELECT;
    select_ast.value = select_expr;

    ast_call_t *call_expr = NEW(ast_call_t);
    call_expr->left = select_ast;
    call_expr->args = ct_list_new(sizeof(ast_expr_t));
    ct_list_push(call_expr->args, &repeat_new->default_element);
    ct_list_push(call_expr->args, &repeat_new->length_expr);
    call_expr->generics_args = NULL;
    call_expr->spread = false;

    expr->assert_type = AST_CALL;
    expr->value = call_expr;

    type_t result_type = infer_right_expr(m, expr, type_kind_new(TYPE_UNKNOWN));
    return result_type;
}

static type_t infer_vec_slice(module_t *m, ast_vec_slice_t *slice) {
    type_t vec_type = infer_right_expr(m, &slice->left, type_kind_new(TYPE_UNKNOWN));
    type_t start_type = infer_right_expr(m, &slice->start, type_integer_t_new());
    type_t end_type = infer_right_expr(m, &slice->end, type_integer_t_new());

    return vec_type;
}

/**
 * 这里如果有问题直接就退出了
 * [a, b(), c[1], d.foo]
 * @param list_new
 * @return
 */
static type_t infer_vec_new(module_t *m, ast_expr_t *expr, type_t target_type, type_t literal_refer) {
    ast_vec_new_t *vec_new = expr->value;

    if (target_type.kind == TYPE_ARR) {
        expr->assert_type = AST_EXPR_ARRAY_NEW; // 直接进行表达式类型的改写(vec_new 和 array_new 同构,所以可以这么做)

        // 严格限定类型为 array
        type_array_t *type_array = NEW(type_array_t);
        type_array->element_type = target_type.array->element_type;
        type_array->length = target_type.array->length;

        type_t result = type_new(TYPE_ARR, type_array);
        result.status = REDUCTION_STATUS_UNDO;
        result.ident = target_type.ident; // literal new ident 直接继承
        result.ident_kind = target_type.ident_kind;
        result.args = target_type.args;

        INFER_ASSERTF(vec_new->elements->length <= type_array->length,
                      "array literal length overflow, expect=%ld, actual=%ld", type_array->length,
                      vec_new->elements->length);
        if (vec_new->elements->length == 0) {
            return reduction_type(m, result);
        }

        for (int i = 0; i < vec_new->elements->length; ++i) {
            ast_expr_t *item_expr = ct_list_value(vec_new->elements, i);
            infer_right_expr(m, item_expr, type_array->element_type);
        }

        return reduction_type(m, result);
    }


    type_vec_t *type_vec = NEW(type_vec_t);

    // 初始化时类型未知
    type_vec->element_type = type_kind_new(TYPE_UNKNOWN);

    if (target_type.kind == TYPE_VEC) {
        // 如果 target 强制约定了类型则直接使用 target 的类型, 否则就自己推断
        // 考虑到 list_new 可能为空的情况，所以这里默认赋值一次
        type_vec->element_type = target_type.vec->element_type;
    } else if (literal_refer.kind == TYPE_ANY) {
        type_vec->element_type = literal_refer;
    }

    type_t result = type_new(TYPE_VEC, type_vec);
    result.status = REDUCTION_STATUS_UNDO;
    if (target_type.kind != TYPE_UNKNOWN) {
        result.ident = target_type.ident; // literal new ident 直接继承
        result.ident_kind = target_type.ident_kind;
        result.args = target_type.args;
    }
    if (vec_new->elements->length == 0) {
        INFER_ASSERTF(type_confirmed(type_vec->element_type), "vec element type not confirm");
        return reduction_type(m, result);
    }

    // target 类型不确定时，则按 list 首个元素类型进行推导
    if (type_vec->element_type.kind == TYPE_UNKNOWN) {
        ast_expr_t *item_expr = ct_list_value(vec_new->elements, 0);
        type_vec->element_type = infer_right_expr(m, item_expr, type_kind_new(TYPE_UNKNOWN));
    }

    for (int i = 0; i < vec_new->elements->length; ++i) {
        ast_expr_t *item_expr = ct_list_value(vec_new->elements, i);
        infer_right_expr(m, item_expr, type_vec->element_type);
    }

    return reduction_type(m, result);
}

static type_t infer_empty_curly_new(module_t *m, ast_expr_t *expr, type_t target_type, type_t literal_refer) {
    if (literal_refer.kind == TYPE_ANY) {
        expr->assert_type = AST_EXPR_MAP_NEW; // string:any
        type_map_t *type_map = NEW(type_map_t);
        type_map->key_type = type_kind_new(TYPE_STRING);
        type_map->value_type = literal_refer;
        return type_new(TYPE_MAP, type_map);
    }

    // 必须要 target 引导，才能确定具体的类型
    INFER_ASSERTF(target_type.kind > 0, "map key/value type cannot confirm");
    INFER_ASSERTF(target_type.kind == TYPE_MAP || target_type.kind == TYPE_SET, "{} cannot ref type %s",
                  type_format(target_type));

    if (target_type.kind == TYPE_MAP) {
        expr->assert_type = AST_EXPR_MAP_NEW;
    } else if (target_type.kind == TYPE_SET) {
        expr->assert_type = AST_EXPR_SET_NEW;
    }

    return target_type;
}

/**
 * {key: value, key(): value(), key[1]: value[1]}
 * @param map_new
 * @return
 */
static type_t infer_map_new(module_t *m, ast_map_new_t *map_new, type_t target_type, type_t literal_refer) {
    type_map_t *type_map = NEW(type_map_t);
    type_map->key_type = type_kind_new(TYPE_UNKNOWN);
    type_map->value_type = type_kind_new(TYPE_UNKNOWN);

    if (target_type.kind == TYPE_MAP) {
        // 考虑到 map 可能为空的情况，所以这里默认赋值一次, 如果为空就直接使用 target 的类型
        type_map->key_type = target_type.map->key_type;
        type_map->value_type = target_type.map->value_type;
    } else if (literal_refer.kind == TYPE_ANY) {
        type_map->key_type = type_kind_new(TYPE_STRING); // default to string?
        type_map->value_type = literal_refer;
    }

    type_t result = type_new(TYPE_MAP, type_map);
    result.status = REDUCTION_STATUS_UNDO;
    if (target_type.kind != TYPE_UNKNOWN) {
        result.ident = target_type.ident; // literal new ident 直接继承
        result.ident_kind = target_type.ident_kind;
        result.args = target_type.args;
    }

    if (map_new->elements->length == 0) {
        INFER_ASSERTF(type_confirmed(type_map->key_type), "map key type not confirm");
        INFER_ASSERTF(type_confirmed(type_map->value_type), "map value type not confirm");
        return reduction_type(m, result);
    }

    // 基于首个元素进行类型推断
    if (type_map->key_type.kind == TYPE_UNKNOWN) {
        ast_map_element_t *item = ct_list_value(map_new->elements, 0);
        type_map->key_type = infer_right_expr(m, &item->key, type_kind_new(TYPE_UNKNOWN));
        type_map->value_type = infer_right_expr(m, &item->value, type_kind_new(TYPE_UNKNOWN));
    }

    for (int i = 0; i < map_new->elements->length; ++i) {
        ast_map_element_t *item = ct_list_value(map_new->elements, i);
        infer_right_expr(m, &item->key, type_map->key_type);
        infer_right_expr(m, &item->value, type_map->value_type);
    }

    return reduction_type(m, result);
}

/**
 * {1, 2, a.b,value[1]}
 * @param set_new
 * @return
 */
static type_t infer_set_new(module_t *m, ast_set_new_t *set_new, type_t target_type) {
    type_set_t *type_set = NEW(type_set_t);
    type_set->element_type = type_kind_new(TYPE_UNKNOWN);

    // 右值如果有推荐的类型，则基于推荐类型做 infer, 此时可能会触发类型转换
    if (target_type.kind == TYPE_SET) {
        type_set->element_type = target_type.set->element_type;
    }

    type_t result = type_new(TYPE_SET, type_set);
    result.status = REDUCTION_STATUS_UNDO;
    if (target_type.kind != TYPE_UNKNOWN) {
        result.ident = target_type.ident; // literal new ident 直接继承
        result.ident_kind = target_type.ident_kind;
        result.args = target_type.args;
    }

    if (set_new->elements->length == 0) {
        INFER_ASSERTF(type_confirmed(type_set->element_type), "set element type not confirm");
        return reduction_type(m, result);
    }
    // target 类型不确定则按首个元素类型进行推导
    if (type_set->element_type.kind == TYPE_UNKNOWN) {
        ast_expr_t *item_expr = ct_list_value(set_new->elements, 0);
        type_set->element_type = infer_right_expr(m, item_expr, type_kind_new(TYPE_UNKNOWN));
    }

    for (int i = 0; i < set_new->elements->length; ++i) {
        ast_expr_t *expr = ct_list_value(set_new->elements, i);
        infer_right_expr(m, expr, type_set->element_type);
    }

    return reduction_type(m, result);
}

static list_t *infer_struct_properties(module_t *m, type_struct_t *type_struct, list_t *properties) {
    table_t *exists = table_new();
    for (int i = 0; i < properties->length; ++i) {
        struct_property_t *actual_property = ct_list_value(properties, i);
        struct_property_t *expect_property = type_struct_property(type_struct, actual_property->name);

        INFER_ASSERTF(expect_property, "not found property '%s'", actual_property->name);

        table_set(exists, actual_property->name, actual_property);

        // struct_decl 已经是被还原过的类型了
        infer_right_expr(m, actual_property->right, expect_property->type);

        // type 冗余,方便计算 size (不能用来计算 offset)
        actual_property->type = expect_property->type;
    }


    // struct 默认参数处理, 默认参数的 infer 已经提前完成了，所以这里不需要二次重复进行 infer_right_expr, see infer_default
    list_t *default_properties = type_struct->properties;
    for (int i = 0; i < default_properties->length; ++i) {
        struct_property_t *d = ct_list_value(default_properties, i);
        // 右值复制
        if (!d->right || table_exist(exists, d->name)) {
            continue;
        }
        table_set(exists, d->name, d);
        if (!d->right_ready) {
            void *origin = d->origin ? d->origin : d;
            d = COPY_NEW(struct_property_t, d);
            d->origin = origin;
            d->right = ast_expr_copy(m, d->right);
            infer_default(m, d);
            if (!d->right_ready) {
                ast_expr_t *right = d->right;
                m->current_line = right->line;
                m->current_column = right->column;
                INFER_ASSERTF(false, "the default value of struct field '%s' needs itself", d->name);
            }
        }

        ct_list_push(properties, d);
    }

    // check has default values.
    for (int i = 0; i < type_struct->properties->length; ++i) {
        struct_property_t *property = ct_list_value(type_struct->properties, i);
        if (table_exist(exists, property->name)) {
            continue;
        }

        // check can default value
        if (must_assign_value(property->type)) {
            INFER_ASSERTF(false, "struct field '%s' must be assigned default value", property->name,
                          type_origin_format(property->type));
        }
    }


    return properties;
}

/**
 * person{
 *  age = 1
 * }
 *
 * struct{
 *   int age
 * } {
 *  age = 1
 * }
 *
 * type<arg1,arg2>{
 * }
 *
 * vec<u8>{ // rewrite
 * }
 *
 * @param ast
 * @return
 */
static type_t infer_struct_new(module_t *m, ast_expr_t *expr) {
    ast_struct_new_t *ast = expr->value;

    // 对类型进行了实例化 alias<int> -> struct{int}
    ast->type = reduction_type(m, ast->type);

    INFER_ASSERTF(ast->type.kind == TYPE_STRUCT, "'%s' not struct, cannot struct new", type_format(ast->type));

    // exists 记录已经存在的参数用来辅助 struct 默认参数
    list_t *properties = ast->properties;
    type_struct_t *type_struct = ast->type.struct_;
    ast->properties = infer_struct_properties(m, type_struct, properties);


    return ast->type;
}

/**
 * a[b]  list/map/tuple 都将通过中括号的方式进行访问
 * @param expr
 * @return
 */
// (*p)[i] and (*p).x are p[i] and p.x: the element or the field is addressed through the pointer, the dereference
// would copy the array or the struct and an assignment would write to the copy
static void infer_strip_deref(ast_expr_t *left) {
    if (left->assert_type != AST_EXPR_UNARY) {
        return;
    }

    ast_unary_expr_t *unary = left->value;
    if (unary->op != AST_OP_IA) {
        return;
    }

    type_t pointer = unary->operand.type;
    if (pointer.kind != TYPE_PTR && pointer.kind != TYPE_REF) {
        return;
    }

    type_kind value_kind = pointer.ptr->value_type.kind;
    if (value_kind == TYPE_STRUCT || value_kind == TYPE_ARR) {
        *left = unary->operand;
    }
}

static type_t infer_access_expr(module_t *m, ast_expr_t *expr) {
    ast_access_t *access = expr->value;
    type_t left_type = infer_right_expr(m, &access->left, type_kind_new(TYPE_UNKNOWN));
    infer_strip_deref(&access->left);

    if (left_type.kind == TYPE_REF || left_type.kind == TYPE_PTR) {
        if (left_type.ptr->value_type.kind == TYPE_ARR) {
            left_type = left_type.ptr->value_type;
        }
    }

    // ast_access to ast_map_access
    if (left_type.kind == TYPE_MAP) {
        ast_map_access_t *map_access = NEW(ast_map_access_t);
        type_map_t *type_map = left_type.map;

        // 基于 map 编译 key
        infer_right_expr(m, &access->key, type_map->key_type);

        // 参数改写(这里照抄就行了)
        map_access->left = access->left;
        map_access->key = access->key;

        // access_map type 字段冗余 冗余字段处理
        map_access->key_type = type_map->key_type;
        map_access->value_type = type_map->value_type;
        expr->assert_type = AST_EXPR_MAP_ACCESS;
        expr->value = map_access;

        // 返回值
        return type_map->value_type;
    }

    if (left_type.kind == TYPE_VEC || left_type.kind == TYPE_STRING) {
        type_t key_type = infer_right_expr(m, &access->key, type_integer_t_new());

        // ast_access -> ast_list_access
        ast_vec_access_t *vec_access = NEW(ast_vec_access_t);

        type_t element_type = type_kind_new(TYPE_UINT8);
        if (left_type.kind == TYPE_VEC) {
            element_type = left_type.vec->element_type;
        }

        // 参数改写
        vec_access->left = access->left;
        vec_access->index = access->key;
        vec_access->element_type = element_type;

        expr->assert_type = AST_EXPR_VEC_ACCESS;
        expr->value = vec_access;

        return element_type;
    }

    if (left_type.kind == TYPE_ARR) {
        type_t key_type = infer_right_expr(m, &access->key, type_integer_t_new());

        ast_array_access_t *array_access = NEW(ast_array_access_t);

        type_array_t *type_array = left_type.array;
        array_access->left = access->left;
        array_access->index = access->key;
        array_access->element_type = type_array->element_type;
        expr->assert_type = AST_EXPR_ARRAY_ACCESS;
        expr->value = array_access;

        return type_array->element_type;
    }

    if (left_type.kind == TYPE_TUPLE) {
        type_t key_type = infer_right_expr(m, &access->key, type_kind_new(TYPE_INT));

        INFER_ASSERTF(access->key.assert_type = AST_EXPR_LITERAL, "tuple index field type must immediate value");

        type_tuple_t *type_tuple = left_type.tuple;

        ast_literal_t *index_literal = access->key.value; // 读取 index 的值
        INFER_ASSERTF(is_integer(index_literal->kind), "tuple index field must int immediate value");
        uint64_t index = atoi(index_literal->value);

        INFER_ASSERTF(index < type_tuple->elements->length, "tuple index field '%d' not in tuples", index);

        // 返回值的类型, get tuple element.
        type_t *type = ct_list_value(type_tuple->elements, index);

        ast_tuple_access_t *tuple_access = NEW(ast_tuple_access_t);
        tuple_access->left = access->left;
        tuple_access->index = index;
        tuple_access->element_type = *type;
        expr->assert_type = AST_EXPR_TUPLE_ACCESS;
        expr->value = tuple_access;

        return *type;
    }

    INFER_ASSERTF(false, "access only support must map|vec|tup, cannot '%s'", type_format(left_type));
    exit(1);
}

/**
 * foo.bar
 * foo[1].bar
 * foo().bar
 * self.test
 * xxx.len
 * color.RED (enum access)
 * @param select
 * @return
 */
static type_t infer_select_expr(module_t *m, ast_expr_t *expr) {
    ast_expr_select_t *select = expr->value;

    // 首先检查是否是 enum 类型访问: color.RED
    // 此时 select->left 是一个 ident，指向一个 enum 类型
    if (select->left.assert_type == AST_EXPR_IDENT) {
        ast_ident *left_ident = select->left.value;
        symbol_t *symbol = symbol_table_get(rewrite_type_use(m, left_ident->literal));

        if (symbol && symbol->type == SYMBOL_TYPE) {
            ast_typedef_stmt_t *typedef_stmt = symbol->ast_value;

            if (typedef_stmt->is_unreduced) infer_lock();
            type_t extract_type = reduction_type(m, typedef_stmt->type_expr);
            if (typedef_stmt->is_unreduced) infer_unlock();
            infer_add_log(typedef_stmt->infer_log);

            if (typedef_stmt->is_enum) {
                type_enum_t *type_enum = typedef_stmt->type_expr.value;

                // 查找 enum 成员（值已在 reduction_type 中计算完成）
                enum_property_t *found_property = NULL;
                for (int i = 0; i < type_enum->properties->length; ++i) {
                    enum_property_t *prop = ct_list_value(type_enum->properties, i);
                    if (str_equal(prop->name, select->key)) {
                        found_property = prop;
                        break;
                    }
                }

                INFER_ASSERTF(found_property, "enum '%s' has no member '%s'", left_ident->literal, select->key);

                // 将表达式改写为 literal
                ast_literal_t *literal = NEW(ast_literal_t);
                literal->kind = type_enum->element_type.kind;
                literal->value = malloc(64);
                snprintf(literal->value, 64, "%ld", found_property->value);

                expr->assert_type = AST_EXPR_LITERAL;
                expr->value = literal;

                type_t result_type = extract_type;
                result_type.ident = typedef_stmt->ident;
                result_type.ident_kind = TYPE_IDENT_DEF;
                return result_type;
            }
        }
    }

    infer_right_expr(m, &select->left, type_kind_new(TYPE_UNKNOWN));
    infer_strip_deref(&select->left);

    // infer 自动解引用
    // 不能直接改写 select->instance!
    type_t left_type = select->left.type;
    if (left_type.kind == TYPE_REF || left_type.kind == TYPE_PTR) {
        type_t value_type = select->left.type.ptr->value_type;
        if (value_type.kind == TYPE_STRUCT) {
            left_type = value_type;
        }
    }

    // TODO 在本次版本中，尝试不进行限制 raw ptr 的 . 语法，从而达到和 c 语言一样的效果
    //    INFER_ASSERTF(left_type.kind != TYPE_PTR,
    //                  "%s cannot use select '.' operator", type_format(left_type));

    // ast_access to ast_struct_access
    if (left_type.kind == TYPE_STRUCT) {
        // 经过上面对 infer_right_expr, 这里对 type 一定是 reduction 的
        type_struct_t *type_struct = left_type.struct_;
        struct_property_t *p = type_struct_property(type_struct, select->key);
        INFER_ASSERTF(p, "type %s no property '%s'", type_format(left_type), select->key);

        reduction_at(m, &p->type);

        // 改写
        ast_struct_select_t *struct_select = NEW(ast_struct_select_t);
        struct_select->instance = select->left; // 可能是 ref<struct>/ ptr<struct> / struct
        struct_select->key = select->key;
        struct_select->property = p;
        expr->assert_type = AST_EXPR_STRUCT_SELECT;
        expr->value = struct_select;


        return p->type;
    }

    INFER_ASSERTF(false, "no field named '%s' found in type '%s'", select->key, type_format(select->left.type));
    exit(1);
}

static ast_fndef_t *specialize_fn(module_t *m, ast_fndef_t *tpl_fn, char *symbol_name, char *args_hash,
                                  table_t *args_table, ast_fndef_t *callback_base, list_t *callback_args);

static ast_fndef_t *known_function(ast_expr_t *expr) {
    if (expr->type.fn->env) return symbol_table_get_noref(expr->type.fn->env->ident)->ast_value;
    if (expr->assert_type == AST_FNDEF) return expr->value;
    if (expr->assert_type != AST_EXPR_IDENT) return NULL;
    ast_ident *id = expr->value;
    symbol_t *symbol = symbol_table_get_noref(id->literal);
    if (symbol->type == SYMBOL_FN) return symbol->ast_value;
    if (symbol->type == SYMBOL_VAR) return ((ast_var_decl_t *) symbol->ast_value)->bound_fn;
    return NULL;
}

static type_fn_t *infer_call_args(module_t *m, ast_call_t *call, type_fn_t *target_type_fn) {
    // 由于支持 fndef is_rest 语言，所以实参的数量大于等于形参的数量
    if (!target_type_fn->is_rest && call->args->length > target_type_fn->param_types->length) {
        INFER_ASSERTF(false, "too many args");
    }
    if (!target_type_fn->is_rest &&
        call->args->length < target_type_fn->param_types->length) {
        INFER_ASSERTF(false, "not enough args");
    }

    if (call->spread && target_type_fn->is_rest) {
        INFER_ASSERTF(target_type_fn->param_types->length == call->args->length,
                      "spread operator '...' requires a function with rest parameters")
    }

    ast_fndef_t *base = call->left.type.kind == TYPE_FN ? known_function(&call->left) : NULL;
    char *key = NULL;
    for (int i = 0; i < call->args->length; ++i) {
        bool is_spread = call->spread && (i == call->args->length - 1);

        ast_expr_t *arg = ct_list_value(call->args, i);
        type_t *formal = select_fn_param(target_type_fn, i, is_spread);
        // Each declared callback binds independently, including ptr<fn(...)>.
        bool bind = false;
        if (base && base->callback_template && i < base->params->length) {
            ast_var_decl_t *original = ct_list_value(base->callback_template->params, i);
            bind = declares_callback(original->type);
        }
        type_t actual = infer_with_target(m, arg, *formal, bind);
        if (!bind || type_compare(*formal, actual)) continue;
        if (!key) key = base->symbol_name;
        key = dsprintf("%s.%d.%" PRId64, key, i, type_hash(actual));
    }
    if (!key) return target_type_fn;

    char *hash = itoa(hash_string(key));
    char *name = str_connect_by(base->callback_template->symbol_name, hash, GEN_REWRITE_SEPARATOR);
    ast_fndef_t *special = specialize_fn(m, base->callback_template, name, hash, base->generics_args_table, base,
                                         call->args);
    if (!target_type_fn->env) {
        call->left = *ast_ident_expr(call->left.line, call->left.column, special->symbol_name);
    }
    call->left.type = special->type;
    infer_factory(m, special);
    return special->type.fn;
}

static ast_fndef_t *generics_special_fn(module_t *m, ast_call_t *call, type_t target_type, ast_fndef_t *temp_fn) {
    assert(!temp_fn->is_local);
    assert(temp_fn->is_generics);
    assert(temp_fn->generics_params->length > 0);

    // 一般泛型函数需要进行类型推断
    table_t *args_table = generics_args_table(m, temp_fn, call, target_type);

    // 根据具体参数计算 args_hash
    char *args_hash = generics_args_hash(m, temp_fn->generics_params, args_table);
    char *symbol_name = str_connect_by(temp_fn->symbol_name, args_hash, GEN_REWRITE_SEPARATOR);

    // A constrained overload may supply the template for these type arguments.
    symbol_t *symbol = symbol_table_get(symbol_name);
    ast_fndef_t *tpl_fn = symbol ? symbol->ast_value : temp_fn;
    if (tpl_fn->infer.special_of) {
        tpl_fn = tpl_fn->infer.special_of;
    }
    return specialize_fn(m, tpl_fn, symbol_name, args_hash, args_table, NULL, NULL);
}

// tpl_fn for the type arguments, or for the fns in callback_args of a call of callback_base. The name stands for both, it
// is made once.
static ast_fndef_t *specialize_fn(module_t *m, ast_fndef_t *tpl_fn, char *symbol_name, char *args_hash,
                                  table_t *args_table, ast_fndef_t *callback_base, list_t *callback_args) {
    symbol_t *symbol = symbol_table_get_noref(symbol_name);
    ast_fndef_t *made = symbol ? symbol->ast_value : NULL;
    if (made && atomic_load_explicit(&made->infer.special_made, memory_order_acquire)) {
        infer_add_log(made->infer.special_log);
        return made;
    }

    // Most of the work is the copy, so it is made before the mutex is taken. Another thread may turn out to be first.
    ast_fndef_t *special_fn = ast_fndef_copy(m, tpl_fn);
    infer_lock();
    symbol = symbol_table_get_noref(symbol_name);
    made = symbol ? symbol->ast_value : NULL;
    // one that was left in an error is made anew, the error names the line that needs it
    if (made && made->infer.special_of && !infer_was_left(made->infer.special_by)) {
        infer_unlock();
        infer_add_log(made->infer.special_log);
        return made;
    }

    special_fn->infer.special_of = tpl_fn;
    special_fn->infer.special_by = infer_item;
    infer_log_t *log = infer_log;
    if (log) {
        infer_log = special_fn->infer.special_log = NEW(infer_log_t);
    }

    // 分配泛型参数，此时泛型函数中的 type_param 还没有进行特化处理
    special_fn->generics_args_hash = args_hash;
    special_fn->generics_args_table = args_table;
    special_fn->callback_base = callback_base;
    for (int i = 0; i < special_fn->params->length; ++i) {
        ast_var_decl_t *param = ct_list_value(special_fn->params, i);
        if (!declares_callback(param->type)) continue;
        if (!callback_base) {
            special_fn->callback_template = tpl_fn;
            break;
        }
        ast_expr_t *arg = ct_list_value(callback_args, i);
        if (callback_type(arg->type)) param->type = type_stored(arg->type);
    }

    // rewrite special fn
    special_fn->symbol_name = symbol_name;
    if (special_fn->receiver_wrapper_ident) {
        special_fn->receiver_wrapper_ident = str_connect_by(special_fn->receiver_wrapper_ident, args_hash,
                                                            GEN_REWRITE_SEPARATOR);
    }

    // 注册到全局符号表(还未基于 args_hash infer + reduction)
    assert(!special_fn->is_local);
    infer_add_symbol(symbol_table_put(special_fn->symbol_name, SYMBOL_FN, special_fn, false, special_fn->module,
                                      special_fn->is_pub));
    // 下面的 infer_fn_decl 会进行 special_fn->type 的类型推导
    special_fn->type.status = REDUCTION_STATUS_UNDO;

    // 基于 args_table 进行类型特化，包含 special_fn 和 child
    stack_push(m->infer_type_args_stack, special_fn->generics_args_table);
    infer_fn_decl(m, special_fn, type_kind_new(TYPE_UNKNOWN));
    if (callback_base && callback_base->type.fn->env) {
        // A specialized local callback uses the original fields with its own entry.
        special_fn->captures = callback_base->captures;
        special_fn->type.fn->env = COPY_NEW(type_struct_t, callback_base->type.fn->env);
        special_fn->type.fn->env->ident = symbol_name;
        special_fn->type = reduction_type(m, special_fn->type);
    }
    infer_add_fn(m, special_fn);

    for (int k = 0; k < special_fn->local_children->count; ++k) {
        ast_fndef_t *child = special_fn->local_children->take[k];
        // Each specialized body owns its local function symbols.
        child->generics_args_table = args_table;
        child->generics_args_hash = args_hash;
        child->callback_base = callback_base;
        child->symbol_name = str_connect_by(child->symbol_name, args_hash, GEN_REWRITE_SEPARATOR);
        infer_add_symbol(symbol_table_put(child->symbol_name, SYMBOL_FN, child, true, NULL, true));
    }

    stack_pop(m->infer_type_args_stack);

    infer_log = log;
    special_fn->infer.special_by = NULL;
    atomic_store_explicit(&special_fn->infer.special_made, true, memory_order_release);
    infer_unlock();
    infer_add_log(special_fn->infer.special_log);
    return special_fn;
}

static ast_expr_t *self_arg_rewrite(module_t *m, type_fn_t *type_fn, ast_expr_t *self_arg) {
    (void) m;
    type_t *self_param_type = ct_list_value(type_fn->param_types, 0);

    if (self_param_type->kind == TYPE_REF) {
        INFER_ASSERTF(self_arg->type.kind != TYPE_PTR,
                      "type mismatch: method requires `%s` receiver, got `%s`", type_format(*self_param_type),
                      type_format(self_arg->type));

        if (self_arg->type.kind == TYPE_REF || self_arg->type.storage_kind == STORAGE_KIND_PTR) {
            return self_arg;
        }

        INFER_ASSERTF(false, "type mismatch: method requires `%s` receiver, got `%s`",
                      type_format(*self_param_type), type_format(self_arg->type));
    }

    if (self_param_type->kind == TYPE_PTR) {
        if (self_arg->type.kind == TYPE_PTR || self_arg->type.kind == TYPE_REF) {
            return self_arg;
        }

        mark_address_taken(self_arg);
        return ast_load_addr(self_arg);
    }

    // value pass
    if (self_arg->type.kind == TYPE_PTR || self_arg->type.kind == TYPE_REF) {
        return ast_indirect_addr(self_arg);
    }

    return self_arg;
}

static bool select_left_is_type(module_t *m, ast_expr_select_t *select, type_t *out_type) {
    if (select->left.assert_type != AST_EXPR_IDENT) {
        return false;
    }
    ast_ident *left_ident = select->left.value;
    symbol_t *left_symbol = symbol_table_get(left_ident->literal);
    if (!left_symbol || left_symbol->type != SYMBOL_TYPE) {
        return false;
    }

    ast_typedef_stmt_t *typedef_stmt = left_symbol->ast_value;
    *out_type = type_ident_new(typedef_stmt->ident, TYPE_IDENT_DEF);
    if (select->type_args) {
        out_type->args = select->type_args;
    }

    return true;
}

static char *impl_symbol_name_new(char *impl_ident, char *method) {
    return str_connect_by(impl_ident, method, IMPL_CONNECT_IDENT);
}

static char *infer_method_access_name(ast_expr_t *receiver, char *method) {
    if (receiver->assert_type == AST_EXPR_IDENT) {
        ast_ident *ident = receiver->value;
        if (ident && ident->literal) {
            char *display_literal = ident->display_literal ? ident->display_literal : ident->literal;
            return str_connect_by(display_literal, method, ".");
        }
    }

    return method;
}

static bool impl_static_symbol_exists(module_t *m, type_t select_left_type, char *method) {
    type_t extract_type = select_left_type;
    if (select_left_type.kind == TYPE_REF || select_left_type.kind == TYPE_PTR) {
        extract_type = select_left_type.ptr->value_type;
    }

    if (!extract_type.ident) {
        return false;
    }

    char *impl_symbol_name = impl_symbol_name_new(extract_type.ident, method);
    symbol_t *s = NULL;

    if (extract_type.args) {
        char *arg_hash = generics_impl_args_hash(m, extract_type.args);
        char *impl_symbol_name_with_hash = str_connect_by(impl_symbol_name, arg_hash, GEN_REWRITE_SEPARATOR);
        s = symbol_table_get(impl_symbol_name_with_hash);
        if (s && s->type == SYMBOL_FN) {
            ast_fndef_t *fndef = s->ast_value;
            return fndef && fndef->is_static;
        }
    }

    s = symbol_table_get(impl_symbol_name);
    if (!s || s->type != SYMBOL_FN) {
        return false;
    }
    ast_fndef_t *fndef = s->ast_value;
    return fndef && fndef->is_static;
}

static bool try_rewrite_tagged_union_call(module_t *m, ast_expr_t *expr, type_t target_type) {
    (void) target_type;
    if (expr->assert_type != AST_CALL) {
        return false;
    }

    ast_call_t *call = expr->value;
    if (call->left.assert_type != AST_EXPR_SELECT) {
        return false;
    }

    ast_expr_select_t *select = call->left.value;
    type_t select_left_type;
    if (!select_left_is_type(m, select, &select_left_type)) {
        return false;
    }

    // static method priority over tagged union element
    if (impl_static_symbol_exists(m, select_left_type, select->key)) {
        return false;
    }
    symbol_t *symbol = symbol_table_get(select_left_type.ident);
    if (!symbol || symbol->type != SYMBOL_TYPE) {
        return false;
    }
    ast_typedef_stmt_t *typedef_stmt = symbol->ast_value;
    if (!typedef_stmt || !typedef_stmt->is_tagged_union) {
        return false;
    }

    ast_tagged_union_t *tagged_new = NEW(ast_tagged_union_t);
    tagged_new->union_type = select_left_type;
    tagged_new->tagged_name = select->key;
    tagged_new->arg = NULL;

    if (call->args->length > 0) {
        ast_expr_t *arg = ct_list_value(call->args, 0);
        if (call->args->length > 1) {
            ast_expr_t *tuple_arg = NEW(ast_expr_t);
            tuple_arg->line = arg->line;
            tuple_arg->column = arg->column;
            tuple_arg->assert_type = AST_EXPR_TUPLE_NEW;
            ast_tuple_new_t *tuple_new = NEW(ast_tuple_new_t);
            tuple_new->elements = call->args;
            tuple_arg->value = tuple_new;
            arg = tuple_arg;
        }
        tagged_new->arg = arg;
    }

    expr->assert_type = AST_EXPR_TAGGED_UNION_NEW;
    expr->value = tagged_new;
    return true;
}

static bool try_rewrite_tagged_union_select(module_t *m, ast_expr_t *expr, type_t target_type) {
    (void) target_type;
    if (expr->assert_type != AST_EXPR_SELECT) {
        return false;
    }

    ast_expr_select_t *select = expr->value;
    type_t select_left_type;
    if (!select_left_is_type(m, select, &select_left_type)) {
        return false;
    }

    // static method priority over tagged union element
    if (impl_static_symbol_exists(m, select_left_type, select->key)) {
        return false;
    }
    symbol_t *symbol = symbol_table_get(select_left_type.ident);
    if (!symbol || symbol->type != SYMBOL_TYPE) {
        return false;
    }
    ast_typedef_stmt_t *typedef_stmt = symbol->ast_value;
    if (!typedef_stmt || !typedef_stmt->is_tagged_union) {
        return false;
    }

    ast_tagged_union_t *tagged_new = NEW(ast_tagged_union_t);
    tagged_new->union_type = select_left_type;
    tagged_new->tagged_name = select->key;
    tagged_new->arg = NULL;

    expr->assert_type = AST_EXPR_TAGGED_UNION_NEW;
    expr->value = tagged_new;
    return true;
}

static inline void rewrite_generics_ident(module_t *m, ast_call_t *call, type_t target_type) {
    if (call->left.assert_type != AST_EXPR_IDENT) {
        return;
    }
    ast_ident *ident = call->left.value;
    symbol_t *s = symbol_table_get(ident->literal);
    INFER_ASSERTF(s, "symbol '%s' not found", ident->literal);

    // 可能是 local 闭包函数，此时 type 是一个 var
    if (s->is_local) {
        return;
    }

    // 可能是全局维度的闭包函数
    // INFER_ASSERTF(s->type == SYMBOL_FN, "ident '%s' call non-fn", ident->literal);
    if (s->type != SYMBOL_FN) {
        return;
    }

    ast_fndef_t *temp_fn = s->ast_value;
    if (!temp_fn->is_generics) {
        return;
    }

    // 由于存在函数重载，所以需要进行多次匹配找到最合适的 is_tpl 函数, 如果没有重载 temp_fndef 就是 tpl_fndef
    ast_fndef_t *special_fn = generics_special_fn(m, call, target_type, temp_fn);
    assert(special_fn->type.status == REDUCTION_STATUS_DONE);

    // call ident 重写, 从而能够正确的从符号表中检索到 special_fn
    ident->literal = special_fn->symbol_name;
}

// fn person_t<>.test() -> fn person_tx_test()
static type_fn_t *infer_impl_call_rewrite(module_t *m, ast_call_t *call, type_t target_type) {
    ast_expr_select_t *select = call->left.value;

    // 这里已经对 left 进行了类型推导，所以后续不需要在进行类型推导了
    bool left_is_type = false;
    type_t select_left_type;
    if (select_left_is_type(m, select, &select_left_type)) {
        left_is_type = true;

        // 类型参数校验：对于 impl 静态方法调用，需要校验类型参数数量
        ast_ident *left_ident = select->left.value;
        symbol_t *left_symbol = symbol_table_get(left_ident->literal);
        if (left_symbol && left_symbol->type == SYMBOL_TYPE) {
            ast_typedef_stmt_t *typedef_stmt = left_symbol->ast_value;
            int64_t expected = typedef_stmt->params ? typedef_stmt->params->length : 0;
            int64_t actual = select->type_args ? select->type_args->length : 0;
            if (expected != actual) {
                INFER_ASSERTF(false, "type '%s' expects %ld type argument(s), but got %ld",
                              typedef_stmt->ident, expected, actual);
            }
        }

        select_left_type = reduction_type(m, select_left_type);
    } else {
        select_left_type = infer_right_expr(m, &select->left, type_kind_new(TYPE_UNKNOWN));
    }

    type_t extract_type = select_left_type;
    if (select_left_type.kind == TYPE_REF || select_left_type.kind == TYPE_PTR) {
        extract_type = select_left_type.ptr->value_type;
    }

    // struct key call 不需要改写，可以直接通过 struct(进行简单的解构操作) 直接定位到
    if (extract_type.kind == TYPE_STRUCT && type_struct_property(extract_type.struct_, select->key)) {
        return NULL;
    }

    // 比如 int? 转换为 union 时就不存在 ident
    if (!extract_type.ident) {
        return NULL;
    }

    // must alloc in heap
    // INFER_ASSERTF(select_left_type.kind != TYPE_PTR, "%s cannot use impl call",
    //               type_format(select_left_type));


    // call 继承 select_left_type 的 args
    char *impl_ident = extract_type.ident;
    char *impl_symbol_name = impl_symbol_name_new(impl_ident, select->key);
    list_t *impl_gen_args = extract_type.args;
    symbol_t *s;
    ast_expr_t *self_arg = &select->left;

    s = symbol_table_get(impl_symbol_name);
    if (!s) {
        if (extract_type.kind != TYPE_IDENT) {
            // ident to default kind(need args)
            type_t builtin_type = type_copy(m, extract_type);
            builtin_type.ident = NULL;
            builtin_type.ident_kind = 0;
            builtin_type.args = NULL;
            builtin_type.status = REDUCTION_STATUS_UNDO;

            // 继承原始类型实现, 比如 type custom_vec = vec,  可以使用 vec.push vec.append 等
            builtin_type = reduction_type(m, builtin_type);
            if (builtin_type.ident && builtin_type.ident_kind == TYPE_IDENT_BUILTIN) {
                impl_ident = builtin_type.ident;
                impl_gen_args = builtin_type.args;
                impl_symbol_name = impl_symbol_name_new(impl_ident, select->key);
                s = symbol_table_get(impl_symbol_name);
            }

            if (s) {
                // 调整原始 extract_type 为 builtin type
                if (select_left_type.kind == TYPE_REF || select_left_type.kind == TYPE_PTR) {
                    // a pointer of its own, the declaration of the receiver has the other one
                    self_arg->type.ptr = NEW(type_ptr_t);
                    self_arg->type.ptr->value_type = builtin_type;
                } else {
                    self_arg->type = builtin_type;
                }
            }
        }

        INFER_ASSERTF(s, "type '%s' not impl '%s' fn", type_format(extract_type), select->key);
    }

    // 跨 module 方法调用, 检查方法可见性
    if (!symbol_accessible_from(s, m)) {
        char *display_ident = infer_method_access_name(&select->left, select->key);
        INFER_ASSERTF(false, "%s undefined (cannot refer to unexported method %s)", display_ident, select->key);
    }

    // rewrite call left ident, 延迟到 call left fn type 确定后再做
    call->left = *ast_ident_expr(call->left.line, call->left.column, impl_symbol_name);

    // impl type 的泛型参数位于前缀，后接 call 显式传入的方法泛型参数（如果有）
    list_t *explicit_generics_args = NULL;
    if (impl_gen_args || call->generics_args) {
        explicit_generics_args = ct_list_new(sizeof(type_t));
    }
    if (impl_gen_args) {
        for (int i = 0; i < impl_gen_args->length; ++i) {
            type_t *arg = ct_list_value(impl_gen_args, i);
            ct_list_push(explicit_generics_args, arg);
        }
    }
    if (call->generics_args) {
        for (int i = 0; i < call->generics_args->length; ++i) {
            type_t *arg = ct_list_value(call->generics_args, i);
            ct_list_push(explicit_generics_args, arg);
        }
    }
    call->generics_args = explicit_generics_args;

    rewrite_generics_ident(m, call, target_type);

    type_t left_type = infer_right_expr(m, &call->left, type_kind_new(TYPE_UNKNOWN));
    if (left_type.kind == TYPE_REF) left_type = left_type.ptr->value_type;
    INFER_ASSERTF(left_type.kind == TYPE_FN, "cannot call non-fn");
    assert(left_type.fn);

    if (left_is_type && left_type.fn->self_kind != PARAM_SELF_NULL) {
        INFER_ASSERTF(false, "method '%s' requires a receiver; use a value instead of a type",
                      select->key);
    }

    list_t *args = ct_list_new(sizeof(ast_expr_t));
    if (left_type.fn->self_kind != PARAM_SELF_NULL) {
        ct_list_push(args, self_arg_rewrite(m, left_type.fn, self_arg));
        call->inject_self_arg = true;
    }

    for (int i = 0; i < call->args->length; ++i) {
        ct_list_push(args, ct_list_value(call->args, i));
    }
    call->args = args;

    return left_type.fn;
}

static type_fn_t *infer_call_left(module_t *m, ast_call_t *call, type_t target_type) {
    // --------------------------------------------interface call handle----------------------------------------------------------
    if (call->left.assert_type == AST_EXPR_SELECT) {
        do {
            ast_expr_select_t *select = call->left.value;
            if (select->left.assert_type == AST_EXPR_IDENT) {
                ast_ident *left_ident = select->left.value;
                symbol_t *left_symbol = symbol_table_get(left_ident->literal);
                if (left_symbol && left_symbol->type == SYMBOL_TYPE) {
                    break;
                }
            }
            type_t select_left_type = infer_right_expr(m, &select->left, type_kind_new(TYPE_UNKNOWN));
            if (select_left_type.ident_kind != TYPE_IDENT_INTERFACE) {
                break;
            }

            type_interface_t *interface_type = select_left_type.interface;

            // check have select key, and check params and return type
            type_t *temp = NULL;
            for (int i = 0; i < interface_type->elements->length; ++i) {
                type_t *element = ct_list_value(interface_type->elements, i);
                assert(element->kind == TYPE_FN);
                // interface 的 element fn 不包含任何的类型信息
                // select->key 定位到的具体函数才会包含 self 具体信息
                if (str_equal(element->fn->fn_name, select->key)) {
                    temp = element;
                    break;
                }
            }

            INFER_ASSERTF(temp, "interface '%s' not declare '%s' fn", select_left_type.ident, select->key);

            return temp->fn;
        } while (0);
    }

    // --------------------------------------------impl type handle----------------------------------------------------------
    // fn person_t<>.test() -> fn person_tx_test()
    if (call->left.assert_type == AST_EXPR_SELECT) {
        type_fn_t *type_fn = infer_impl_call_rewrite(m, call, target_type);
        if (type_fn) {
            return type_fn;
        }
    }

    rewrite_generics_ident(m, call, target_type);

    // analyzer 阶段已经对 ident 进行了 resolve/module ident with
    type_t left_type = infer_right_expr(m, &call->left, type_kind_new(TYPE_UNKNOWN));
    if (left_type.kind == TYPE_REF) left_type = left_type.ptr->value_type;
    INFER_ASSERTF(left_type.kind == TYPE_FN, "cannot call non-fn");
    return left_type.fn;
}

static type_t infer_call(module_t *m, ast_call_t *call, type_t target_type, bool check_errable) {
    type_fn_t *type_fn = infer_call_left(m, call, target_type);
    assert(type_fn);
    type_fn = infer_call_args(m, call, type_fn);

    call->return_type = type_fn->return_type;

    if (m->current_fn && m->current_fn->is_x && !type_fn->is_x) {
        INFER_ASSERTF(false, "calling .n fn '%s' from .x fn '%s' is not allowed.",
                      type_fn->fn_name ? type_fn->fn_name : "lambda", m->current_fn->fn_name);
    }

    // the error propagates into the current fn, which must fail with the same type
    if (type_fn->is_errable && check_errable) {
        INFER_ASSERTF(m->current_fn->is_errable,
                      "calling an errable! fn `%s` requires the current `fn %s` errable! as well or be caught.",
                      type_fn->fn_name ? type_fn->fn_name : "lambda",
                      m->current_fn->fn_name);

        type_t error_type = errable_error_type(type_fn->return_type);
        type_t fn_error_type = errable_error_type(m->current_fn->type.fn->return_type);
        INFER_ASSERTF(type_compare(fn_error_type, error_type),
                      "`%s` fails with %s, which cannot propagate into `fn %s` that fails with %s, catch and convert it",
                      type_fn->fn_name ? type_fn->fn_name : "lambda", type_format(error_type),
                      m->current_fn->fn_name, type_format(fn_error_type));
    }

    return is_errable_return(type_fn) ? errable_value_type(type_fn->return_type) : type_fn->return_type;
}

static void infer_tagged_union_element(module_t *m, ast_expr_t *expr, type_t target_type) {
    ast_tagged_union_t *tagged_element = expr->value;

    if (target_type.kind != TYPE_UNKNOWN) {
        // 唯一需要进行特殊处理的情况
        if (target_type.args && tagged_element->union_type.kind > 0 && !tagged_element->union_type.args) {
            // 直接使用 taget_type 的情况
            if (tagged_element->union_type.ident) {
                INFER_ASSERTF(str_equal(tagged_element->union_type.ident, target_type.ident),
                              "type inconsistency, expect=%s, actual=%s", target_type.ident,
                              tagged_element->union_type.ident);
            }

            tagged_element->union_type = target_type;
        }

        // result<T> t = .some(1)
        if (tagged_element->union_type.kind == 0) {
            tagged_element->union_type = target_type; // use tagged type
        }
    }
    tagged_element->union_type = reduction_type(m, tagged_element->union_type);

    // 确保 enum 类型已经 reduction
    struct type_tagged_union_t *type_union = tagged_element->union_type.tagged_union;

    // 查找对应的 variant
    tagged_union_element_t *found = NULL;
    for (int i = 0; i < type_union->elements->length; ++i) {
        tagged_union_element_t *element = ct_list_value(type_union->elements, i);
        if (str_equal(element->tag, tagged_element->tagged_name)) {
            found = element;
            break;
        }
    }

    INFER_ASSERTF(found != NULL, "enum '%s' has no variant '%s'",
                  tagged_element->union_type.ident, tagged_element->tagged_name);

    // 保存 property 引用
    tagged_element->element = found;

    // check arg match
    if (tagged_element->arg) {
        infer_right_expr(m, tagged_element->arg, found->type);
    }

    // 返回类型是 enum 类型
    expr->type = tagged_element->union_type;
}

/**
 * 推断 tagged enum 构造表达式
 * AST 改写在 analyzer 阶段完成，这里做类型推断和验证
 */
static type_t infer_tagged_union_new(module_t *m, ast_expr_t *expr, type_t target_type) {
    ast_tagged_union_t *tagged_new = expr->value;

    // target_type 和 tagged_new->union_type 如何同时存在则需要进行相等校验
    if (target_type.kind != TYPE_UNKNOWN) {
        // 唯一需要进行特殊处理的情况
        if (target_type.args && tagged_new->union_type.kind > 0 && !tagged_new->union_type.args) {
            // 直接使用 taget_type 的情况
            if (tagged_new->union_type.ident) {
                INFER_ASSERTF(str_equal(tagged_new->union_type.ident, target_type.ident),
                              "type inconsistency, expect=%s, actual=%s", target_type.ident,
                              tagged_new->union_type.ident);
            }

            tagged_new->union_type = target_type;
        }

        // result<T> t = .some(1)
        if (tagged_new->union_type.kind == 0) {
            tagged_new->union_type = target_type; // use tagged type
        }
    }

    tagged_new->union_type = reduction_type(m, tagged_new->union_type);

    // 确保 enum 类型已经 reduction
    struct type_tagged_union_t *type_union = tagged_new->union_type.tagged_union;

    // 查找对应的 variant
    tagged_union_element_t *found = NULL;
    for (int i = 0; i < type_union->elements->length; ++i) {
        tagged_union_element_t *element = ct_list_value(type_union->elements, i);
        if (str_equal(element->tag, tagged_new->tagged_name)) {
            found = element;
            break;
        }
    }

    INFER_ASSERTF(found != NULL, "enum '%s' has no variant '%s'",
                  tagged_new->union_type.ident, tagged_new->tagged_name);

    // 保存 property 引用
    tagged_new->element = found;

    // check arg match
    if (tagged_new->arg) {
        infer_right_expr(m, tagged_new->arg, found->type);
    }

    // 返回类型是 enum 类型
    expr->type = tagged_new->union_type;
    return tagged_new->union_type;
}

void infer_expr_fake(module_t *m, ast_expr_fake_stmt_t *stmt) {
    m->fake_stmt_expr = &stmt->expr;
    infer_right_expr(m, &stmt->expr, type_kind_new(TYPE_UNKNOWN));
    m->fake_stmt_expr = NULL;
    if (stmt->expr.assert_type == AST_MATCH && stmt->expr.type.kind == TYPE_UNKNOWN) {
        stmt->expr.type = type_kind_new(TYPE_VOID);
        stmt->expr.target_type = type_kind_new(TYPE_VOID);
    }
}

/**
 * 仅使用了 var 关键字的地方才需要进行类型推断，好像就这里需要！
 * var a = 1
 * var b = 2.0
 * var c = true
 * var d = void (int a, int b) {}
 * var e = [1, 2, 3] // ?
 * var f = {"a": 1, "b": 2} // ?
 * var h = call()
 * [i64] list = []
 */
static void infer_vardef(module_t *m, ast_vardef_stmt_t *stmt) {
    stmt->var_decl.type = reduction_type(m, stmt->var_decl.type);
    rewrite_var_decl(m, &stmt->var_decl);

    if (stmt->var_decl.type.ident_kind != TYPE_IDENT_GENERICS_PARAM) {
        INFER_ASSERTF(stmt->var_decl.type.kind != TYPE_VOID, "cannot assign to void");
    }

    assert(stmt->right);
    type_t right_type = infer_with_target(m, stmt->right, stmt->var_decl.type, true);
    INFER_ASSERTF(right_type.kind != TYPE_VOID, "cannot assign void to var")
    if (!stmt->var_decl.written && right_type.kind == TYPE_FN && !right_type.fn->env) {
        stmt->var_decl.bound_fn = known_function(stmt->right);
    }

    // 需要进行类型推断
    if (stmt->var_decl.type.kind == TYPE_UNKNOWN || callback_type(right_type)) {
        INFER_ASSERTF(type_confirmed(right_type), "stmt right type not confirmed");

        stmt->var_decl.type = right_type;
        return;
    }
}

static void infer_global_assign(module_t *m, ast_global_assign_stmt_t *stmt) {
    reduction_at(m, &stmt->var_decl->type);
    type_t right_type = infer_right_expr(m, &stmt->right, stmt->var_decl->type);

    // left type
    // global 自动类型推导
    if (stmt->var_decl->type.kind == TYPE_UNKNOWN) {
        INFER_ASSERTF(type_confirmed(right_type), "stmt right type not confirmed");

        stmt->var_decl->type = right_type;
    }

    infer_left_expr(m, &stmt->left);
}

/**
 * @param stmt
 */
static void infer_assign(module_t *m, ast_assign_stmt_t *stmt) {
    type_t left_type = infer_left_expr(m, &stmt->left);
    if (left_type.ident_kind != TYPE_IDENT_GENERICS_PARAM) {
        INFER_ASSERTF(left_type.kind != TYPE_VOID, "cannot assign to void");
    }

    ast_expr_t left = stmt->left;
    if (left.assert_type == AST_EXPR_VEC_ACCESS) {
        ast_vec_access_t *access = left.value;
        if (access->left.type.kind == TYPE_STRING) {
            INFER_ASSERTF(false, "string cannot chane element");
        }
    }

    infer_right_expr(m, &stmt->right, left_type);
}


static void infer_select(module_t *m, ast_select_stmt_t *stmt) {
    SLICE_FOR(stmt->cases) {
        ast_select_case_t *select_case = SLICE_VALUE(stmt->cases);

        if (select_case->on_call) {
            // call 改写 xxx.xxx.xxx.on_recv() -> chan_on_recv(xxx.xxx.xxx)
            infer_call(m, select_case->on_call, type_kind_new(TYPE_UNKNOWN), true);
        }

        if (select_case->recv_var) {
            // must recv
            select_case->recv_var->type = reduction_type(m, select_case->on_call->return_type);
            type_t type = select_case->recv_var->type;
            if (type.kind == TYPE_UNKNOWN || type.kind == TYPE_VOID || type.kind == TYPE_NULL) {
                INFER_ASSERTF(false, "variable declaration cannot use type '%s'", type_format(type));
            }

            rewrite_var_decl(m, select_case->recv_var);
        }

        infer_body(m, select_case->handle_body);
    }
}

static void infer_if(module_t *m, ast_if_stmt_t *stmt) {
    infer_right_expr(m, &stmt->condition, type_kind_new(TYPE_BOOL));

    infer_body(m, stmt->consequent);
    infer_body(m, stmt->alternate);
}

static void infer_for_cond_stmt(module_t *m, ast_for_cond_stmt_t *stmt) {
    infer_right_expr(m, &stmt->condition, type_kind_new(TYPE_BOOL));

    infer_body(m, stmt->body);
}

// for i in start..end: i has the type of the end
static void infer_for_range(module_t *m, ast_for_iterator_stmt_t *stmt) {
    type_t type = infer_right_expr(m, &stmt->range_end, type_kind_new(TYPE_UNKNOWN));
    INFER_ASSERTF(is_integer(type.kind), "for range end type must be integer, actual=%s", type_format(type));

    rewrite_var_decl(m, &stmt->first);
    stmt->first.type = type;
    infer_right_expr(m, &stmt->range_start, type);

    infer_body(m, stmt->body);
}

/**
 * 仅 list 和 map 类型支持 iterate
 * @param stmt
 */
static void infer_for_iterator(module_t *m, ast_for_iterator_stmt_t *stmt) {
    // 经过 infer_right_expr 的类型一定是已经被还原过的
    type_t iterate_type = infer_right_expr(m, &stmt->iterate, type_kind_new(TYPE_UNKNOWN));
    INFER_ASSERTF(
        iterate_type.kind == TYPE_MAP || iterate_type.kind == TYPE_VEC || iterate_type.kind == TYPE_STRING ||
        iterate_type.kind == TYPE_CHAN,
        "for in iterate type must be map/list/string/chan, actual=%s", type_format(iterate_type));

    rewrite_var_decl(m, &stmt->first);

    if (stmt->second) {
        rewrite_var_decl(m, stmt->second);
    }

    // 类型推断 (value 可选)
    ast_var_decl_t *first = &stmt->first;
    ast_var_decl_t *second = stmt->second;

    if (iterate_type.kind == TYPE_CHAN) {
        INFER_ASSERTF(second == NULL, "for chan only have one receive parameter");
    }

    // 为 key_decl 添加 type
    if (iterate_type.kind == TYPE_MAP) {
        type_map_t *type_map = iterate_type.map;
        first->type = type_map->key_type;
    } else if (iterate_type.kind == TYPE_CHAN) {
        type_chan_t *chan_decl = iterate_type.chan;
        first->type = chan_decl->element_type;
    } else if (iterate_type.kind == TYPE_STRING) {
        if (!second) {
            first->type = type_kind_new(TYPE_UINT8);
        } else {
            first->type = type_kind_new(TYPE_INT);
        }
    } else {
        type_vec_t *type_vec = iterate_type.vec;

        // 判断是否存储 second, 如何
        if (!second) {
            // list
            first->type = type_vec->element_type;
        } else {
            first->type = type_kind_new(TYPE_INT);
        }
    }

    if (second) {
        if (iterate_type.kind == TYPE_MAP) {
            type_map_t *map_decl = iterate_type.map;
            second->type = map_decl->value_type;
        } else if (iterate_type.kind == TYPE_STRING) {
            second->type = type_kind_new(TYPE_UINT8);
        } else {
            type_vec_t *list_decl = iterate_type.vec;
            second->type = list_decl->element_type;
        }
    }

    infer_body(m, stmt->body);
}

static void infer_for_tradition(module_t *m, ast_for_tradition_stmt_t *stmt) {
    infer_stmt(m, stmt->init);
    infer_right_expr(m, &stmt->cond, type_kind_new(TYPE_BOOL));
    infer_stmt(m, stmt->update);

    infer_body(m, stmt->body);
}

/**
 * type nullable<t> = null|t
 * @param m
 * @param stmt
 */
static void infer_typedef_stmt(module_t *m, ast_typedef_stmt_t *stmt) {
    rewrite_typedef(m, stmt);
}

/**
 * 但是我又怎么知道自己当前在哪个 closure_t 里面？
 * @param stmt
 */
static void infer_return(module_t *m, ast_return_stmt_t *stmt) {
    type_t expect_type = m->current_fn->return_type;

    // An errable function returns errable<T,E>, so `return v` is checked against T and
    // linear constructs the value variant.
    if (is_errable_return(m->current_fn->type.fn)) {
        expect_type = errable_value_type(m->current_fn->return_type);
    }

    if (stmt->expr != NULL) {
        ast_fndef_t *fn = m->current_fn;
        if (fn->return_type.kind == TYPE_FN && !fn->return_bound) {
            fn->return_type = infer_with_target(m, stmt->expr, expect_type, true);
            fn->type.fn->return_type = fn->return_type;
            fn->return_bound = true;
        } else {
            infer_right_expr(m, stmt->expr, expect_type);
        }
    } else {
        INFER_ASSERTF(expect_type.kind == TYPE_VOID, "fn expect return type: %s, but got void",
                      type_format(expect_type));
    }
}

static void infer_defer(module_t *m, ast_defer_stmt_t *stmt) {
    infer_body(m, stmt->body);
}

static void infer_ret(module_t *m, ast_ret_stmt_t *stmt) {
    type_t *target_type = stack_top(m->current_fn->ret_target_types);
    assert(target_type);

    if (target_type->kind != TYPE_VOID) {
        type_t new_handle_type = infer_joined(m, &stmt->expr, *target_type);
        if (target_type->kind == TYPE_UNKNOWN) {
            *target_type = new_handle_type;
        }
    } else {
        // void 同样需要 infer
        infer_right_expr(m, &stmt->expr, type_kind_new(TYPE_UNKNOWN));
    }
}

static type_t infer_literal(module_t *m, ast_expr_t *expr, type_t target_type) {
    ast_literal_t *literal = expr->value;
    type_t literal_type = reduction_type(m, type_kind_new(literal->kind));
    literal->kind = literal_type.kind;

    type_kind target_kind = target_type.kind;

    if (literal_type.kind == TYPE_STRING && target_kind == TYPE_STRING) {
        literal->kind = target_kind;
        return target_type;
    }


    if (is_float(literal_type.kind) && is_float(target_kind)) {
        literal->kind = target_kind;
        return target_type;
    }

    if (literal_type.kind == TYPE_BOOL && target_kind == TYPE_BOOL) {
        literal->kind = target_kind;
        return target_type;
    }

    // int literal 自动转换为 float 类型, 并更新 literal value
    // int 转换为 float 类型
    if (is_integer(literal_type.kind) && is_float(target_kind)) {
        literal->kind = target_kind;
        return target_type;
    }

    // anyptr 可以和 null 比较
    if (literal_type.kind == TYPE_NULL && target_kind == TYPE_ANYPTR) {
        literal->kind = target_kind;
        literal->value = "0"; // convert to 0 can convert in linear_literal
        return target_type;
    }

    // float 转换为 int 会导致数据丢失，所以不进行自动转换, 请手动使用 as 转换
    // an errset_t value only comes from an errset name, never from an integer literal
    if (is_integer(literal_type.kind) && is_integer_or_anyptr(target_kind) && !str_equal(target_type.ident, ERRSET_IDENT)) {
        if (target_kind == TYPE_ANYPTR) {
            target_kind = TYPE_UINT;
        }
        // x & ~7 of a u32, as in Rust: 7 takes the type, then its bits flip
        int64_t bits = literal_int64(literal->value, NULL);
        if (literal->flipped && is_unsigned(target_kind) && integer_range_check(target_kind, ~bits)) {
            bits &= (int64_t) (UINT64_MAX >> (64 - 8 * type_kind_sizeof(target_kind)));
            literal->value = utoa((uint64_t) bits);
        }
        if (integer_literal_fits(target_kind, literal->value)) {
            // range 匹配直接返回，否则应该直接报错
            literal->kind = target_kind;
            return target_type;
        }

        INFER_ASSERTF(false, "literal '%s' out of range for type '%s'", literal->value, type_format(target_type));
    }

    // an integer literal nothing types is an int, and must fit one
    INFER_ASSERTF(!is_integer(literal_type.kind) || integer_literal_fits(literal_type.kind, literal->value),
                  "literal '%s' out of range for type '%s'", literal->value, type_format(literal_type));
    return literal_type;
}

static type_t infer_env_access(module_t *m, ast_env_access_t *expr) {
    ast_capture_t *capture = ct_list_value(m->current_fn->captures, expr->index);
    return capture->source->type;
}

static void infer_throw(module_t *m, ast_throw_stmt_t *throw_stmt) {
    INFER_ASSERTF(m->current_fn->is_errable,
                  "can't use throw stmt in a fn without an errable! declaration. example: fn %s(...):%s!",
                  m->current_fn->fn_name, type_origin_format(m->current_fn->return_type));

    infer_right_expr(m, &throw_stmt->error, errable_error_type(m->current_fn->type.fn->return_type));
}

/**
 * (a.b, b, (c[0], d[1])) = call()
 * 这里主要是推到左值部分的 type 并组装成一个完整的 tuple 类型返回
 * @param destr
 * @return
 */
static type_t infer_tuple_destr(module_t *m, ast_tuple_destr_t *destr) {
    type_tuple_t *type_tuple = NEW(type_tuple_t);
    type_tuple->elements = ct_list_new(sizeof(type_t));
    for (int i = 0; i < destr->elements->length; ++i) {
        ast_expr_t *expr = ct_list_value(destr->elements, i);
        type_t item_type = infer_left_expr(m, expr);
        ct_list_push(type_tuple->elements, &item_type);
    }
    type_t t = type_new(TYPE_TUPLE, type_tuple);
    t.status = REDUCTION_STATUS_UNDO;
    return reduction_type(m, t);
}

/**
 * var (a, err) = xxx
 * 必须以 var 开头进行类型推断
 * tuple operand 的类型不能为 unknown, 且数量必须与 destr 一致
 * @param destr
 * @param t
 * @return
 */
static void infer_var_tuple_destr(module_t *m, ast_tuple_destr_t *destr, type_t t) {
    type_tuple_t *tuple_type = t.tuple;
    INFER_ASSERTF(destr->elements->length == tuple_type->elements->length,
                  "tuple destr length != tuple operand length");

    // 挨个对比
    for (int i = 0; i < destr->elements->length; ++i) {
        type_t *actual_type = ct_list_value(tuple_type->elements, i);
        INFER_ASSERTF(type_confirmed(*actual_type), "tuple operand index=%d type unknown");

        ast_expr_t *expr = ct_list_value(destr->elements, i);

        expr->type = *actual_type; // value is var_decl 不需要进行推导了
        if (expr->assert_type == AST_VAR_DECL) {
            // 直接推到出具体类型并回写到 operand 的 var_decl 中
            ast_var_decl_t *var_decl = expr->value;
            var_decl->type = *actual_type;
            rewrite_var_decl(m, var_decl);
        } else {
            INFER_ASSERTF(expr->assert_type == AST_EXPR_TUPLE_DESTR, "var tuple destr must var/tuple_destr");
            infer_var_tuple_destr(m, expr->value, *actual_type);
        }
    }
}

static void infer_var_tuple_def(module_t *m, ast_var_tuple_def_stmt_t *stmt) {
    // tuple 目前仅支持 var 形式的声明，所以此处和类型推导的形式一致
    type_t t = infer_right_expr(m, &stmt->right, type_kind_new(TYPE_UNKNOWN));

    INFER_ASSERTF(t.kind == TYPE_TUPLE, "cannot assign type '%s' to tuple", type_format(t));

    infer_var_tuple_destr(m, stmt->tuple_destr, t);
}

/**
 * @param m
 * @param tuple_new
 * @return
 */
static type_t infer_tuple_new(module_t *m, ast_tuple_new_t *tuple_new, type_t target_type) {
    type_tuple_t *tuple_type = NEW(type_tuple_t);
    tuple_type->elements = ct_list_new(sizeof(type_t));
    type_t result = type_new(TYPE_TUPLE, tuple_type);
    result.status = REDUCTION_STATUS_UNDO;

    if (target_type.kind != TYPE_UNKNOWN) {
        result.ident = target_type.ident; // literal new ident 直接继承
        result.ident_kind = target_type.ident_kind;
        result.args = target_type.args;
    }
    INFER_ASSERTF(tuple_new->elements->length > 0, "tuple elements empty");
    for (int i = 0; i < tuple_new->elements->length; ++i) {
        type_t element_target_type = type_kind_new(TYPE_UNKNOWN);
        if (target_type.kind == TYPE_TUPLE) {
            type_t *temp = ct_list_value(target_type.tuple->elements, i);
            element_target_type = *temp;
        }

        ast_expr_t *expr = ct_list_value(tuple_new->elements, i);
        type_t expr_type = infer_right_expr(m, expr, element_target_type);

        INFER_ASSERTF(type_confirmed(expr_type), "tuple element type type cannot confirmed");

        ct_list_push(tuple_type->elements, &expr_type);
    }

    return reduction_type(m, result);
}

static void infer_stmt(module_t *m, ast_stmt_t *stmt) {
    SET_LINE_COLUMN(stmt);

    switch (stmt->assert_type) {
        case AST_STMT_EXPR_FAKE: {
            return infer_expr_fake(m, stmt->value);
        }
        case AST_STMT_VARDEF: {
            return infer_vardef(m, stmt->value);
        }
        case AST_STMT_VAR_TUPLE_DESTR: {
            return infer_var_tuple_def(m, stmt->value);
        }
        case AST_STMT_ASSIGN: {
            return infer_assign(m, stmt->value);
        }
        case AST_STMT_GLOBAL_ASSIGN: {
            return infer_global_assign(m, stmt->value);
        }
        case AST_FNDEF: {
            break;
        }
        case AST_CALL: {
            infer_call(m, stmt->value, type_kind_new(TYPE_VOID), true);
            break;
        }
        case AST_CATCH: {
            infer_catch(m, stmt->value);
            break;
        }
        case AST_STMT_SELECT: {
            return infer_select(m, stmt->value);
        }
        case AST_STMT_IF: {
            return infer_if(m, stmt->value);
        }
        case AST_STMT_FOR_COND: {
            return infer_for_cond_stmt(m, stmt->value);
        }
        case AST_STMT_FOR_ITERATOR: {
            ast_for_iterator_stmt_t *for_iter = stmt->value;
            if (for_iter->is_range) {
                return infer_for_range(m, for_iter);
            }
            return infer_for_iterator(m, for_iter);
        }
        case AST_STMT_FOR_TRADITION: {
            return infer_for_tradition(m, stmt->value);
        }
        case AST_STMT_THROW: {
            return infer_throw(m, stmt->value);
        }
        case AST_STMT_RETURN: {
            return infer_return(m, stmt->value);
        }
        case AST_STMT_DEFER: {
            return infer_defer(m, stmt->value);
        }
        case AST_STMT_RET: {
            infer_ret(m, stmt->value);
            // `4 -> { match b { ... } }`: the last statement of a case is its value, but a match none of whose cases
            // gives one is a statement like any other
            ast_ret_stmt_t *ret = stmt->value;
            if (ret->expr.assert_type == AST_MATCH && ret->expr.type.kind == TYPE_UNKNOWN) {
                ret->expr.type = type_kind_new(TYPE_VOID);
                ret->expr.target_type = type_kind_new(TYPE_VOID);
                stmt->assert_type = AST_STMT_EXPR_FAKE;
            }
            return;
        }
        case AST_STMT_TYPEDEF: {
            return infer_typedef_stmt(m, stmt->value);
        }
        default: {
            return;
        }
    }
}

/**
 * 能作为左值的表达式有
 * a = 1
 * a[0] = 2
 * a.b = 3
 * @param m
 * @param expr
 * @return
 */
static type_t infer_left_expr(module_t *m, ast_expr_t *expr) {
    SET_LINE_COLUMN(expr);

    type_t type;
    switch (expr->assert_type) {
        case AST_EXPR_IDENT: {
            type = infer_ident(m, expr->value);
            break;
        }
        case AST_EXPR_TUPLE_DESTR: {
            type = infer_tuple_destr(m, expr->value);
            break;
        }
        case AST_EXPR_ACCESS: {
            type = infer_access_expr(m, expr);
            break;
        }
        case AST_EXPR_SELECT: {
            type = infer_select_expr(m, expr);
            break;
        }
        case AST_EXPR_ENV_ACCESS: {
            type = infer_env_access(m, expr->value);
            break;
        }
        case AST_CALL: {
            type = infer_call(m, expr->value, type_kind_new(TYPE_UNKNOWN), true);
            break;
        }
        case AST_EXPR_UNARY: {
            // only support star
            ast_unary_expr_t *unary_expr = expr->value;
            if (unary_expr->op == AST_OP_IA) {
                type = infer_unary(m, unary_expr, type_kind_new(TYPE_UNKNOWN));
            } else {
                INFER_ASSERTF(false, "unary operand cannot used in left");
            }
            break;
        }
        default: {
            INFER_ASSERTF(false, "operand cannot used in left");
            exit(0);
        }
    }

    expr->type = type;
    return type;
}

/**
 * 通过 target_type 对进行约束，但是不会强制进行比较
 * @return
 */
static type_t infer_expr(module_t *m, ast_expr_t *expr, type_t target_type, type_t literal_refer) {
    SET_LINE_COLUMN(expr);
    if (expr->type.kind > 0) {
        return expr->type;
    }
    switch (expr->assert_type) {
        case AST_EXPR_ASM_REG: {
            // a register passed to a CALL: a generic one takes the type of the parameter, an arch one keeps its
            // width, and as everywhere in asm the signedness of an integer lives in the instruction
            type_t reg_type = infer_asm_reg_type(m, expr);
            if (reg_type.kind == TYPE_UNKNOWN) {
                return target_type.kind != TYPE_UNKNOWN ? target_type : type_kind_new(TYPE_UINT64);
            }
            if (infer_asm_int_like(reg_type) && infer_asm_int_like(target_type) &&
                type_sizeof(reg_type) == type_sizeof(target_type)) {
                return target_type;
            }
            return reg_type;
        }
        case AST_EXPR_AS: {
            return infer_as_expr(m, expr);
        }
        case AST_CATCH: {
            return infer_catch(m, expr->value);
        }
        case AST_MATCH: {
            return infer_match(m, expr->value, target_type);
        }
        case AST_EXPR_BLOCK: {
            // a macro expansion in expression position, its last ret statement gives the value
            ast_block_expr_t *block = expr->value;
            stack_push(m->current_fn->ret_target_types, &target_type);
            infer_body(m, block->body);
            stack_pop(m->current_fn->ret_target_types);
            return target_type;
        }
        case AST_EXPR_IS: {
            return infer_is_expr(m, expr->value);
        }
        case AST_MACRO_EXPR_SIZEOF: {
            return infer_sizeof_expr(m, expr->value, target_type);
        }
        case AST_MACRO_EXPR_OFFSETOF: {
            ast_macro_offsetof_expr_t *offsetof_expr = expr->value;
            offsetof_expr->target_type = reduction_type(m, offsetof_expr->target_type);
            INFER_ASSERTF(offsetof_expr->target_type.kind == TYPE_STRUCT, "@offsetof expects a struct type, actual=%s",
                          type_format(offsetof_expr->target_type));
            INFER_ASSERTF(type_struct_property(offsetof_expr->target_type.struct_, offsetof_expr->field),
                          "type struct '%s' has no field '%s'", type_format(offsetof_expr->target_type),
                          offsetof_expr->field);

            if (is_integer(target_type.kind) || target_type.kind == TYPE_ANYPTR) {
                return target_type;
            }
            return type_kind_new(TYPE_INT);
        }
        case AST_MACRO_EXPR_REFLECT_HASH: {
            return infer_reflect_hash_expr(m, expr->value);
        }
        case AST_MACRO_EXPR_DEFAULT: {
            return infer_macro_default_expr(m, expr->value);
        }
        case AST_MACRO_EXPR_TYPE_EQ: {
            return infer_type_eq_expr(m, expr);
        }
        case AST_EXPR_NEW: {
            return infer_new_expr(m, expr->value);
        }
        case AST_EXPR_BINARY: {
            return infer_binary(m, expr->value, target_type);
        }
        case AST_EXPR_UNARY: {
            return infer_unary(m, expr->value, target_type);
        }
        case AST_EXPR_TERNARY: {
            return infer_ternary(m, expr->value, target_type);
        }
        case AST_EXPR_IDENT: {
            return infer_ident(m, expr->value);
        }
        case AST_EXPR_VEC_NEW: {
            // literal casting
            return infer_vec_new(m, expr, target_type, literal_refer);
        }
        case AST_EXPR_VEC_SLICE: {
            return infer_vec_slice(m, expr->value);
        }
        case AST_EXPR_ARRAY_REPEAT_NEW:
        case AST_EXPR_VEC_REPEAT_NEW: {
            return infer_vec_repeat_new(m, expr, target_type);
        }
        case AST_EXPR_EMPTY_CURLY_NEW: {
            // literal casting
            return infer_empty_curly_new(m, expr, target_type, literal_refer);
        }
        case AST_EXPR_MAP_NEW: {
            // literal casting
            return infer_map_new(m, expr->value, target_type, literal_refer);
        }
        case AST_EXPR_SET_NEW: {
            // literal casting
            return infer_set_new(m, expr->value, target_type);
        }
        case AST_FNDEF: {
            // literal casting
            ast_fndef_t *fn = expr->value;
            infer_fn_decl(m, fn, target_type);
            infer_captures(m, fn);
            infer_factory(m, fn);
            return fn->type;
        }
        case AST_EXPR_LITERAL: {
            // literal casting
            return infer_literal(m, expr, target_type);
        }
        case AST_EXPR_TUPLE_NEW: {
            return infer_tuple_new(m, expr->value, target_type);
        }
        case AST_EXPR_STRUCT_NEW: {
            return infer_struct_new(m, expr);
        }
        case AST_EXPR_ACCESS: {
            // 这里需要做类型改写，确定具体的访问类型所以传递整个表达式
            return infer_access_expr(m, expr);
        }
        case AST_EXPR_SELECT: {
            // expr may change from select to tagged_new, so it must be completed before infer_call
            if (try_rewrite_tagged_union_select(m, expr, target_type)) {
                return infer_tagged_union_new(m, expr, target_type);
            }
            return infer_select_expr(m, expr);
        }
        case AST_CALL: {
            // expr may change from call to tagged_new, so it must be completed before infer_call
            if (try_rewrite_tagged_union_call(m, expr, target_type)) {
                return infer_tagged_union_new(m, expr, target_type);
            }
            return infer_call(m, expr->value, target_type, true);
        }
        case AST_EXPR_TAGGED_UNION_NEW: {
            return infer_tagged_union_new(m, expr, target_type);
        }
        case AST_MACRO_ASYNC: {
            return infer_async(m, expr, target_type);
        }
        case AST_EXPR_ENV_ACCESS: {
            return infer_env_access(m, expr->value);
        }
        default: {
            INFER_ASSERTF(false, "unknown infer operand %d", expr->assert_type);
            exit(EXIT_FAILURE);
        }
    }
}

static bool is_nullable_interface(type_t target_type) {
    if (target_type.kind != TYPE_UNION) {
        return false;
    }

    type_union_t *union_type = target_type.union_;
    if (!union_type->nullable) {
        return false;
    }

    assert(union_type->elements->length == 2);
    type_t *first_type = ct_list_value(union_type->elements, 0);
    return first_type->kind == TYPE_INTERFACE;
}

static ast_expr_t as_to_interface(module_t *m, ast_expr_t *expr, type_t interface_type) {
    assert(interface_type.ident_kind == TYPE_IDENT_INTERFACE);
    assert(expr->type.status == REDUCTION_STATUS_DONE);
    assert(interface_type.status == REDUCTION_STATUS_DONE);

    // object safety check: interface with generic methods cannot be used as fat pointer (dynamic dispatch)
    // generic method interfaces can only be used as static generic constraints, e.g. fn foo<A:allocatable>(A a)
    type_interface_t *iface = interface_type.interface;
    if (iface && iface->elements) {
        for (int i = 0; i < iface->elements->length; ++i) {
            type_t *element = ct_list_value(iface->elements, i);
            if (element->kind == TYPE_FN && element->fn && element->fn->is_tpl) {
                INFER_ASSERTF(false,
                              "interface '%s' contains generic method '%s', "
                              "cannot be used as dynamic dispatch.",
                              interface_type.ident,
                              element->fn->fn_name);
            }
        }
    }

    // auto destr ptr
    type_t src_type = expr->type;
    if (expr->type.kind == TYPE_REF || expr->type.kind == TYPE_PTR) {
        src_type = expr->type.ptr->value_type;
    }

    INFER_ASSERTF(src_type.ident_kind > 0 && src_type.ident_kind == TYPE_IDENT_DEF,
                  "type '%s' cannot casting to interface '%s'",
                  type_format(src_type), interface_type.ident);

    symbol_t *s = symbol_table_get(src_type.ident);
    assert(s && s->type == SYMBOL_TYPE);
    ast_typedef_stmt_t *typedef_stmt = s->ast_value;

    // check actual_type impl 是否包含 target_type.ident
    bool found = check_impl_interface_contains(m, typedef_stmt, &interface_type);
    // 禁止鸭子类型
    INFER_ASSERTF(found, "type '%s' not impl '%s' interface", type_format(src_type), type_format(interface_type));

    // x mode has no gc to copy a value into, the interface would keep the address of the value unseen
    INFER_ASSERTF(!m->is_x || expr->type.storage_kind == STORAGE_KIND_PTR,
                  "converting a value to an interface is not supported in .x, use a pointer such as &value");

    ast_expr_t cast = ast_type_as(*expr, interface_type);
    // The vtable of the conversion holds every method the interface declares, a call through it can reach any of them. A
    // generic receiver (e.g. a route holding a concrete callback) needs them specialized.
    ast_as_expr_t *as = cast.value;
    ast_call_t call = {.generics_args = src_type.args};
    struct sc_map_sv methods = typedef_stmt->method_table; // a lookup writes to the map
    for (int i = 0; i < iface->elements->length; ++i) {
        type_t *element = ct_list_value(iface->elements, i);
        ast_fndef_t *method = sc_map_get_sv(&methods, impl_symbol_name_new(src_type.ident, element->fn->fn_name));
        assert(method);
        if (method->receiver_wrapper_ident) {
            method = symbol_table_get(method->receiver_wrapper_ident)->ast_value;
        }
        if (method->is_generics) {
            as->impl_args_hash = generics_special_fn(m, &call, type_kind_new(TYPE_UNKNOWN), method)->generics_args_hash;
        } else {
            infer_reach(method);
        }
    }
    return cast;
}

/**
 * 大部分表达式都有一个 target 目标，如果需要做 implicit 类型转换，则需要将 target type 给到当前 operand
 * 如果 operand 没发转换成 target type, 则可以丢出类型不一致的报错
 *
 *  var a = 1 中 a 其实也是表达式 ast_ident, 其作为左值，原则上来说不需要作用目标
 * 表达式推断核心逻辑
 * @param expr
 * @return
 */
static type_t infer_with_target(module_t *m, ast_expr_t *expr, type_t target_type, bool bind) {
    SET_LINE_COLUMN(expr);

    // 避免重复 reduction
    if (expr->type.kind == 0) {
        type_t type = infer_expr(m, expr,
                                 (target_type.kind != TYPE_UNION && target_type.kind != TYPE_ANY)
                                     ? target_type
                                     : type_kind_new(TYPE_UNKNOWN),
                                 target_type.kind == TYPE_ANY ? target_type : type_kind_new(TYPE_UNKNOWN));

        target_type = reduction_type(m, target_type);
        expr->type = reduction_type(m, type);
        expr->target_type = target_type;
    }

    // TYPE_UNKNOWN 表示需要进行类型推断，此时什么都不做，交给调用者进行判断
    if (target_type.kind == TYPE_UNKNOWN) {
        return expr->type;
    }

    // handle interface
    if (target_type.kind == TYPE_INTERFACE && can_assign_to_interface(expr->type)) {
        // auto as to interface, expr as interface_union, will handle in linear
        *expr = as_to_interface(m, expr, target_type);
    }

    if (is_nullable_interface(target_type) && can_assign_to_interface(expr->type)) {
        type_union_t *union_type = target_type.union_;
        assert(union_type->nullable);
        assert(union_type->elements->length == 2);
        type_t *interface_type = ct_list_value(union_type->elements, 0);
        assert(interface_type->ident_kind == TYPE_IDENT_INTERFACE);

        // first casting to interface
        *expr = as_to_interface(m, expr, *interface_type);
    }

    if (target_type.kind == TYPE_ANY && can_assign_to_any(expr->type)) {
        *expr = ast_type_as(*expr, target_type);
    }

    if (target_type.kind == TYPE_UNION && can_assign_to_union(expr->type)) {
        // auto as，为了后续的 linear, 需要将 signal type 转换为 union type
        INFER_ASSERTF(union_type_contains(target_type.union_, expr->type), "union type not contains '%s'",
                      type_format(expr->type));

        // linear 检测到 signal_type as union_type 会调用 RT_CALL_UNION_CASTING 进行转换
        *expr = ast_type_as(*expr, target_type);
    }

    if (bind && callback_type(target_type) && callback_type(expr->type)) {
        target_type = bind_callback(target_type, expr->type);
    }
    // a fn of the signature, a named one too, is a value of the fn alias, as a fn literal is
    if (target_type.kind == TYPE_FN && target_type.ident && expr->type.kind == TYPE_FN && !expr->type.ident &&
        type_compare_no_ident(target_type, expr->type)) {
        expr->type.ident = target_type.ident;
        expr->type.ident_kind = target_type.ident_kind;
        expr->type.args = target_type.args;
    }
    if (!type_compare(target_type, expr->type)) {
        if (target_type.kind == TYPE_REF && fn_signature_of(target_type.ptr->value_type, expr->type)) {
            INFER_ASSERTF(false, "a fn is stored as '%s' with new, such as new T(f) where T is the fn type",
                          type_format(target_type));
        }
        if (callback_type(target_type) && callback_type(expr->type) &&
            callback_type(target_type)->env != callback_type(expr->type)->env) {
            INFER_ASSERTF(false, "a closure has its own concrete type and cannot be used as '%s', use a generic type parameter%s",
                          type_format(target_type), m->is_x ? "" : " or an interface");
        }
        INFER_ASSERTF(false, "type inconsistency, expect=%s, actual=%s", type_format(target_type),
                      type_format(expr->type));
    }
    return expr->type;
}

static type_t infer_right_expr(module_t *m, ast_expr_t *expr, type_t target_type) {
    return infer_with_target(m, expr, target_type, false);
}

type_t infer_global_expr(module_t *m, ast_expr_t *expr, type_t target_type) {
    ast_fndef_t *saved_fn = m->current_fn;
    m->current_fn = NULL;
    type_t result = infer_right_expr(m, expr, target_type);
    m->current_fn = saved_fn;
    return result;
}

static bool type_is_laid_out(type_t *t) {
    type_laid_out_t *l = t->laid_out;
    return l && t->status == REDUCTION_STATUS_DONE && l->value == t->value && l->kind == t->kind && l->ident == t->ident &&
           l->ident_kind == t->ident_kind && l->args == t->args && l->in_heap == t->in_heap &&
           (t->kind != TYPE_FN || l->env == t->fn->env);
}

// Reduces a type in its place. One that other fns read at the same time is reduced already and is not written again.
static void reduction_at(module_t *m, type_t *t) {
    if (type_is_laid_out(t)) {
        return;
    }
    type_t reduced = reduction_type(m, *t);
    if (memcmp(&reduced, t, sizeof(type_t)) != 0) {
        *t = reduced;
    }
}

static void reduction_late(slice_t *list, reduction_late_t late) {
    late.log = infer_log;
    slice_push(list, COPY_NEW(reduction_late_t, &late));
}

// the same for a part of another type, `inside`: it lies in that one
static void reduction_part(module_t *m, type_t *t, reduction_path_t *path, bool inside) {
    type_t element = type_stored(*t);
    if (element.in_heap == t->in_heap && type_is_laid_out(t)) {
        return;
    }
    element = reduction_type_visited(m, element, path, inside);
    if (memcmp(&element, t, sizeof(type_t)) != 0) {
        *t = element;
    }
    if (element.status != REDUCTION_STATUS_DONE) {
        reduction_late(&path->all->waiting, (reduction_late_t) {.part = t});
    }
}

// a type behind another one, as the type a pointer points at
static void reduction_element(module_t *m, type_t *t, reduction_path_t *path) {
    reduction_part(m, t, path, false);
}

// An expression that is a part of a type may need any fn and any global var of the program.
static type_t infer_in_type(module_t *m, ast_expr_t *expr, type_t target_type) {
    if (infer_declaring) {
        infer_item->again = true;
        error_module = NULL;
        error_longjmp(*error_catch);
    }

    int line = m->current_line;
    int column = m->current_column;
    type_t type = infer_right_expr(m, expr, target_type);
    m->current_line = line;
    m->current_column = column;
    return type;
}

// The default value of a field. It may be a fn that names the struct in its type, which comes back here: then the field is
// left as it is, and the default is inferred by the one who began or where a copy of the struct made meanwhile is used.
static void infer_default(module_t *m, struct_property_t *p) {
    infer_default_t self = {.origin = p->origin ? p->origin : p, .outer = infer_defaults};
    for (infer_default_t *d = infer_defaults; d; d = d->outer) {
        if (d->origin == self.origin) {
            return;
        }
    }
    infer_defaults = &self;
    ct_stack_t *stack = m->infer_type_args_stack;
    m->infer_type_args_stack = stack_new();
    stack_push(m->infer_type_args_stack, p->right_args);
    type_t right_type = infer_in_type(m, p->right, p->type);
    m->infer_type_args_stack = stack;
    infer_defaults = self.outer;
    if (p->type.kind == TYPE_UNKNOWN) {
        INFER_ASSERTF(type_confirmed(right_type), "struct property '%s' type not confirmed", p->name);
        p->type = right_type;
    }
    p->right_ready = true;
}

static type_t reduction_struct(module_t *m, type_t t, reduction_path_t *path, bool inside) {
    INFER_ASSERTF(t.kind == TYPE_STRUCT, "type kind=%s unexpect", type_format(t));

    type_struct_t *s = t.struct_;

    for (int i = 0; i < s->properties->length; ++i) {
        struct_property_t *p = ct_list_value(s->properties, i);

        if (p->type.kind != TYPE_UNKNOWN) {
            reduction_part(m, &p->type, path, inside);
        }

        // While the type arguments are open (generics_args_table, generics) the type is only compared with others. A
        // default value belongs to the type with its arguments.
        if (p->right && m->infer_type_args_stack) {
            p->right_args = stack_top(m->infer_type_args_stack);
            if (p->type.kind == TYPE_UNKNOWN) {
                infer_default(m, p); // the field has the type of its default value
            } else {
                reduction_late(&path->all->defaults, (reduction_late_t) {.property = p});
            }
        }

        INFER_ASSERTF(type_confirmed(p->type), "struct property '%s' type not confirmed", p->name);
    }

    // 0 表示未初始化
    return t;
}

static type_t reduction_complex_type(module_t *m, type_t t, reduction_path_t *path, bool inside) {
    if (t.kind == TYPE_REF || t.kind == TYPE_PTR) {
        type_ptr_t *type_pointer = t.ptr;
        reduction_element(m, &type_pointer->value_type, path);
        return t;
    }

    if (t.kind == TYPE_ARR) {
        type_array_t *type_array = t.array;
        reduction_part(m, &type_array->element_type, path, inside);

        // not impl

        return t;
    }

    if (t.kind == TYPE_CHAN) {
        // nothing else rejects a chan type in .x, every chan method lives in chan.n
        INFER_ASSERTF(!m->is_x, "chan is not supported in .x");
        type_chan_t *type_chan = t.chan;
        reduction_element(m, &type_chan->element_type, path);


        t.ident_kind = TYPE_IDENT_BUILTIN;
        t.ident = type_kind_str[TYPE_CHAN];
        t.args = ct_list_new(sizeof(type_t));
        ct_list_push(t.args, &type_chan->element_type);

        return t;
    }

    if (t.kind == TYPE_VEC) {
        type_vec_t *type_vec = t.vec;
        reduction_element(m, &type_vec->element_type, path);

        // vec.len 都是 impl fn 实现，但是如果是 type my_vec = [int] 这样的实现，impl_ident 应该使用默认的 ident。
        t.ident_kind = TYPE_IDENT_BUILTIN;
        t.ident = type_kind_str[TYPE_VEC];
        t.args = ct_list_new(sizeof(type_t));
        ct_list_push(t.args, &type_vec->element_type);

        return t;
    }

    if (t.kind == TYPE_MAP) {
        reduction_element(m, &t.map->key_type, path);
        reduction_element(m, &t.map->value_type, path);
        t.ident_kind = TYPE_IDENT_BUILTIN;
        t.ident = type_kind_str[TYPE_MAP];
        t.args = ct_list_new(sizeof(type_t));
        ct_list_push(t.args, &t.map->key_type);
        ct_list_push(t.args, &t.map->value_type);


        return t;
    }

    if (t.kind == TYPE_SET) {
        reduction_element(m, &t.set->element_type, path);
        t.ident_kind = TYPE_IDENT_BUILTIN;
        t.ident = type_kind_str[TYPE_SET];
        t.args = ct_list_new(sizeof(type_t));
        ct_list_push(t.args, &t.set->element_type);

        return t;
    }

    if (t.kind == TYPE_TUPLE) {
        type_tuple_t *tuple = t.tuple;
        INFER_ASSERTF(tuple->elements->length > 0, "tuple element empty");
        for (int i = 0; i < tuple->elements->length; ++i) {
            type_t *element = ct_list_value(tuple->elements, i);
            reduction_part(m, element, path, inside);
        }
        return t;
    }

    if (t.kind == TYPE_FN) {
        type_fn_t *fn = t.fn;
        reduction_element(m, &fn->return_type, path);
        fn->is_errable = names_errable(fn->return_type); // see analyzer_type for `T!`
        for (int i = 0; i < fn->param_types->length; ++i) {
            type_t *formal_type = ct_list_value(fn->param_types, i);
            reduction_element(m, formal_type, path);
        }

        return t;
    }

    if (t.kind == TYPE_STRUCT) {
        return reduction_struct(m, t, path, inside);
    }

    INFER_ASSERTF(false, "unknown type=%s", type_format(t));
    exit(1);
}

// whether a type lies in one of this name, so that it has no size
static bool reduction_lies_in(char *ident, reduction_path_t *path) {
    for (reduction_path_t *p = path; p->ident; p = p->outer) {
        if (!p->is_arg && str_equal(p->ident, ident)) {
            return true;
        }
        if (!p->inside) {
            return false;
        }
    }
    return false;
}

static bool reduction_is_around(char *key, reduction_path_t *path) {
    for (reduction_path_t *p = path; p->ident; p = p->outer) {
        if (str_equal(p->key, key)) {
            return true;
        }
    }
    return false;
}

// how deep the types a type is made of lie in each other, a named one counts with its arguments only
static int type_depth(type_t *t) {
    list_t *parts = t->args;
    int deepest = 0;
    if (t->kind == TYPE_PTR || t->kind == TYPE_REF) {
        deepest = type_depth(&t->ptr->value_type);
    } else if (t->kind == TYPE_ARR && !t->ident) {
        deepest = type_depth(&t->array->element_type);
    } else if (t->kind == TYPE_FN && !t->ident) {
        deepest = type_depth(&t->fn->return_type);
        parts = t->fn->param_types;
    } else if (t->kind == TYPE_TUPLE && !t->ident) {
        parts = t->tuple->elements;
    } else if (t->kind == TYPE_UNION && !t->ident) {
        parts = t->union_->elements;
    }
    for (int i = 0; parts && i < parts->length; ++i) {
        int depth = type_depth(ct_list_value(parts, i));
        deepest = depth > deepest ? depth : deepest;
    }
    return deepest + 1;
}

// Whether a type names itself with longer and longer arguments, as n_t<T> with a ptr<n_t<[T]>> does. There is no end to
// that, so when it is that much deeper than the outermost one of its name it stays a name.
static bool reduction_grows(char *ident, int depth, reduction_path_t *path) {
    int outermost = depth;
    for (reduction_path_t *p = path; p->ident; p = p->outer) {
        if (str_equal(p->ident, ident)) {
            outermost = p->depth;
        }
    }
    return depth - outermost >= REDUCTION_DEPTH_MAX;
}

// The named type t is made of `expr`. What waits in it waits behind a pointer, so its size is known.
static type_t reduction_made(type_t t, type_t expr, reduction_path_t *path) {
    t.kind = expr.kind;
    t.value = expr.value;
    t.in_heap = expr.in_heap;
    t.status = REDUCTION_STATUS_DONE;
    if (!path->all->made) {
        path->all->made = table_new();
    }
    table_set(path->all->made, path->key, COPY_NEW(type_t, &t));
    return t;
}

/**
 * custom_type a = ...
 * custom_type 此时就是一个 typedef ident
 * @param m
 * @param t
 * @param typedef_stmt the typedef t names
 * @return
 */
static type_t reduction_typedef(module_t *m, type_t t, ast_typedef_stmt_t *typedef_stmt, reduction_path_t *path, bool inside) {
    if (!typedef_stmt->params) {
        INFER_ASSERTF(t.args == NULL, "typedef '%s' args mismatch", t.ident);
        // 检查右值是否 reduce 完成
        if (typedef_stmt->type_expr.status == REDUCTION_STATUS_DONE) {
            type_t temp = type_copy(m, typedef_stmt->type_expr);
            t.kind = temp.kind;
            t.value = temp.value;
            t.in_heap = temp.in_heap;
            t.status = temp.status;
            return t;
        }
    }

    char *key = t.ident;
    if (typedef_stmt->params) {
        INFER_ASSERTF(t.args, "typedef '%s' need param", t.ident);
        INFER_ASSERTF(t.args->length == typedef_stmt->params->length, "typedef '%s' params mismatch",
                      t.ident);
        for (int i = 0; i < t.args->length; ++i) {
            reduction_element(m, ct_list_value(t.args, i), path);
        }
        for (int i = 0; i < t.args->length; ++i) {
            key = str_connect_by(key, itoa(type_hash(*(type_t *) ct_list_value(t.args, i))), GEN_REWRITE_SEPARATOR);
        }
    }

    INFER_ASSERTF(!inside || !reduction_lies_in(t.ident, path), "recycle use type '%s'", t.ident);
    type_t *made = path->all->made ? table_get(path->all->made, key) : NULL;
    if (made) {
        t.kind = made->kind;
        t.value = made->value;
        t.in_heap = made->in_heap;
        t.status = made->status;
        return t;
    }
    if (!inside && reduction_is_around(key, path)) {
        return t;
    }
    int depth = type_depth(&t);
    if (!inside && reduction_grows(t.ident, depth, path)) {
        t.status = REDUCTION_STATUS_DONE;
        return t;
    }
    reduction_path_t around = {.all = path->all, .ident = t.ident, .key = key, .inside = inside, .depth = depth, .outer = path};

    // 判断是否包含 args, 如果包含 args 则需要每一次 reduction 都进行处理
    // 此时的 type alias 相当于重新定义了一个新的类型，并进行了 type_copy, 所以不会存在 reduction 冲突问题, 可以直接返回
    if (typedef_stmt->params) {
        // 类型参数不再进行任何约束, 所有的约束都在 fn 中完成
        table_t *args_table = table_new();
        for (int i = 0; i < t.args->length; ++i) {
            ast_generics_param_t *param = ct_list_value(typedef_stmt->params, i);
            table_set(args_table, param->ident, ct_list_value(t.args, i));
        }

        // 此时只是使用 module 作为一个 context 使用，实际上 type_alias_stmt->params 和 当前 module 并不是同一个文件中的
        if (m->infer_type_args_stack) {
            stack_push(m->infer_type_args_stack, args_table);
        }

        // 对右值进行 copy, 因为泛型会对 type_expr 进行多次展开, 所以需要进行 copy
        type_t right_type_expr = type_copy(m, typedef_stmt->type_expr);

        // reduction 部分的 struct 的 right expr 如果是 struct，也只会进行到 infer_fn_decl 而不会处理 fn body 部分
        // 所以 fn body 部分还是包含 type_param, 如果此时将 type_param_table 置空，会导致后续 infer_fndef 时解析 param 异常
        // 更加正确的做法应该是将 type_param_table 赋值给相应的 ast_fndef
        right_type_expr = reduction_type_visited(m, right_type_expr, &around, true);

        if (m->infer_type_args_stack) {
            stack_pop(m->infer_type_args_stack);
        }
        return reduction_made(t, right_type_expr, &around);
    }

    // interface 需要通过 ident 进行区分，所以这里将 ident 赋值给 type_expr
    if (typedef_stmt->is_interface) {
        typedef_stmt->type_expr.ident_kind = TYPE_IDENT_INTERFACE;
        typedef_stmt->type_expr.ident = t.ident;
    }

    if (typedef_stmt->is_tagged_union) {
        typedef_stmt->type_expr.ident_kind = TYPE_IDENT_TAGGER_UNION;
        typedef_stmt->type_expr.ident = t.ident;
    }

    // nothing in it depends on type arguments that are open where it is named
    ct_stack_t *stack = m->infer_type_args_stack;
    if (!stack) {
        m->infer_type_args_stack = stack_new();
    }
    // Where the typedef comes up again below, it is reduced again as a part of the type around it.
    infer_log_t *log = infer_log;
    if (log && !typedef_stmt->infer_log) {
        infer_log = typedef_stmt->infer_log = NEW(infer_log_t);
    }
    type_t right_type_expr = reduction_type_visited(m, typedef_stmt->type_expr, &around, true);
    typedef_stmt->type_expr = right_type_expr;
    if (right_type_expr.status != REDUCTION_STATUS_DONE) {
        reduction_late(&path->all->waiting, (reduction_late_t) {.part = &typedef_stmt->type_expr});
    }
    infer_log = log;
    m->infer_type_args_stack = stack;

    // an error before all of it is done leaves the typedef as one that is not reduced
    typedef_stmt->type_expr.status = REDUCTION_STATUS_UNDO;
    slice_push(&path->all->typedefs, typedef_stmt);
    return reduction_made(t, right_type_expr, &around);
}

static type_t reduction_type_ident(module_t *m, type_t t, reduction_path_t *path, bool inside) {
    symbol_t *symbol = symbol_table_get(t.ident);
    INFER_ASSERTF(symbol, "typedef '%s' not found", t.ident);
    INFER_ASSERTF(symbol->type == SYMBOL_TYPE, "'%s' is not a type", symbol->ident);

    // 此时的 symbol 可能是其他 module 中声明的符号
    ast_typedef_stmt_t *typedef_stmt = symbol->ast_value;
    bool is_unreduced = typedef_stmt->is_unreduced;
    if (is_unreduced) infer_lock();
    t = reduction_typedef(m, t, typedef_stmt, path, inside);
    if (is_unreduced) infer_unlock();
    infer_add_log(typedef_stmt->infer_log);
    return t;
}

static type_t reduction_tagged_union_type(module_t *m, type_t t, reduction_path_t *path, bool inside) {
    type_tagged_union_t *tagged_union = t.tagged_union;

    for (int i = 0; i < tagged_union->elements->length; ++i) {
        tagged_union_element_t *temp = ct_list_value(tagged_union->elements, i);
        reduction_part(m, &temp->type, path, inside);
    }

    return t;
}

static type_t reduction_union_type(module_t *m, type_t t, reduction_path_t *path, bool inside) {
    type_union_t *type_union = t.union_;
    if (type_union->elements->length == 0) {
        return t;
    }

    for (int i = 0; i < t.union_->elements->length; ++i) {
        type_t *temp = ct_list_value(t.union_->elements, i);
        reduction_part(m, temp, path, inside);
    }

    return t;
}

static type_t reduction_enum(module_t *m, type_t t, reduction_path_t *path) {
    type_enum_t *enum_type = t.enum_;
    reduction_element(m, &enum_type->element_type, path);

    // enum 只支持 integer 类型作为 discriminant
    INFER_ASSERTF(is_integer(enum_type->element_type.kind),
                  "enum only supports integer types, got '%s'", type_format(enum_type->element_type));

    // 计算所有枚举成员的值并处理 payload 类型
    int64_t auto_value = 0;
    for (int i = 0; i < enum_type->properties->length; ++i) {
        enum_property_t *prop = ct_list_value(enum_type->properties, i);

        // 处理带 payload 的变体
        if (prop->value_expr) {
            ast_expr_t *value_expr = prop->value_expr;
            // 对表达式进行推断
            infer_in_type(m, value_expr, enum_type->element_type);

            INFER_ASSERTF(value_expr->assert_type == AST_EXPR_LITERAL,
                          "enum member '%s' value must be a integer literal", prop->name);

            ast_literal_t *literal = value_expr->value;
            INFER_ASSERTF(is_integer(literal->kind),
                          "enum member '%s' value must be a integer literal", prop->name);

            auto_value = atoll(literal->value);
        }
        // 没有显式值，使用自动递增值
        if (prop->value != auto_value) {
            prop->value = auto_value;
        }
        auto_value++;
    }

    return t;
}

static type_t reduction_interface(module_t *m, type_t t, reduction_path_t *path) {
    type_interface_t *type_interface = t.interface;
    generics_interface_fill_builtin_alloc_types(t);

    for (int i = 0; i < type_interface->elements->length; ++i) {
        type_t *temp = ct_list_value(type_interface->elements, i);
        reduction_element(m, temp, path);
    }

    if (type_interface->alloc_types && type_interface->alloc_types->length > 0) {
        for (int i = 0; i < type_interface->alloc_types->length; ++i) {
            type_t *alloc_type = ct_list_value(type_interface->alloc_types, i);
            reduction_element(m, alloc_type, path);
        }
    }

    if (type_interface->deny_types && type_interface->deny_types->length > 0) {
        for (int i = 0; i < type_interface->deny_types->length; ++i) {
            type_t *deny_type = ct_list_value(type_interface->deny_types, i);
            reduction_element(m, deny_type, path);
        }
    }

    return t;
}

// t without the default values in it, those are left in all->defaults
static type_t reduction_shape(module_t *m, type_t t, reduction_t *all) {
    reduction_path_t outermost = {.all = all};
    t = reduction_type_visited(m, t, &outermost, true);

    infer_log_t *log = infer_log;
    for (int i = 0; i < all->waiting.count; ++i) {
        reduction_late_t *late = all->waiting.take[i];
        infer_log = late->log;
        reduction_part(m, late->part, &outermost, true);
    }
    infer_log = log;
    if (t.status != REDUCTION_STATUS_DONE) {
        t = reduction_type_visited(m, t, &outermost, true);
    }
    for (int i = 0; i < all->typedefs.count; ++i) {
        ast_typedef_stmt_t *typedef_stmt = all->typedefs.take[i];
        typedef_stmt->type_expr.status = REDUCTION_STATUS_DONE;
    }
    return t;
}

static void reduction_defaults(module_t *m, slice_t *defaults) {
    infer_log_t *log = infer_log;
    for (int i = 0; i < defaults->count; ++i) {
        reduction_late_t *late = defaults->take[i];
        if (!late->property->right_ready) {
            infer_log = late->log;
            infer_default(m, late->property);
        }
    }
    infer_log = log;
}

type_t reduction_type(module_t *m, type_t t) {
    reduction_t all = {0};
    t = reduction_shape(m, t, &all);
    reduction_defaults(m, &all.defaults);
    return t;
}

static type_t reduction_type_visited(module_t *m, type_t t, reduction_path_t *path, bool inside) {
    assert(t.kind > 0);

    if (t.status != REDUCTION_STATUS_DONE && type_is_ident(&t)) {
        t.ident = rewrite_type_use(m, t.ident);
    }

    char *ident = t.ident;
    type_ident_kind ident_kind = t.ident_kind;
    list_t *args = t.args;
    bool in_heap = t.in_heap;
    int waiting = path->all->waiting.count;

    if (t.kind == TYPE_UNKNOWN) {
        return t;
    }

    if (type_is_laid_out(&t)) {
        return t;
    }

    // 跳过已经完成 reduction 的 type
    if (t.status == REDUCTION_STATUS_DONE) {
        goto STATUS_DONE;
    }

    if (type_is_ident(&t)) {
        t = reduction_type_ident(m, t, path, inside);
        goto STATUS_DONE;
    }

    // 泛型参数实例化 e.g. T -> u8
    if (t.kind == TYPE_IDENT && t.ident_kind == TYPE_IDENT_GENERICS_PARAM) {
        if (!m->infer_type_args_stack) {
            goto STATUS_DONE;
        }

        table_t *arg_table = stack_top(m->infer_type_args_stack);

        if (!arg_table) {
            goto STATUS_DONE;
        }

        type_t *arg_type = table_get(arg_table, t.ident);
        if (!arg_type) {
            goto STATUS_DONE;
        }

        assert(arg_table);
        // the argument may wait where it was written, here its size may be needed
        reduction_path_t around = *path;
        around.is_arg = true;
        t = reduction_type_visited(m, type_copy(m, *arg_type), &around, inside);
        ident = t.ident;
        ident_kind = t.ident_kind;
        args = t.args;

        goto STATUS_DONE;
    }

    if (t.kind == TYPE_TAGGED_UNION) {
        t = reduction_tagged_union_type(m, t, path, inside);
        goto STATUS_DONE;
    }

    if (t.kind == TYPE_UNION) {
        t = reduction_union_type(m, t, path, inside);
        goto STATUS_DONE;
    }

    if (t.kind == TYPE_INTERFACE) {
        t = reduction_interface(m, t, path);
        goto STATUS_DONE;
    }

    if (t.kind == TYPE_ENUM) {
        t = reduction_enum(m, t, path);
        goto STATUS_DONE;
    }

    // 只有 typedef ident 才有中间状态的说法
    if (is_origin_kind(t.kind)) {
        t.status = REDUCTION_STATUS_DONE;
        t.ident = type_kind_str[t.kind];
        t.ident_kind = TYPE_IDENT_BUILTIN;
        t.args = NULL;
        goto STATUS_DONE;
    }

    // infer complex type
    if (is_complex_type(t)) {
        t = reduction_complex_type(m, t, path, inside);
        goto STATUS_DONE;
    }

    INFER_ASSERTF(false, "cannot reduction type %s", type_format(t));
STATUS_DONE:;
    bool waits = t.status != REDUCTION_STATUS_DONE && (type_is_ident(&t) || path->all->waiting.count > waiting);
    if (waits && !type_can_size(t)) {
        return t;
    }
    t.status = waits ? REDUCTION_STATUS_UNDO : REDUCTION_STATUS_DONE;
    t.in_heap = kind_in_heap(t.kind);
    if (in_heap == true) {
        // 逃逸分析特殊处理
        t.in_heap = true;
    }

    t.storage_kind = type_storage_kind(t);
    t.storage_size = type_storage_size(t);
    t.map_imm_kind = type_map_imm_kind(t);
    t.abi_struct = type_abi_struct(t);
    t.align = type_alignof(t);

    // 固定数组的大小暂时禁止超过 64KB, 如果需要超过 64 KB 可以使用 vec?
    // 如果 array 超过 64KB 则在堆上进行分配
    if (t.kind == TYPE_ARR && t.storage_size > TYPE_ARR_STACK_MAX) {
        t.in_heap = true;
    }

    // ident 继承, 而不是基于 builtin 生成
    if (ident_kind > 0) {
        t.ident_kind = ident_kind;
        t.ident = ident;
        t.args = args; // args 与 ident 绑定
    }

    if (!waits && type_can_size(t)) {
        infer_add_rtype(t);
        t.laid_out = NEW(type_laid_out_t);
        *t.laid_out = (type_laid_out_t) {
                .ident = t.ident,
                .args = t.args,
                .value = t.value,
                .env = t.kind == TYPE_FN ? t.fn->env : NULL,
                .ident_kind = t.ident_kind,
                .kind = t.kind,
                .in_heap = t.in_heap,
        };
    }

    return t;
}

/**
 * 为了能够和 impl 中声明的 fn 进行 compare, 需要将 fn 将 self 参数暂时去除, 并且不改变 fndef 中的 ident/return_type/type 等
 */
static type_t infer_impl_fn_decl(module_t *m, ast_fndef_t *fndef) {
    assert(fndef->impl_type.kind > 0);

    // 对 fndef 进行类型还原
    type_fn_t *f = NEW(type_fn_t);
    f->fn_name = fndef->fn_name;
    f->is_tpl = fndef->is_tpl;
    f->is_errable = fndef->is_errable;
    f->is_x = fndef->is_x;
    f->param_types = ct_list_new(sizeof(type_t));
    f->return_type = reduction_type(m, fndef->return_type);
    f->self_kind = fndef->self_kind;

    // 跳过 self(仅当存在 receiver)
    int start_index = (fndef->is_static || fndef->self_kind == PARAM_SELF_NULL) ? 0 : 1;
    for (int i = start_index; i < fndef->params->length; ++i) {
        ast_var_decl_t *param = ct_list_value(fndef->params, i);

        param->type = reduction_type(m, param->type);
        ct_list_push(f->param_types, &param->type);
    }

    f->is_rest = fndef->rest_param;
    type_t result = type_new(TYPE_FN, f);
    result.status = REDUCTION_STATUS_DONE;

    return result;
}


/**
 * 对参数和返回值进行了类型推导，其中 self 对应的 struct 还没有 reduction 还没有处理完成
 * 所以无法对 self 进行 struct 还原。
 * @param m
 * @param fndef
 */
static type_t infer_fn_decl(module_t *m, ast_fndef_t *fndef, type_t target_type) {
    if (fndef->type.status == REDUCTION_STATUS_DONE) {
        if (target_type.kind != TYPE_UNKNOWN) {
            // compare 类型比较
            if (type_compare_no_ident(target_type, fndef->type)) {
                fndef->type.ident = target_type.ident; // literal new ident 直接继承
                fndef->type.ident_kind = target_type.ident_kind;
                fndef->type.args = target_type.args;
            }
        }

        return fndef->type;
    }

    if (fndef->is_generics && m->infer_type_args_stack) {
        table_t *args_table = stack_top(m->infer_type_args_stack);
        if (args_table) {
            for (int i = 0; i < fndef->generics_params->length; i++) {
                ast_generics_param_t *param = ct_list_value(fndef->generics_params, i);
                INFER_ASSERTF(table_exist(args_table, param->ident), "cannot infer generics fn `%s`",
                              fndef->fn_name);
            }
        }
    }

    // Keep the original body for callback instantiation. A local template owns
    // its own children, just like a top-level generic function.
    if (fndef->body && !fndef->is_asm && (fndef->is_local || !fndef->generics_args_hash)) {
        for (int i = 0; i < fndef->params->length; ++i) {
            ast_var_decl_t *param = ct_list_value(fndef->params, i);
            if (!declares_callback(param->type)) continue;
            ast_fndef_t source = *fndef;
            source.is_local = false;
            fndef->callback_template = ast_fndef_copy(m, &source);
            break;
        }
    }

    // 对 fndef 进行类型还原
    type_fn_t *type_fn = NEW(type_fn_t);
    type_fn->fn_name = fndef->fn_name;
    type_fn->is_tpl = fndef->is_tpl;
    type_fn->is_errable = fndef->is_errable;
    type_fn->is_x = fndef->is_x;
    type_fn->param_types = ct_list_new(sizeof(type_t));
    fndef->return_type.status = REDUCTION_STATUS_UNDO;
    type_fn->return_type = reduction_type(m, fndef->return_type);
    infer_errable_return(m, type_fn);

    for (int i = 0; i < fndef->params->length; ++i) {
        ast_var_decl_t *param = ct_list_value(fndef->params, i);
        type_t type = reduction_type(m, param->type);
        if (fndef->is_impl && !fndef->is_static && fndef->self_kind != PARAM_SELF_NULL && i == 0) {
            if (type.storage_kind != STORAGE_KIND_PTR) {
                // DIR/IND
                if (fndef->self_kind == PARAM_SELF_REF_T) {
                    type = type_refof(type); // TODO cannot refof
                } else if (fndef->self_kind == PARAM_SELF_PTR_T) {
                    type = type_ptrof(type);
                } else {
                    // not need  handle
                }
            } else {
                if (is_impl_builtin_type(type.kind)) {
                    INFER_ASSERTF(fndef->self_kind == PARAM_SELF_T,
                                  "heap-allocated builtin type '%s' requires explicit `self` receiver; use `fn %s.method(self)`",
                                  type_format(type), type_format(type));
                } else {
                    // not need handle, like ptr/ref/interface...
                    INFER_ASSERTF(fndef->self_kind == PARAM_SELF_REF_T,
                                  "heap-allocated type '%s' requires `&self` receiver; use `fn T.method(&self)`",
                                  type_format(type));
                }
            }

            type_fn->self_kind = fndef->self_kind;
        }

        ct_list_push(type_fn->param_types, &type);
    }
    // written when all of it is there, a declaration may be left and come again
    fndef->is_errable = type_fn->is_errable;
    fndef->return_type = type_fn->return_type;
    for (int i = 0; i < fndef->params->length; ++i) {
        ast_var_decl_t *param = ct_list_value(fndef->params, i);
        param->type = *(type_t *) ct_list_value(type_fn->param_types, i);
    }

    type_fn->is_rest = fndef->rest_param;
    type_t result = type_new(TYPE_FN, type_fn);
    result.abi_struct = type_abi_struct(result);
    result.status = REDUCTION_STATUS_DONE;

    if (target_type.kind != TYPE_UNKNOWN) {
        // compare 类型比较
        if (type_compare_no_ident(target_type, result)) {
            result.ident = target_type.ident; // literal new ident 直接继承
            result.ident_kind = target_type.ident_kind;
            result.args = target_type.args;
        }
    }

    // 冗余一份，方便计算使用
    fndef->type = result;
    fndef->infer.returns_fn = fndef->return_type.kind == TYPE_FN && fndef->body;
    return result;
}

/**
 * 包含 body
 * @param m
 * @param fn
 */
static type_t asm_unknown_type() {
    return type_kind_new(TYPE_UNKNOWN);
}

// the values an asm fn takes and returns: integers, floats, bools and pointers
static bool infer_asm_value_type(type_t t) {
    return is_number(t.kind) || t.kind == TYPE_BOOL || t.kind == TYPE_PTR || t.kind == TYPE_ANYPTR;
}

// a variable or a register of an asm body holds one of these, or a vector
static void infer_asm_var_type(module_t *m, ast_expr_t *expr, type_t t) {
    SET_LINE_COLUMN(expr);
    INFER_ASSERTF(infer_asm_value_type(t) || is_vector(t.kind), "asm variable type '%s' is not supported", type_format(t));
}

static bool infer_asm_int_like(type_t t) {
    return is_integer(t.kind) || t.kind == TYPE_PTR || t.kind == TYPE_ANYPTR;
}

// a register of this type holds an address, or a distance between two
static bool infer_asm_address(type_t t) {
    return infer_asm_int_like(t) && type_sizeof(t) == POINTER_SIZE;
}

static type_t infer_asm_hw_type(reg_t *hw) {
    if (hw->flag & FLAG(LIR_FLAG_ALLOC_FLOAT)) {
        return type_kind_new(hw->size == DWORD ? TYPE_FLOAT32 : TYPE_FLOAT64);
    }

    switch (hw->size) {
        case BYTE:
            return type_kind_new(TYPE_UINT8);
        case WORD:
            return type_kind_new(TYPE_UINT16);
        case DWORD:
            return type_kind_new(TYPE_UINT32);
        default:
            return type_kind_new(TYPE_UINT64);
    }
}

// the key of a register in the tables of a fn: R0 or amd64.RAX
static char *infer_asm_reg_key(ast_asm_reg_t *reg) {
    return reg->arch ? dsprintf("%s.%s", reg->arch, reg->name) : reg->name;
}

/**
 * A register that `T REG =` gave a type has that type. Otherwise an arch register holds the type of its width and a
 * generic register has no type of its own
 */
static type_t infer_asm_reg_type(module_t *m, ast_expr_t *expr) {
    ast_asm_reg_t *reg = expr->value;

    ast_fndef_t *fn = m->current_fn;
    if (fn && fn->asm_reg_types) {
        char *key = infer_asm_reg_key(reg);
        type_t *declared = table_get(fn->asm_reg_types, key);
        if (declared) {
            return *declared;
        }
        table_set(fn->asm_reg_mentions, key, key);
    }

    if (!reg->arch) {
        return asm_unknown_type();
    }

    SET_LINE_COLUMN(expr);
    reg_t *hw = reg_find_asm(reg->name);
    INFER_ASSERTF(hw, "unknown register '%s.%s'", reg->arch, reg->name);
    return infer_asm_hw_type(hw);
}

/**
 * The type an operand brings to its instruction, unknown for a literal, a generic register or a
 * variable that is not assigned yet
 */
static type_t infer_asm_known_type(module_t *m, ast_expr_t *expr) {
    switch (expr->assert_type) {
        case AST_EXPR_IDENT: {
            symbol_t *s = symbol_table_get(((ast_ident *) expr->value)->literal);
            if (!s || s->type != SYMBOL_VAR) {
                return asm_unknown_type();
            }

            ast_var_decl_t *decl = s->ast_value;
            if (decl->type.kind == TYPE_UNKNOWN) {
                return asm_unknown_type();
            }
            reduction_at(m, &decl->type);
            return decl->type;
        }
        case AST_EXPR_ASM_REG:
            return infer_asm_reg_type(m, expr);
        case AST_EXPR_AS:
            return infer_right_expr(m, expr, asm_unknown_type());
        default:
            return asm_unknown_type();
    }
}

/**
 * A generic register is of one kind: R and S hold integers, F floats and V vectors. The type picks the register of
 * the arch, so a type of another kind would name a register of that kind instead
 */
static void infer_asm_reg_kind(module_t *m, ast_expr_t *expr) {
    ast_asm_reg_t *reg = expr->value;
    type_kind kind = expr->type.kind;
    if (reg->arch || kind == TYPE_UNKNOWN) {
        return;
    }

    bool special = str_equal(reg->name, "SP") || str_equal(reg->name, "FP");
    bool fits = !is_float(kind) && !is_vector(kind);
    if (!special && reg->name[0] == 'F') {
        fits = is_float(kind);
    } else if (!special && reg->name[0] == 'V') {
        fits = is_vector(kind);
    }
    INFER_ASSERTF(fits, "%s does not fit register '%s'", type_format(expr->type), reg->name);
}

// a literal goes where a value of its kind goes, an integer also to a float or a pointer
static bool infer_asm_literal_fits(type_kind literal, type_t t) {
    if (is_integer(literal)) {
        return is_number(t.kind) || infer_asm_int_like(t);
    }
    if (is_float(literal)) {
        return is_float(t.kind);
    }
    if (literal == TYPE_BOOL) {
        return t.kind == TYPE_BOOL;
    }
    return literal == TYPE_NULL && (t.kind == TYPE_PTR || t.kind == TYPE_ANYPTR);
}

// arithmetic on numbers, @sizeof and @offsetof becomes one number, false when a part is known at run time only
static bool infer_asm_fold(module_t *m, ast_expr_t *expr) {
    switch (expr->assert_type) {
        case AST_EXPR_LITERAL:
            return true;
        case AST_MACRO_EXPR_SIZEOF:
        case AST_MACRO_EXPR_OFFSETOF: {
            infer_right_expr(m, expr, asm_unknown_type());
            int64_t value;
            if (expr->assert_type == AST_MACRO_EXPR_SIZEOF) {
                value = (int64_t) ((ast_macro_sizeof_expr_t *) expr->value)->target_type.storage_size;
            } else {
                ast_macro_offsetof_expr_t *ast = expr->value;
                value = (int64_t) type_struct_offset(ast->target_type.struct_, ast->field);
            }
            ast_literal_t *literal = NEW(ast_literal_t);
            literal->kind = TYPE_INT;
            literal->value = dsprintf("%" PRId64, value);
            expr->assert_type = AST_EXPR_LITERAL;
            expr->value = literal;
            return true;
        }
        case AST_EXPR_UNARY:
            if (!infer_asm_fold(m, &((ast_unary_expr_t *) expr->value)->operand)) {
                return false;
            }
            break;
        case AST_EXPR_BINARY: {
            ast_binary_expr_t *binary = expr->value;
            if (!infer_asm_fold(m, &binary->left) || !infer_asm_fold(m, &binary->right)) {
                return false;
            }
            break;
        }
        default:
            return false;
    }
    analyzer_constant_folding(m, expr);
    return expr->assert_type == AST_EXPR_LITERAL;
}

/**
 * An operand is a variable, a register, a constant or memory. Anything else would be work the line does not show
 */
static void infer_asm_operand(module_t *m, ast_expr_t *expr, type_t t) {
    SET_LINE_COLUMN(expr);

    // 7 as u8, @sizeof(T) and 2 * 8 are numbers
    ast_expr_t *number = expr->assert_type == AST_EXPR_AS ? &((ast_as_expr_t *) expr->value)->src : expr;
    bool folded = infer_asm_fold(m, number);
    SET_LINE_COLUMN(expr);

    switch (expr->assert_type) {
        case AST_EXPR_ASM_REG: {
            type_t reg_type = infer_asm_reg_type(m, expr);
            expr->type = reg_type.kind == TYPE_UNKNOWN ? t : reg_type;
            infer_asm_reg_kind(m, expr);
            return;
        }
        case AST_EXPR_ASM_MEM: {
            ast_asm_mem_t *mem = expr->value;
            type_t base_type = infer_asm_known_type(m, mem->base);
            infer_asm_operand(m, mem->base,
                              base_type.kind == TYPE_UNKNOWN ? type_kind_new(TYPE_UINT64) : base_type);
            INFER_ASSERTF(mem->base->assert_type != AST_EXPR_LITERAL, "memory base must be a variable or a register");
            INFER_ASSERTF(infer_asm_address(mem->base->type), "memory base must be a pointer or a 64 bit integer, actual=%s",
                          type_format(mem->base->type));

            if (mem->index) {
                type_t index_type = infer_asm_known_type(m, mem->index);
                infer_asm_operand(m, mem->index,
                                  index_type.kind == TYPE_UNKNOWN ? type_kind_new(TYPE_UINT64) : index_type);
                INFER_ASSERTF(infer_asm_address(mem->index->type), "memory index must be a 64 bit integer, actual=%s",
                              type_format(mem->index->type));
            }

            for (int i = 0; mem->layouts && i < mem->layouts->count; ++i) {
                ast_expr_t *term = mem->layouts->take[i];
                infer_asm_fold(m, term);
                mem->disp += literal_int64(((ast_literal_t *) term->value)->value, NULL);
            }
            mem->layouts = NULL;

            expr->type = t;
            return;
        }
        case AST_EXPR_LITERAL: {
            INFER_ASSERTF(!is_vector(t.kind), "type inconsistency, expect=%s, actual=literal, fill a vector with it first",
                          type_format(t));
            type_kind literal = ((ast_literal_t *) expr->value)->kind;
            INFER_ASSERTF(literal != TYPE_STRING, "a string is no asm operand");
            INFER_ASSERTF(t.kind == TYPE_UNKNOWN || infer_asm_literal_fits(literal, t),
                          "type inconsistency, expect=%s, actual=%s", type_format(t), type_format(type_kind_new(literal)));
            expr->type = reduction_type(m, infer_literal(m, expr, t));
            return;
        }
        case AST_EXPR_AS: {
            INFER_ASSERTF(folded, "an operand is a variable, a register or a constant, compute it on a line of its own");
            type_t target = reduction_type(m, ((ast_as_expr_t *) expr->value)->target_type);
            type_kind literal = ((ast_literal_t *) number->value)->kind;
            INFER_ASSERTF(infer_asm_literal_fits(literal, target), "type inconsistency, expect=%s, actual=%s",
                          type_format(target), type_format(type_kind_new(literal)));
            break;
        }
        case AST_EXPR_IDENT: {
            ast_ident *ident = expr->value;
            symbol_t *s = symbol_table_get(ident->literal);
            if (s && s->type == SYMBOL_VAR) {
                ast_var_decl_t *decl = s->ast_value;
                INFER_ASSERTF(decl->type.kind != TYPE_UNKNOWN, "variable '%s' used before assignment",
                              ident->display_literal);
                INFER_ASSERTF(s->is_local, "global '%s' is in memory, read it with LEA and LD", ident->display_literal);
            }
            break;
        }
        default:
            INFER_ASSERTF(false, "an operand is a variable, a register or a constant, compute it on a line of its own");
    }

    type_t actual = infer_right_expr(m, expr, asm_unknown_type());
    if (t.kind == TYPE_UNKNOWN) {
        return;
    }

    // signedness lives in the instruction, integers of one width mix freely
    bool same = type_compare(t, actual) ||
                (infer_asm_int_like(t) && infer_asm_int_like(actual) && type_sizeof(t) == type_sizeof(actual));
    INFER_ASSERTF(same, "type inconsistency, expect=%s, actual=%s", type_format(t), type_format(actual));
}

// the type a destination brings to its line: the type it is declared with, or that of the variable or register it names
static type_t infer_asm_dst_type(module_t *m, ast_asm_dst_t *dst) {
    if (!dst->decl) {
        return infer_asm_known_type(m, dst->expr);
    }
    if (dst->decl->type.kind == TYPE_UNKNOWN) {
        return asm_unknown_type();
    }
    dst->decl->type = reduction_type(m, dst->decl->type);
    infer_asm_var_type(m, dst->expr, dst->decl->type);
    return dst->decl->type;
}

static void infer_asm_dst(module_t *m, ast_asm_dst_t *dst, type_t t) {
    // the first assignment of a variable gives it its type
    if (dst->decl && dst->decl->type.kind == TYPE_UNKNOWN) {
        infer_asm_var_type(m, dst->expr, t);
        dst->decl->type = t;
    }

    infer_asm_operand(m, dst->expr, t);
}

// a register with no type on its line: R, S, SP and FP hold a u64, F or V cannot be decided
static type_t infer_asm_reg_default_type(module_t *m, ast_expr_t *expr) {
    ast_asm_reg_t *reg = expr->value;
    if ((reg->name[0] == 'F' && !str_equal(reg->name, "FP")) || reg->name[0] == 'V') {
        SET_LINE_COLUMN(expr);
        INFER_ASSERTF(false, "cannot infer type of register '%s'", reg->name);
    }
    return type_kind_new(TYPE_UINT64);
}

static bool infer_asm_same_reg(ast_expr_t *a, ast_expr_t *b) {
    reg_t *x = reg_asm_named(((ast_asm_reg_t *) a->value)->arch, ((ast_asm_reg_t *) a->value)->name);
    reg_t *y = reg_asm_named(((ast_asm_reg_t *) b->value)->arch, ((ast_asm_reg_t *) b->value)->name);
    return x && y && x->index == y->index &&
           (x->flag & FLAG(LIR_FLAG_ALLOC_FLOAT)) == (y->flag & FLAG(LIR_FLAG_ALLOC_FLOAT));
}

/**
 * A vector an inst takes, or a #naked asm in a register, is in one register. When it is wider than those of the target
 * the asm is code for an amd64 CPU with wider ones, AVX2 for 32 bytes and AVX-512 for 64: the compiler uses them in the
 * whole asm, and the caller of the asm asks the CPU for them
 */
static void infer_asm_one_register(module_t *m, type_t t) {
    ast_fndef_t *fn = m->current_fn;
    if (BUILD_ARCH == ARCH_AMD64 && is_vector(t.kind)) {
        fn->asm_vector_bytes = max(fn->asm_vector_bytes, vector_bytes(t.kind));
    }
}

// a register CALL reads or writes keeps the type it was declared with, else it is the i-th of the signature
static void infer_asm_call_reg(module_t *m, ast_expr_t *expr, list_t *signature, int i) {
    SET_LINE_COLUMN(expr);
    INFER_ASSERTF(expr->assert_type == AST_EXPR_ASM_REG,
                  "CALL reads and writes registers, nothing moves a variable into one");
    ast_asm_reg_t *reg = expr->value;
    INFER_ASSERTF(reg_asm_named(reg->arch, reg->name),
                  "CALL reads and writes registers, '%s' is outside the register table", reg->name);
    type_t t = infer_asm_reg_type(m, expr);
    if (signature && i < signature->length) {
        type_t expected = reduction_type(m, ((ast_var_decl_t *) ct_list_value(signature, i))->type);
        infer_asm_one_register(m, expected);
        t = t.kind == TYPE_UNKNOWN ? expected : t;
    }
    infer_asm_operand(m, expr, t.kind == TYPE_UNKNOWN ? infer_asm_reg_default_type(m, expr) : t);
}

// CALL and JMP of #naked asm read the registers of its parameters, and CALL writes those of its results, as its
// signature says
static void infer_asm_naked_call(module_t *m, ast_asm_inst_t *inst, ast_fndef_t *target, list_t *args) {
    int arg_count = args ? args->length : 0;
    bool is_jump = inst->inst->kind == ASM_JMP;
    bool same = arg_count == target->params->length &&
                (is_jump || inst->dsts->count == target->naked_results->length);
    for (int i = 0; same && i < arg_count; ++i) {
        ast_var_decl_t *param = ct_list_value(target->params, i);
        same = infer_asm_same_reg(ct_list_value(args, i), param->reg);
    }
    for (int i = 0; same && i < inst->dsts->count; ++i) {
        ast_var_decl_t *result = ct_list_value(target->naked_results, i);
        same = infer_asm_same_reg(((ast_asm_dst_t *) inst->dsts->take[i])->expr, result->reg);
    }
    if (same) {
        return;
    }

    m->current_line = inst->line;
    m->current_column = inst->column;
    INFER_ASSERTF(false, "#naked asm '%s' is called as %s", target->fn_name,
                  ast_naked_call(target, inst->inst->name));
}

/**
 * Without a typed operand on the line: R, S, SP and FP hold a u64, a literal keeps its own type, and F or
 * V cannot be decided
 */
static type_t infer_asm_default_type(module_t *m, ast_asm_inst_t *inst) {
    slice_t *exprs = slice_new();
    for (int i = 0; i < inst->dsts->count; ++i) {
        slice_push(exprs, ((ast_asm_dst_t *) inst->dsts->take[i])->expr);
    }
    slice_concat(exprs, inst->srcs);

    for (int i = 0; i < exprs->count; ++i) {
        ast_expr_t *expr = exprs->take[i];
        if (expr->assert_type != AST_EXPR_ASM_REG) {
            continue;
        }

        return infer_asm_reg_default_type(m, expr);
    }

    for (int i = 0; i < inst->srcs->count; ++i) {
        ast_expr_t *expr = inst->srcs->take[i];
        if (expr->assert_type == AST_EXPR_LITERAL) {
            type_kind literal = ((ast_literal_t *) expr->value)->kind;
            return type_kind_new(literal == TYPE_NULL ? TYPE_ANYPTR : literal);
        }
    }

    return type_kind_new(TYPE_UINT64);
}

// memory is reached through LD, ST and LEA, and through the loads that UEXT and SEXT are
static void infer_asm_mem_check(module_t *m, ast_asm_inst_t *inst) {
    asm_kind_t kind = inst->inst->kind;
    for (int i = 0; i < inst->dsts->count; ++i) {
        ast_expr_t *expr = ((ast_asm_dst_t *) inst->dsts->take[i])->expr;
        SET_LINE_COLUMN(expr);
        if (kind == ASM_ST) {
            INFER_ASSERTF(expr->assert_type == AST_EXPR_ASM_MEM, "ST expects a memory destination");
        } else {
            INFER_ASSERTF(expr->assert_type != AST_EXPR_ASM_MEM, "a memory destination is only allowed in ST");
        }
    }

    for (int i = 0; i < inst->srcs->count; ++i) {
        ast_expr_t *expr = inst->srcs->take[i];
        SET_LINE_COLUMN(expr);
        if (kind == ASM_LD) {
            INFER_ASSERTF(expr->assert_type == AST_EXPR_ASM_MEM, "LD expects a memory operand");
        } else if (kind != ASM_LEA && !asm_inst_extends(inst->inst)) {
            INFER_ASSERTF(expr->assert_type != AST_EXPR_ASM_MEM,
                          "memory operand is only allowed in LD, ST, LEA, UEXT and SEXT");
        }
    }
}

/**
 * The lanes a vector instruction works on, the same at every width: VMUL has no 8 or 64 bit integer
 * lanes and VDIV only float lanes, which neither NEON nor SSE have. The other instructions besides MOV
 * take no vectors
 */
static bool infer_asm_vector_supports(asm_inst_t *inst, type_kind kind) {
    type_kind lane = vector_lane_kind(kind);
    switch (inst->code) {
        case LIR_OPCODE_VMUL:
            return is_float(lane) || lane == TYPE_INT16 || lane == TYPE_UINT16 || lane == TYPE_INT32 ||
                   lane == TYPE_UINT32;
        case LIR_OPCODE_VDIV:
            return is_float(lane);
        default:
            return inst->is_vector || inst->kind == ASM_MOV;
    }
}

// what a conversion converts, NULL when from and to are that
static char *infer_asm_convert_mismatch(lir_opcode_t code, type_t from, type_t to) {
    // a bool is 0 or 1 in a byte
    bool from_int = infer_asm_int_like(from) || from.kind == TYPE_BOOL;
    bool to_int = infer_asm_int_like(to) || to.kind == TYPE_BOOL;
    int64_t from_size = type_sizeof(from);
    int64_t to_size = type_sizeof(to);
    switch (code) {
        case LIR_OPCODE_SEXT:
        case LIR_OPCODE_UEXT:
            return from_int && to_int && from_size < to_size ? NULL : "an integer to a wider one";
        case LIR_OPCODE_TRUNC:
            return from_int && to_int && from_size > to_size ? NULL : "an integer to a narrower one";
        case LIR_OPCODE_FEXT:
            return is_float(from.kind) && is_float(to.kind) && from_size != to_size ? NULL
                                                                                    : "f32 to f64 or f64 to f32";
        case LIR_OPCODE_FTOSI:
        case LIR_OPCODE_FTOUI:
            return is_float(from.kind) && to_int ? NULL : "a float to an integer";
        default:
            assert(code == LIR_OPCODE_SITOF || code == LIR_OPCODE_UITOF);
            return from_int && is_float(to.kind) ? NULL : "an integer to a float";
    }
}

// the result of LEA and ALLOCA, own is its type when the destination brings none
static void infer_asm_address_dst(module_t *m, ast_asm_inst_t *inst, ast_asm_dst_t *dst, type_t dst_type, type_t own) {
    if (dst_type.kind == TYPE_UNKNOWN) {
        dst_type = own;
    }
    m->current_line = inst->line;
    m->current_column = inst->column;
    INFER_ASSERTF(infer_asm_address(dst_type), "%s gives an address, actual=%s", inst->inst->name, type_format(dst_type));
    infer_asm_dst(m, dst, dst_type);
    inst->type = dst_type;
}

static void infer_asm_inst(module_t *m, ast_fndef_t *fn, ast_asm_inst_t *inst) {
    asm_kind_t kind = inst->inst->kind;
    infer_asm_mem_check(m, inst);
    m->current_line = inst->line;
    m->current_column = inst->column;

    ast_asm_dst_t *dst = inst->dsts->count > 0 ? inst->dsts->take[0] : NULL;
    type_t dst_type = dst ? infer_asm_dst_type(m, dst) : asm_unknown_type();

    switch (kind) {
        case ASM_NOP:
            return;
        case ASM_RET: {
            type_t ret = fn->return_type;
            // #naked asm leaves its results in the registers its signature names
            if (fn->is_naked) {
                INFER_ASSERTF(inst->srcs->count == 0,
                              "#naked asm leaves its results in their registers, RET takes no value");
                return;
            }
            if (inst->srcs->count == 0) {
                INFER_ASSERTF(ret.kind == TYPE_VOID, "RET requires a value of type %s", type_format(ret));
                return;
            }

            INFER_ASSERTF(ret.kind != TYPE_VOID, "RET requires no value");
            infer_asm_operand(m, inst->srcs->take[0], ret);
            inst->type = ret;
            return;
        }
        case ASM_CALL: {
            // the destination takes the result like any asm line, an integer register of the same width fits
            type_t ret = infer_right_expr(m, inst->srcs->take[0], asm_unknown_type());
            if (dst) {
                infer_asm_dst(m, dst, ret);
            }
            inst->type = ret;
            return;
        }
        case ASM_JMP:
        case ASM_RAW_CALL: {
            if (inst->label_mask) {
                return;
            }

            // a global fn by its name, CALL f(R5, R8) reads R5 and R8 and the registers before '=' are written,
            // nothing moves them. JMP f(R5, R8) leaves #naked asm for f
            ast_expr_t *callee = inst->srcs->take[0];
            list_t *args = NULL;
            if (callee->assert_type == AST_CALL) {
                ast_call_t *call = callee->value;
                args = call->args;
                callee = &call->left;
            }
            type_t callee_type = infer_right_expr(m, callee, asm_unknown_type());

            symbol_t *s = NULL;
            if (callee->assert_type == AST_EXPR_IDENT) {
                s = symbol_table_get(((ast_ident *) callee->value)->literal);
            }
            INFER_ASSERTF(s && s->type == SYMBOL_FN, "%s expects a fn name", inst->inst->name);
            INFER_ASSERTF(callee_type.fn->is_x, "calling .n fn '%s' from .x fn '%s' is not allowed.",
                          callee_type.fn->fn_name ? callee_type.fn->fn_name : "lambda", fn->fn_name);
            ast_fndef_t *target = s->ast_value;
            for (int i = 0; args && i < args->length; ++i) {
                infer_asm_call_reg(m, ct_list_value(args, i), target->is_naked ? target->params : NULL, i);
            }
            for (int i = 0; i < inst->dsts->count; ++i) {
                infer_asm_call_reg(m, ((ast_asm_dst_t *) inst->dsts->take[i])->expr, target->naked_results, i);
            }
            if (target->is_naked) {
                infer_asm_naked_call(m, inst, target, args);
            }
            return;
        }
        case ASM_CONVERT:
        case ASM_BITCAST: {
            ast_expr_t *src = inst->srcs->take[0];
            infer_asm_operand(m, src, src->assert_type == AST_EXPR_ASM_MEM
                                              ? reduction_type(m, ((ast_asm_mem_t *) src->value)->type)
                                              : infer_asm_known_type(m, src));

            m->current_line = inst->line;
            m->current_column = inst->column;
            INFER_ASSERTF(dst_type.kind != TYPE_UNKNOWN, "cannot infer type of the result of %s", inst->inst->name);
            if (kind == ASM_BITCAST) {
                INFER_ASSERTF(type_sizeof(src->type) == type_sizeof(dst_type), "BITCAST needs operands of the same width");
            } else {
                char *mismatch = infer_asm_convert_mismatch(inst->inst->code, src->type, dst_type);
                INFER_ASSERTF(!mismatch, "%s converts %s, actual=%s to %s", inst->inst->name, mismatch,
                              type_format(src->type), type_format(dst_type));
            }

            infer_asm_dst(m, dst, dst_type);
            inst->type = dst_type;
            return;
        }
        case ASM_LEA: {
            ast_expr_t *src = inst->srcs->take[0];
            if (src->assert_type == AST_EXPR_ASM_MEM) {
                infer_asm_operand(m, src, type_kind_new(TYPE_UINT8));
            } else {
                SET_LINE_COLUMN(src);
                symbol_t *s = NULL;
                if (src->assert_type == AST_EXPR_IDENT) {
                    ast_ident *ident = src->value;
                    s = symbol_table_get(ident->literal);
                    INFER_ASSERTF(s->type != SYMBOL_VAR || !s->is_local,
                                  "variable '%s' has no address, ALLOCA makes room in memory", ident->display_literal);
                }
                INFER_ASSERTF(s && (s->type == SYMBOL_VAR || s->type == SYMBOL_FN),
                              "LEA expects [memory], a global variable or a fn");
                infer_right_expr(m, src, asm_unknown_type());
            }
            infer_asm_address_dst(m, inst, dst, dst_type, type_kind_new(TYPE_ANYPTR));
            return;
        }
        case ASM_ALLOCA: {
            m->current_line = inst->line;
            m->current_column = inst->column;
            inst->slot = reduction_type(m, inst->slot);
            INFER_ASSERTF(inst->slot.storage_size > 0, "ALLOCA needs a type with a size, actual=%s",
                          type_format(inst->slot));
            infer_asm_address_dst(m, inst, dst, dst_type, type_ptrof(inst->slot));

            // a slot of the frame is an aggregate
            if (inst->slot.storage_kind != STORAGE_KIND_IND) {
                type_array_t *one = NEW(type_array_t);
                one->element_type = inst->slot;
                one->length = 1;
                inst->slot = reduction_type(m, type_new(TYPE_ARR, one));
            }
            return;
        }
        default:
            break;
    }

    // one type for the whole line: the destination's, or the first one an operand brings
    type_t t = kind == ASM_SET ? asm_unknown_type() : dst_type;
    int count = kind == ASM_BRANCH ? 2 : inst->srcs->count;
    for (int i = 0; i < count && t.kind == TYPE_UNKNOWN; ++i) {
        t = infer_asm_known_type(m, inst->srcs->take[i]);
    }
    if (t.kind == TYPE_UNKNOWN) {
        t = infer_asm_default_type(m, inst);
    }

    m->current_line = inst->line;
    m->current_column = inst->column;
    if (inst->inst->is_float) {
        INFER_ASSERTF(is_float(t.kind), "%s expects float operands, actual=%s", inst->inst->name, type_format(t));
    }
    if (inst->inst->is_vector) {
        INFER_ASSERTF(is_vector(t.kind), "%s expects vector operands, actual=%s", inst->inst->name, type_format(t));
    }
    INFER_ASSERTF(!is_vector(t.kind) || BUILD_ARCH != ARCH_RISCV64, "%s is not supported on riscv64", type_format(t));
    INFER_ASSERTF(!is_vector(t.kind) || infer_asm_vector_supports(inst->inst, t.kind), "%s does not support %s",
                  inst->inst->name, type_format(t));

    // the integer instructions take integer operands, as the F instructions take float ones. A compare takes both, an
    // unsigned one only integers
    bool integer_kind = kind == ASM_BINARY || kind == ASM_UNARY || lir_unsigned_cmp(inst->inst->code);
    if (integer_kind && !inst->inst->is_float && !inst->inst->is_vector) {
        INFER_ASSERTF(!is_float(t.kind), "%s expects integer operands, actual=%s", inst->inst->name, type_format(t));
    }

    // true and false combine and flip, they have no sum and nothing to shift
    if ((kind == ASM_BINARY || kind == ASM_UNARY) && !lir_code_logical(inst->inst->code) &&
        inst->inst->code != LIR_OPCODE_NOT) {
        INFER_ASSERTF(t.kind != TYPE_BOOL, "%s expects integer operands, actual=bool", inst->inst->name);
    }

    // a vector is set to zero by the literal 0
    if (kind == ASM_MOV && is_vector(t.kind) && ((ast_expr_t *) inst->srcs->take[0])->assert_type == AST_EXPR_LITERAL) {
        ast_expr_t *src = inst->srcs->take[0];
        INFER_ASSERTF(atof(((ast_literal_t *) src->value)->value) == 0, "vector literal must be 0");
        src->type = t;
        infer_asm_dst(m, dst, t);
        inst->type = t;
        return;
    }

    for (int i = 0; i < count; ++i) {
        ast_expr_t *src = inst->srcs->take[i];

        // a shift count may have a type of its own
        lir_opcode_t code = inst->inst->code;
        if (i == 1 && (code == LIR_OPCODE_USHL || code == LIR_OPCODE_USHR || code == LIR_OPCODE_SSHR)) {
            type_t own = infer_asm_known_type(m, src);
            infer_asm_operand(m, src, own.kind == TYPE_UNKNOWN ? t : own);
            infer_shift_count(m, src, t);
            continue;
        }

        infer_asm_operand(m, src, t);
    }

    if (dst) {
        infer_asm_dst(m, dst, kind == ASM_SET ? type_kind_new(TYPE_BOOL) : t);
    }
    inst->type = t;
}

static bool infer_asm_is_imm(ast_expr_t *expr) {
    switch (expr->assert_type) {
        case AST_EXPR_LITERAL:
            return is_integer(((ast_literal_t *) expr->value)->kind);
        case AST_EXPR_AS:
            return ((ast_as_expr_t *) expr->value)->src.assert_type == AST_EXPR_LITERAL;
        default:
            return false;
    }
}

/**
 * Whether a value of type t in a register suits the constraint, also for a destination
 */
static bool infer_asm_reg_matches(char *constraint, type_t t) {
    if (strchr(constraint, '.')) {
        reg_t *hw = reg_find_fixed(constraint);
        if (!hw) {
            return false;
        }
        return (hw->flag & FLAG(LIR_FLAG_ALLOC_FLOAT)) ? is_float(t.kind) || is_vector(t.kind)
                                                       : infer_asm_int_like(t) || t.kind == TYPE_BOOL;
    }

    if (str_equal(constraint, "reg")) {
        return infer_asm_int_like(t) || t.kind == TYPE_BOOL;
    }
    if (str_equal(constraint, "reg32")) {
        return infer_asm_int_like(t) && type_sizeof(t) == 4;
    }
    if (str_equal(constraint, "reg64")) {
        return infer_asm_int_like(t) && type_sizeof(t) == 8;
    }
    if (str_equal(constraint, "freg")) {
        return is_float(t.kind);
    }
    if (str_equal(constraint, "freg32")) {
        return t.kind == TYPE_FLOAT32;
    }
    if (str_equal(constraint, "freg64")) {
        return is_float(t.kind) && type_sizeof(t) == 8;
    }
    if (str_equal(constraint, "vreg")) {
        return is_vector(t.kind);
    }
    return false;
}

static bool infer_asm_param_matches(ast_macro_param_t *param, ast_expr_t *expr, bool is_label) {
    char *constraint = param->constraint;
    if (str_equal(constraint, "label")) {
        return is_label;
    }
    if (is_label) {
        return false;
    }

    bool is_mem = expr->assert_type == AST_EXPR_ASM_MEM;
    if (str_equal(constraint, "mem")) {
        return is_mem;
    }

    bool is_imm = infer_asm_is_imm(expr);
    if (str_equal(constraint, "imm")) {
        return is_imm;
    }

    // a fixed register is loaded with the value, any other register is the operand itself
    if (is_mem || (is_imm && !strchr(constraint, '.'))) {
        return false;
    }
    if (!is_imm && expr->assert_type != AST_EXPR_IDENT && expr->assert_type != AST_EXPR_ASM_REG) {
        return false;
    }
    return infer_asm_reg_matches(constraint, expr->type);
}

// a destination without a type of its own gets the type of its constraint
static type_t infer_asm_constraint_type(char *constraint) {
    reg_t *hw = reg_find_fixed(constraint);
    if (hw) {
        return infer_asm_hw_type(hw);
    }
    if (str_equal(constraint, "reg32")) {
        return type_kind_new(TYPE_UINT32);
    }
    if (str_equal(constraint, "freg32")) {
        return type_kind_new(TYPE_FLOAT32);
    }
    if (str_equal(constraint, "freg") || str_equal(constraint, "freg64")) {
        return type_kind_new(TYPE_FLOAT64);
    }
    if (str_equal(constraint, "vreg")) {
        return type_kind_new(TYPE_U8X16);
    }
    return type_kind_new(TYPE_UINT64);
}

static bool infer_asm_arm_matches(ast_asm_inst_t *inst, ast_macro_arm_t *arm, slice_t *dst_types) {
    if (arm->params->count != inst->srcs->count) {
        return false;
    }

    for (int i = 0; i < arm->params->count; ++i) {
        if (!infer_asm_param_matches(arm->params->take[i], inst->srcs->take[i], inst->label_mask & (1u << i))) {
            return false;
        }
    }

    int dst_index = 0;
    for (int i = 0; i < arm->outputs->count; ++i) {
        ast_macro_param_t *output = arm->outputs->take[i];
        if (str_equal(output->ident, "_")) {
            continue;
        }
        if (dst_index >= inst->dsts->count) {
            return false;
        }

        ast_asm_dst_t *dst = inst->dsts->take[dst_index];
        type_t *t = dst_types->take[dst_index++];
        if (dst->expr->assert_type == AST_EXPR_ASM_MEM ||
            (t->kind != TYPE_UNKNOWN && !infer_asm_reg_matches(output->constraint, *t))) {
            return false;
        }
    }
    return dst_index == inst->dsts->count;
}

/**
 * The operands pick the arm of an inst: a register takes a variable or a register of its
 * kind and width, an imm a constant, a label a label of the body. The first arm that fits is taken
 */
static void infer_asm_macro(module_t *m, ast_asm_inst_t *inst) {
    ast_macrodef_t *def = inst->macro;
    for (int i = 0; i < inst->srcs->count; ++i) {
        if (inst->label_mask & (1u << i)) {
            continue;
        }

        ast_expr_t *src = inst->srcs->take[i];
        type_t t = infer_asm_known_type(m, src);
        if (src->assert_type == AST_EXPR_ASM_MEM) {
            t = type_kind_new(TYPE_UINT8);
        } else if (t.kind == TYPE_UNKNOWN && src->assert_type == AST_EXPR_ASM_REG) {
            t = type_kind_new(TYPE_UINT64);
        }
        infer_asm_operand(m, src, t);
    }

    slice_t *dst_types = slice_new();
    for (int i = 0; i < inst->dsts->count; ++i) {
        type_t *t = NEW(type_t);
        *t = infer_asm_dst_type(m, inst->dsts->take[i]);
        slice_push(dst_types, t);
    }

    m->current_line = inst->line;
    m->current_column = inst->column;
    for (int i = 0; i < def->arms->count && !inst->arm; ++i) {
        if (infer_asm_arm_matches(inst, def->arms->take[i], dst_types)) {
            inst->arm = def->arms->take[i];
        }
    }
    INFER_ASSERTF(inst->arm, "no branch of inst '%s' matches the arguments", def->ident);

    int dst_index = 0;
    for (int i = 0; i < inst->arm->outputs->count; ++i) {
        ast_macro_param_t *output = inst->arm->outputs->take[i];
        if (str_equal(output->ident, "_")) {
            continue;
        }

        type_t *t = dst_types->take[dst_index];
        infer_asm_dst(m, inst->dsts->take[dst_index++],
                      t->kind == TYPE_UNKNOWN ? infer_asm_constraint_type(output->constraint) : *t);
        infer_asm_one_register(m, *t);
    }
    for (int i = 0; i < inst->srcs->count; ++i) {
        infer_asm_one_register(m, ((ast_expr_t *) inst->srcs->take[i])->type);
    }
}

/**
 * `T REG =` gives a register its type for the rest of the body, once and before any other line names the register
 */
static void infer_asm_reg_decls(module_t *m, ast_fndef_t *fn, ast_asm_inst_t *inst) {
    for (int i = 0; i < inst->dsts->count; ++i) {
        ast_asm_dst_t *dst = inst->dsts->take[i];
        if (!dst->is_reg_decl) {
            continue;
        }

        SET_LINE_COLUMN(dst->expr);
        ast_asm_reg_t *reg = dst->expr->value;
        char *key = infer_asm_reg_key(reg);
        type_t t = reduction_type(m, dst->reg_type);
        infer_asm_var_type(m, dst->expr, t);

        type_t *declared = table_get(fn->asm_reg_types, key);
        if (declared) {
            INFER_ASSERTF(type_compare(*declared, t), "%s is declared with another type", reg->name);
            continue;
        }

        INFER_ASSERTF(!table_get(fn->asm_reg_mentions, key), "%s is declared after its first use", reg->name);
        type_t *stored = NEW(type_t);
        *stored = t;
        table_set(fn->asm_reg_types, key, stored);
    }
}

// a register in the signature of #naked asm has the type written with it, like `T REG =`
static void infer_naked_regs(module_t *m, ast_fndef_t *fn, list_t *decls) {
    for (int i = 0; i < decls->length; ++i) {
        ast_var_decl_t *decl = ct_list_value(decls, i);
        decl->type = reduction_type(m, decl->type);
        SET_LINE_COLUMN(decl->reg);
        infer_asm_var_type(m, decl->reg, decl->type);

        ast_asm_reg_t *reg = decl->reg->value;
        char *key = infer_asm_reg_key(reg);
        type_t *declared = table_get(fn->asm_reg_types, key);
        if (declared) {
            INFER_ASSERTF(type_compare(*declared, decl->type), "%s is declared with another type", reg->name);
        } else {
            type_t *stored = NEW(type_t);
            *stored = decl->type;
            table_set(fn->asm_reg_types, key, stored);
        }
        infer_asm_operand(m, decl->reg, decl->type);
    }
}

// an inst of the body may take a vector as wide as one in the signature, so this comes after the body
static void infer_naked_regs_fit(module_t *m, ast_fndef_t *fn, list_t *decls) {
    for (int i = 0; i < decls->length; ++i) {
        ast_var_decl_t *decl = ct_list_value(decls, i);
        SET_LINE_COLUMN(decl->reg);
        INFER_ASSERTF(reg_vector_parts(fn, decl->type.kind) == 1, "%s does not fit register '%s'",
                      type_format(decl->type), ((ast_asm_reg_t *) decl->reg->value)->name);
    }
}

static void infer_asm_body(module_t *m, ast_fndef_t *fn) {
    m->current_line = fn->line;
    m->current_column = fn->column;
    fn->asm_reg_types = table_new();
    fn->asm_reg_mentions = table_new();
    if (fn->is_naked) {
        infer_naked_regs(m, fn, fn->params);
        infer_naked_regs(m, fn, fn->naked_results);
    } else {
        for (int i = 0; i < fn->params->length; ++i) {
            ast_var_decl_t *param = ct_list_value(fn->params, i);
            param->type = reduction_type(m, param->type);
            INFER_ASSERTF(infer_asm_value_type(param->type), "asm param type '%s' is not supported",
                          type_format(param->type));
        }
        INFER_ASSERTF(fn->return_type.kind == TYPE_VOID || infer_asm_value_type(fn->return_type),
                      "asm return type '%s' is not supported", type_format(fn->return_type));
    }

    for (int i = 0; i < fn->body->count; ++i) {
        ast_stmt_t *stmt = fn->body->take[i];
        SET_LINE_COLUMN(stmt);

        if (stmt->assert_type == AST_STMT_ASM_LABEL) {
            continue;
        }

        if (stmt->assert_type == AST_STMT_ASM) {
            ast_asm_inst_t *inst = stmt->value;
            infer_asm_reg_decls(m, fn, inst);
            if (inst->macro) {
                infer_asm_macro(m, inst);
            } else {
                infer_asm_inst(m, fn, inst);
            }
            continue;
        }

        infer_stmt(m, stmt);
    }

    if (fn->is_naked) {
        infer_naked_regs_fit(m, fn, fn->params);
        infer_naked_regs_fit(m, fn, fn->naked_results);
    }
}

// Field order is the lexical capture order. Nested closures forward the same
// shared cell, so mutating a captured variable is visible to all its readers.
static void infer_captures(module_t *m, ast_fndef_t *fn) {
    if (fn->type.fn->env || (!fn->captures->length && !fn->is_async)) return;
    type_struct_t *env = NEW(type_struct_t);
    env->ident = fn->symbol_name;
    env->properties = ct_list_new(sizeof(struct_property_t));
    if (fn->is_async) {
        struct_property_t entry = {.name = "entry", .type = type_kind_new(TYPE_UINT64)};
        ct_list_push(env->properties, &entry);
    }
    int64_t offset = fn->is_async ? sizeof(n_fn_t) : 0;
    for (int i = 0; i < fn->captures->length; ++i) {
        ast_capture_t *capture = ct_list_value(fn->captures, i);
        ast_expr_t *source = capture->source;
        type_t type = infer_left_expr(m, source);
        if (source->assert_type == AST_EXPR_ENV_ACCESS) {
            ast_env_access_t *access = source->value;
            ast_capture_t *parent = ct_list_value(m->current_fn->captures, access->index);
            capture->shared = parent->shared;
        } else if (!m->is_x) {
            ast_ident *ident = source->value;
            ast_var_decl_t *var = symbol_table_get(ident->literal)->ast_value;
            if (var->written) {
                var->shared_capture = true;
                var->type.in_heap = true;
                capture->shared = true;
            }
        }
        if (capture->shared) type = type_refof(type);
        capture->offset = align_up(offset, type.align);
        offset = capture->offset + type.storage_size;
        struct_property_t field = {.name = itoa(i), .type = type, .align = type.align};
        ct_list_push(env->properties, &field);
    }
    fn->type.fn->env = env;
    fn->type = reduction_type(m, fn->type);
}

// m for the work on one fn, which has its own place in the source, type arguments and errors
static module_t *infer_view(module_t *m, linked_t *worklist) {
    module_t *view = COPY_NEW(module_t, m);
    view->errors = slice_new();
    view->infer_type_args_stack = stack_new();
    view->temp_worklist = worklist;
    view->current_fn = NULL;
    view->fake_stmt_expr = NULL;
    view->current_macro = NULL;
    return view;
}

static void infer_fn_body(ast_fndef_t *fn, linked_t *worklist) {
    module_t *m = infer_view(fn->module, worklist);
    if (fn->generics_args_table) {
        stack_push(m->infer_type_args_stack, fn->generics_args_table);
    }

    // a module may consist of several source parts, so error paths follow the file declaring this fn
    if (fn->rel_path) {
        m->rel_path = fn->rel_path;
    }

    assert(fn->type.kind == TYPE_FN && fn->type.status == REDUCTION_STATUS_DONE);
    m->current_fn = fn;
    m->current_line = fn->line;
    m->current_column = fn->column;

    // rewrite_formals ident
    for (int i = 0; i < fn->params->length; ++i) {
        ast_var_decl_t *var_decl = ct_list_value(fn->params, i);
        rewrite_var_decl(m, var_decl);
    }

    // body infer
    if (fn->body && fn->is_asm) {
        infer_asm_body(m, fn);
    } else if (fn->body) {
        infer_body(m, fn->body);
    }
}

// The specialized fns it needs go to worklist, or into the log
static void infer_fndef(ast_fndef_t *fn, linked_t *worklist) {
    if (!fn->infer.returns_fn) {
        if (!fn->body_inferred) {
            fn->body_inferred = true;
            infer_fn_body(fn, worklist);
        }
        return;
    }

    infer_lock();
    if (infer_was_left(fn->infer.body_by)) {
        // whoever needs the body has the error that is in it
        error_module = fn->infer.body_by->failed;
        error_longjmp(*error_catch);
    }
    if (!fn->body_inferred) {
        fn->body_inferred = true;
        fn->infer.body_by = infer_item;
        infer_log_t *log = infer_log;
        if (log) {
            infer_log = fn->infer.body_log = NEW(infer_log_t);
        }
        infer_fn_body(fn, worklist);
        infer_log = log;
        fn->infer.body_by = NULL;
    }
    infer_add_log(fn->infer.body_log);
    infer_unlock();
}

// The caller needs a factory's concrete return ABI before inferring its own locals.
static void infer_factory(module_t *caller, ast_fndef_t *fn) {
    if (fn->infer.returns_fn) {
        infer_fndef(fn, caller->temp_worklist);
    }
}

// The declaration of a fn of the source. What it adds to the program comes where it is needed first.
static void infer_declare(ast_fndef_t *fn, linked_t *worklist) {
    if (fn->type.status != REDUCTION_STATUS_DONE) {
        module_t *m = infer_view(fn->module, worklist);
        if (fn->rel_path) {
            m->rel_path = fn->rel_path;
        }
        m->current_line = fn->line;
        m->current_column = fn->column;

        infer_log_t *log = infer_log;
        if (log) {
            infer_log = fn->infer.decl_log = NEW(infer_log_t);
        }
        infer_fn_decl(m, fn, type_kind_new(TYPE_UNKNOWN));
        infer_log = log;
    }
    infer_add_log(fn->infer.decl_log);
}

typedef struct {
    module_t *module;
    module_t *view;
    ast_typedef_stmt_t *typedef_stmt;
    slice_t defaults; // reduction_late_t *
} infer_typedef_t;

static void infer_typedef(void *arg) {
    infer_typedef_t *work = arg;
    module_t *m = infer_view(work->module, NULL);

    // the default value of a field may call a fn or have a match, which look at the fn they are in
    ast_fndef_t *fn = ast_fndef_new(m, 0, 0);
    fn->fn_name = work->typedef_stmt->ident;
    fn->return_type = type_kind_new(TYPE_VOID);
    fn->type = type_new(TYPE_FN, NEW(type_fn_t));
    fn->type.fn->return_type = fn->return_type;
    m->current_fn = fn;

    reduction_t all = {0};
    reduction_shape(m, type_ident_new(work->typedef_stmt->ident, TYPE_IDENT_DEF), &all);
    work->view = m;
    work->defaults = all.defaults;
}

// A typedef with an error is left for the fns that name it, there may be none. What is given back has default values.
static slice_t *infer_typedefs(slice_t *modules) {
    slice_t *works = slice_new();
    for (int i = modules->count - 1; i >= 0; --i) {
        module_t *m = modules->take[i];
        for (int j = 0; j < m->ast_typedefs->count; ++j) {
            ast_typedef_stmt_t *typedef_stmt = m->ast_typedefs->take[j];
            // the typedefs inside of a fn belong to the fn
            if (typedef_stmt->params || typedef_stmt->type_expr.status == REDUCTION_STATUS_DONE ||
                symbol_table_get_noref(typedef_stmt->ident)->is_local) {
                continue;
            }
            infer_typedef_t *work = NEW(infer_typedef_t);
            work->module = m;
            work->typedef_stmt = typedef_stmt;
            infer_run(NEW(infer_item_t), infer_typedef, work);
            typedef_stmt->is_unreduced = typedef_stmt->type_expr.status != REDUCTION_STATUS_DONE;
            if (work->defaults.count > 0) {
                slice_push(works, work);
            }
        }
    }
    return works;
}

static void infer_typedef_defaults_work(void *arg) {
    infer_typedef_t *work = arg;
    for (int i = 0; i < work->defaults.count; ++i) {
        // the log of the typedef is in the program already when a declaration names it
        ((reduction_late_t *) work->defaults.take[i])->log = infer_log;
    }
    reduction_defaults(work->view, &work->defaults);
}

// The default values in the typedefs, after the global vars: one may name a var that has the type of its initializer.
static void infer_typedef_defaults(slice_t *works) {
    SLICE_FOR(works) {
        infer_typedef_t *work = SLICE_VALUE(works);
        infer_item_t *item = NEW(infer_item_t);
        infer_run(item, infer_typedef_defaults_work, work);
        infer_replay(&item->log, work->module->temp_worklist);
        if (item->failed) {
            dump_errors_exit(item->failed);
        }
    }
}

static void infer_declare_work(void *arg) {
    infer_declare(((infer_item_t *) arg)->fn, NULL);
}

static void infer_declare_run(void *ctx, int i) {
    infer_item_t *item = ((infer_item_t **) ctx)[i];
    infer_run(item, infer_declare_work, item);
}

/**
 * 对所有 global fn 的 param 和返回值进行还原，这样 call gen fn 时才能正确的匹配类型. 优先处理 builtin module
 */
static void infer_declarations(slice_t *modules) {
    slice_t *items = slice_new();
    for (int builtin = 1; builtin >= 0; --builtin) {
        for (int i = modules->count - 1; i >= 0; --i) {
            module_t *m = modules->take[i];
            if ((m->type == MODULE_TYPE_BUILTIN) != builtin) {
                continue;
            }

            for (int j = 0; j < m->ast_fndefs->count; ++j) {
                ast_fndef_t *fn = m->ast_fndefs->take[j];
                assert(!fn->is_local);
                if (fn->is_generics) {
                    continue;
                }
                infer_item_t *item = NEW(infer_item_t);
                item->fn = fn;
                slice_push(items, item);
            }
        }
    }

    infer_declaring = true;
    parallel_for(items->count, infer_declare_run, items->take);
    infer_declaring = false;

    SLICE_FOR(items) {
        infer_item_t *item = SLICE_VALUE(items);
        if (item->again) {
            infer_run(item, infer_declare_work, item);
        }
        infer_replay(&item->log, item->fn->module->temp_worklist);
        if (item->failed) {
            dump_errors_exit(item->failed);
        }
    }
}

static void infer_global_type(void *arg) {
    infer_item_t *item = arg;
    reduction_at(infer_view(item->module, NULL), &item->global_var->var_decl.type);
}

static void infer_item_work(void *arg) {
    infer_item_t *item = arg;
    if (item->global_var) {
        global_eval(infer_view(item->module, NULL), item->global_var);
        return;
    }

    ast_fndef_t *fn = item->fn;
    infer_fndef(fn, NULL);
    for (int i = 0; i < fn->local_children->count; ++i) {
        ast_fndef_t *child = fn->local_children->take[i];
        // Only the selected coroutine wrapper and its children are inferred at the creation site.
        if (child->type.status == REDUCTION_STATUS_DONE) {
            infer_fndef(child, NULL);
        }
    }
}

static void infer_item_run(void *ctx, int i) {
    infer_item_t *item = ((infer_item_t **) ctx)[i];
    infer_run(item, infer_item_work, item);
}

/**
 * The global vars of all modules, in the order of the program. The fns read their types only, so the initializers, large
 * tables among them, are worked out beside the fns. Those that give their var its type are done at once.
 */
static infer_item_t *infer_global_vars(slice_t *modules, slice_t *items) {
    int count = 0;
    SLICE_FOR(modules) {
        count += ((module_t *) SLICE_VALUE(modules))->global_vardef->count;
    }
    infer_item_t *globals = mallocz(sizeof(infer_item_t) * (count + 1));

    infer_item_t *item = globals;
    for (int i = modules->count - 1; i >= 0; --i) {
        module_t *m = modules->take[i];
        for (int j = 0; j < m->global_vardef->count; ++j, ++item) {
            item->module = m;
            item->global_var = m->global_vardef->take[j];
            // an error in the type comes up again with the initializer
            infer_run(item, infer_global_type, item);
            if (item->failed || item->global_var->var_decl.type.kind == TYPE_UNKNOWN) {
                item->failed = NULL;
                infer_run(item, infer_item_work, item);
            } else {
                slice_push(items, item);
            }
        }
    }
    return globals;
}

// the fns of a module that are in the program: those specialized for its declarations and the ones of the source
static linked_t *infer_worklist(module_t *m) {
    // - 跳过来自其他 module infer 产生的泛型特化函数(已经完成 infer，直接保留)
    slice_t *inferred = slice_new();
    for (int i = 0; i < m->ast_fndefs->count; ++i) {
        ast_fndef_t *fn = m->ast_fndefs->take[i];
        if (fn->is_generics) {
            continue;
        }

        if (fn->generics_args_hash) {
            slice_push(inferred, fn);
            continue;
        }

        // 已经进行了 pre infer 了
        assert(fn->type.kind == TYPE_FN);
        if (fn->infer.reached) {
            linked_push(m->temp_worklist, fn);
        }
    }
    m->ast_fndefs = inferred;
    return m->temp_worklist;
}

/**
 * Gives the program what the fns in the worklist of a module added, in the order one thread would have inferred them:
 * from front to back, a fn that is specialized on the way comes at the end. ast_fndefs of a module gets the fns in that
 * order too, those specialized from it by other modules included.
 */
static void infer_merge(linked_t *worklist) {
    while (worklist->count > 0) {
        ast_fndef_t *fn = linked_pop(worklist);
        infer_item_t *item = fn->infer.item;
        infer_replay(&item->log, worklist);
        if (item->failed) {
            dump_errors_exit(item->failed);
        }

        slice_push(fn->module->ast_fndefs, fn);
        for (int i = 0; i < fn->local_children->count; ++i) {
            ast_fndef_t *child = fn->local_children->take[i];
            if (child->type.status == REDUCTION_STATUS_DONE) {
                slice_push(fn->module->ast_fndefs, child);
            }
        }
    }
}

void infer_init() {
    infer_waiting = slice_new();
}

/**
 * 还原 typedef 和 fn 的声明, 对全局变量做编译期求值与内存布局初始化, 遍历所有 fndef 进行处理, 包含 global 和 local fn
 * module 基于广度 import 进入，倒叙遍历解决依赖问题
 *
 * The bodies are inferred from the roots on: main and the #linkid fns, which code outside of nax may call. What a body
 * names is next, see infer_reach. The body of a fn nothing names is not looked at, and the fn leaves ast_fndefs.
 */
void infer_modules(slice_t *modules) {
    slice_t *typedefs = infer_typedefs(modules);
    infer_declarations(modules);

    slice_t *items = slice_new();
    infer_item_t *globals = infer_global_vars(modules, items);
    infer_typedef_defaults(typedefs);

    SLICE_FOR(modules) {
        module_t *m = SLICE_VALUE(modules);
        for (int j = 0; j < m->ast_fndefs->count; ++j) {
            ast_fndef_t *fn = m->ast_fndefs->take[j];
            if (fn->linkid && fn->body && !fn->is_generics) {
                infer_reach(fn);
            }
        }
    }

    while (infer_waiting->count > 0 || items->count > 0) {
        SLICE_FOR(infer_waiting) {
            infer_item_t *item = NEW(infer_item_t);
            item->fn = SLICE_VALUE(infer_waiting);
            item->fn->infer.item = item;
            slice_push(items, item);
        }
        infer_waiting = slice_new();
        parallel_for(items->count, infer_item_run, items->take);
        items = slice_new();
    }

    for (int i = modules->count - 1; i >= 0; --i) {
        module_t *m = modules->take[i];
        linked_t *worklist = infer_worklist(m);
        for (int j = 0; j < m->global_vardef->count; ++j, ++globals) {
            infer_replay(&globals->log, worklist);
            if (globals->failed) {
                dump_errors_exit(globals->failed);
            }
        }
        infer_merge(worklist);
    }
}
