#include "eval.h"

#include <stdio.h>

#include "src/error.h"
#include "src/module.h"
#include "src/symbol/symbol.h"
#include "src/syntax/token.h"
#include "utils/autobuf.h"
#include "utils/helper.h"

// A macro tree-walking interpreter. It runs the compile-time code of a macro body, a small subset
// of nax: integers, bools, strings, arrays, code values made by quote, if/for/return, and the
// push/len methods. Values are checked as the code runs.

#define CT_MAX_STEPS 100000

#define CT_ASSERTF(cond, line, column, fmt, ...)                                                \
    if (!(cond)) {                                                                              \
        dump_errorf(ctx->m, CT_STAGE_ANALYZER, line, column, fmt, ##__VA_ARGS__);               \
    }

static ct_value_t *ct_eval_expr(ct_ctx_t *ctx, ast_expr_t *expr);

static void ct_eval_stmt(ct_ctx_t *ctx, ast_stmt_t *stmt);

ct_value_t *ct_value_new(ct_kind_t kind) {
    ct_value_t *value = NEW(ct_value_t);
    value->kind = kind;
    return value;
}

// int and uint are the 64 bit types
static type_kind ct_width_normal(type_kind width) {
    if (width == TYPE_INT) {
        return TYPE_INT64;
    }
    if (width == TYPE_UINT) {
        return TYPE_UINT64;
    }
    return width;
}

// the bits of a width, an untyped integer has 64
static int ct_bits(type_kind width) {
    return width ? (int) type_kind_sizeof(width) * 8 : 64;
}

static bool ct_is_signed(type_kind width) {
    return !width || is_signed(width);
}

// i cut to the bits of the width, sign extended for a signed width
static int64_t ct_wrap(int64_t i, type_kind width) {
    int bits = ct_bits(width);
    if (bits == 64) {
        return i;
    }

    uint64_t mask = (1ULL << bits) - 1;
    uint64_t u = (uint64_t) i & mask;
    if (ct_is_signed(width) && ((u >> (bits - 1)) & 1)) {
        u |= ~mask;
    }
    return (int64_t) u;
}

// the number a value stands for
static __int128 ct_math(ct_value_t *value) {
    if (value->width && !is_signed(value->width)) {
        return (__int128) (uint64_t) value->int_value;
    }
    return (__int128) value->int_value;
}

static bool ct_fits(__int128 n, type_kind width) {
    int bits = ct_bits(width);
    if (ct_is_signed(width)) {
        __int128 max = ((__int128) 1 << (bits - 1)) - 1;
        return n >= -max - 1 && n <= max;
    }
    __int128 max = ((__int128) 1 << bits) - 1;
    return n >= 0 && n <= max;
}

static ct_value_t *ct_bool(bool b) {
    ct_value_t *value = ct_value_new(CT_BOOL);
    value->int_value = b;
    return value;
}

ct_value_t *ct_int_of(int64_t i, type_kind width) {
    ct_value_t *value = ct_value_new(CT_INT);
    value->width = ct_width_normal(width);
    value->int_value = ct_wrap(i, value->width);
    return value;
}

static ct_value_t *ct_int(int64_t i) {
    return ct_int_of(i, 0);
}

static int64_t ct_must_int(ct_ctx_t *ctx, ct_value_t *value, ast_expr_t *expr) {
    CT_ASSERTF(value->kind == CT_INT, expr->line, expr->column, "expected an integer in macro code");
    return value->int_value;
}

static bool ct_must_bool(ct_ctx_t *ctx, ct_value_t *value, ast_expr_t *expr) {
    CT_ASSERTF(value->kind == CT_BOOL, expr->line, expr->column, "expected a bool in macro code");
    return value->int_value != 0;
}

static ct_value_t *ct_eval_literal(ct_ctx_t *ctx, ast_expr_t *expr) {
    ast_literal_t *literal = expr->value;

    if (literal->kind == TYPE_BOOL) {
        return ct_bool(str_equal(literal->value, "true"));
    }

    if (literal->kind == TYPE_STRING) {
        ct_value_t *value = ct_value_new(CT_STRING);
        value->str_value = literal->value;
        value->str_len = literal->len;
        return value;
    }

    CT_ASSERTF(is_integer(literal->kind), expr->line, expr->column, "literal '%s' is not supported in macro code",
               literal->value);
    return ct_int((int64_t) strtoull(literal->value, NULL, 10));
}

static ct_value_t *ct_eval_binary(ct_ctx_t *ctx, ast_expr_t *expr) {
    ast_binary_expr_t *binary = expr->value;

    if (binary->op == AST_OP_AND_AND || binary->op == AST_OP_OR_OR) {
        bool left = ct_must_bool(ctx, ct_eval_expr(ctx, &binary->left), &binary->left);
        if (binary->op == AST_OP_AND_AND && !left) {
            return ct_bool(false);
        }
        if (binary->op == AST_OP_OR_OR && left) {
            return ct_bool(true);
        }
        return ct_bool(ct_must_bool(ctx, ct_eval_expr(ctx, &binary->right), &binary->right));
    }

    ct_value_t *left = ct_eval_expr(ctx, &binary->left);
    ct_value_t *right = ct_eval_expr(ctx, &binary->right);

    if (left->kind == CT_STRING && right->kind == CT_STRING) {
        if (binary->op == AST_OP_ADD) {
            ct_value_t *value = ct_value_new(CT_STRING);
            value->str_len = left->str_len + right->str_len;
            value->str_value = mallocz(value->str_len + 1);
            memcpy(value->str_value, left->str_value, left->str_len);
            memcpy(value->str_value + left->str_len, right->str_value, right->str_len);
            return value;
        }

        if (binary->op == AST_OP_EE || binary->op == AST_OP_NE) {
            bool equal = left->str_len == right->str_len && memcmp(left->str_value, right->str_value, left->str_len) == 0;
            return ct_bool(binary->op == AST_OP_EE ? equal : !equal);
        }
    }

    if (left->kind == CT_BOOL && right->kind == CT_BOOL && (binary->op == AST_OP_EE || binary->op == AST_OP_NE)) {
        bool equal = left->int_value == right->int_value;
        return ct_bool(binary->op == AST_OP_EE ? equal : !equal);
    }

    ct_must_int(ctx, left, &binary->left);
    ct_must_int(ctx, right, &binary->right);

    // a shift keeps the width of its value, the count may have any
    if (binary->op == AST_OP_LSHIFT || binary->op == AST_OP_RSHIFT) {
        int bits = ct_bits(left->width);
        __int128 count = ct_math(right);
        CT_ASSERTF(count >= 0 && count < bits, expr->line, expr->column, "shift count %ld out of range in macro code",
                   (int64_t) count);

        // the bits shifted out on the left are dropped
        if (binary->op == AST_OP_LSHIFT) {
            return ct_int_of((int64_t) ((uint64_t) left->int_value << (int) count), left->width);
        }
        if (ct_is_signed(left->width)) {
            return ct_int_of(left->int_value >> (int) count, left->width);
        }
        return ct_int_of((int64_t) ((uint64_t) left->int_value >> (int) count), left->width);
    }

    // an untyped integer takes the width of the other side, two widths must be the same
    type_kind width = left->width ? left->width : right->width;
    CT_ASSERTF(!left->width || !right->width || left->width == right->width, expr->line, expr->column,
               "type inconsistency in macro code, expect=%s, actual=%s", type_kind_str[left->width],
               type_kind_str[right->width]);
    ct_value_t *untyped = left->width ? right : left;
    CT_ASSERTF(!width || untyped->width || ct_fits(ct_math(untyped), width), expr->line, expr->column,
               "literal %ld out of range for type '%s' in macro code", untyped->int_value, type_kind_str[width]);

    __int128 a = ct_math(left);
    __int128 b = ct_math(right);
    if (!left->width) {
        a = ct_is_signed(width) ? (__int128) left->int_value : (__int128) (uint64_t) left->int_value;
    }
    if (!right->width) {
        b = ct_is_signed(width) ? (__int128) right->int_value : (__int128) (uint64_t) right->int_value;
    }

    // a result that does not fit the width is an error, as in Rust's compile-time evaluation
    __int128 result;
    switch (binary->op) {
        case AST_OP_ADD:
            result = a + b;
            break;
        case AST_OP_SUB:
            result = a - b;
            break;
        case AST_OP_MUL:
            result = a * b;
            break;
        case AST_OP_DIV:
            CT_ASSERTF(b != 0, expr->line, expr->column, "division by zero in macro code");
            result = a / b;
            break;
        case AST_OP_REM:
            CT_ASSERTF(b != 0, expr->line, expr->column, "division by zero in macro code");
            result = a % b;
            break;
        case AST_OP_AND:
            return ct_int_of(left->int_value & right->int_value, width);
        case AST_OP_OR:
            return ct_int_of(left->int_value | right->int_value, width);
        case AST_OP_XOR:
            return ct_int_of(left->int_value ^ right->int_value, width);
        case AST_OP_LT:
            return ct_bool(a < b);
        case AST_OP_LE:
            return ct_bool(a <= b);
        case AST_OP_GT:
            return ct_bool(a > b);
        case AST_OP_GE:
            return ct_bool(a >= b);
        case AST_OP_EE:
            return ct_bool(a == b);
        case AST_OP_NE:
            return ct_bool(a != b);
        default:
            CT_ASSERTF(false, expr->line, expr->column, "operator '%s' is not supported in macro code",
                       ast_expr_op_str[binary->op]);
            return NULL;
    }

    CT_ASSERTF(ct_fits(result, width), expr->line, expr->column, "integer overflow in macro code");
    return ct_int_of((int64_t) (uint64_t) result, width);
}

static ct_value_t *ct_eval_unary(ct_ctx_t *ctx, ast_expr_t *expr) {
    ast_unary_expr_t *unary = expr->value;
    ct_value_t *operand = ct_eval_expr(ctx, &unary->operand);

    switch (unary->op) {
        case AST_OP_NOT:
            return ct_bool(!ct_must_bool(ctx, operand, &unary->operand));
        case AST_OP_NEG: {
            ct_must_int(ctx, operand, &unary->operand);
            __int128 n = -ct_math(operand);
            CT_ASSERTF(ct_fits(n, operand->width), expr->line, expr->column, "integer overflow in macro code");
            return ct_int_of((int64_t) (uint64_t) n, operand->width);
        }
        case AST_OP_BNOT:
            // only the bits of the width flip
            ct_must_int(ctx, operand, &unary->operand);
            return ct_int_of(~operand->int_value, operand->width);
        default:
            CT_ASSERTF(false, expr->line, expr->column, "operator '%s' is not supported in macro code",
                       ast_expr_op_str[unary->op]);
    }

    return NULL;
}

/**
 * A value stored in a variable, a parameter or a return of type t: an untyped integer takes the width when
 * it fits, two different widths do not mix. The items of an array of integers take the type of its elements,
 * and so does what is pushed to it later. An array of a fixed length is filled up with zeros
 */
static ct_value_t *ct_convert(ct_ctx_t *ctx, ct_value_t *value, type_t t, int line, int column) {
    if (value->kind == CT_ARRAY && (t.kind == TYPE_VEC || t.kind == TYPE_ARR)) {
        type_t element = t.kind == TYPE_VEC ? t.vec->element_type : t.array->element_type;
        if (!is_integer(element.kind)) {
            return value;
        }
        value->element = element.kind;
        for (int i = 0; i < value->items->count; ++i) {
            value->items->take[i] = ct_convert(ctx, value->items->take[i], element, line, column);
        }
        if (t.kind == TYPE_ARR) {
            ast_expr_t *length_expr = t.array->length_expr;
            int64_t length = ct_must_int(ctx, ct_eval_expr(ctx, length_expr), length_expr);
            CT_ASSERTF(value->items->count <= length, line, column,
                       "array literal length overflow, expect=%" PRId64 ", actual=%d", length, value->items->count);
            while (value->items->count < length) {
                slice_push(value->items, ct_int_of(0, element.kind));
            }
        }
        return value;
    }

    if (value->kind != CT_INT || !is_integer(t.kind)) {
        return value;
    }

    type_kind width = ct_width_normal(t.kind);
    if (value->width) {
        CT_ASSERTF(value->width == width, line, column, "type inconsistency in macro code, expect=%s, actual=%s",
                   type_kind_str[width], type_kind_str[value->width]);
        return value;
    }

    CT_ASSERTF(ct_fits(ct_math(value), width), line, column, "literal %ld out of range for type '%s' in macro code",
               value->int_value, type_kind_str[width]);
    return ct_int_of(value->int_value, width);
}

static ct_value_t *ct_convert_item(ct_ctx_t *ctx, ct_value_t *array, ct_value_t *value, int line, int column) {
    return array->element ? ct_convert(ctx, value, type_kind_new(array->element), line, column) : value;
}

/**
 * x as T keeps the low bits of x in the width of T, as in Rust
 */
static ct_value_t *ct_eval_as(ct_ctx_t *ctx, ast_expr_t *expr) {
    ast_as_expr_t *as = expr->value;
    ct_value_t *value = ct_eval_expr(ctx, &as->src);
    CT_ASSERTF(is_integer(as->target_type.kind) && value->kind == CT_INT, expr->line, expr->column,
               "'as' converts between integers in macro code");
    return ct_int_of((int64_t) (uint64_t) ct_math(value), as->target_type.kind);
}

// The innermost block that declares ident, as in nax an inner declaration hides an outer one
static table_t *ct_scope_of(ct_ctx_t *ctx, char *ident) {
    for (int i = ctx->scopes->count - 1; i >= 0; --i) {
        table_t *scope = ctx->scopes->take[i];
        if (table_exist(scope, ident)) {
            return scope;
        }
    }
    return NULL;
}

static void ct_define(ct_ctx_t *ctx, char *ident, ct_value_t *value) {
    table_set(ctx->scopes->take[ctx->scopes->count - 1], ident, value);
}

/**
 * The value of a global const, NULL when module.ident is none. Its initializer is a literal once the analyzer ran, as
 * for an inst; a macro is expanded before that and evaluates it here, in the file that declares the const
 */
static ct_value_t *ct_const(ct_ctx_t *ctx, char *module_ident, char *ident, int line, int column) {
    symbol_t *s = symbol_table_get_noref(ident_with_prefix(module_ident, ident));
    if (!s || s->type != SYMBOL_CONST) {
        return NULL;
    }
    CT_ASSERTF(s->is_pub || s->owner == ctx->source->module, line, column, "'%s' is not pub", ident);

    ast_constdef_stmt_t *constdef = s->ast_value;
    if (constdef->right->assert_type == AST_EXPR_LITERAL) {
        return ct_eval_expr(ctx, constdef->right);
    }

    CT_ASSERTF(!constdef->processing, line, column, "const initialization cycle");
    constdef->processing = true;
    slice_t *scopes = ctx->scopes;
    source_file_t *source = ctx->source;
    char *rel_path = ctx->m->rel_path;
    ctx->scopes = slice_new();
    ctx->source = constdef->source;
    ctx->m->rel_path = constdef->source->rel_path;

    ct_value_t *value = ct_eval_expr(ctx, constdef->right);

    ctx->m->rel_path = rel_path;
    ctx->source = source;
    ctx->scopes = scopes;
    constdef->processing = false;
    return value;
}

// a variable of the macro code, else a const the file names without a module
static ct_value_t *ct_lookup(ct_ctx_t *ctx, char *ident, int line, int column) {
    table_t *scope = ct_scope_of(ctx, ident);
    if (scope) {
        return table_get(scope, ident);
    }

    ct_value_t *value = ct_const(ctx, ctx->source->module->ident, ident, line, column);
    ast_import_select_t *selected = table_get(ctx->source->selective_import_table, ident);
    if (!value && selected) {
        value = ct_const(ctx, selected->module_ident, selected->original_ident, line, column);
    }
    CT_ASSERTF(value, line, column, "'%s' is not defined in macro code", ident);
    return value;
}

static ct_value_t *ct_eval_select(ct_ctx_t *ctx, ast_expr_t *expr) {
    ast_expr_select_t *select = expr->value;

    // util.K, a const of an imported module
    if (select->left.assert_type == AST_EXPR_IDENT) {
        char *alias = ((ast_ident *) select->left.value)->literal;
        ast_import_t *import = ct_scope_of(ctx, alias) ? NULL : table_get(ctx->source->import_table, alias);
        if (import) {
            char *module_ident = import->module_key ? import->module_key : import->module_ident;
            ct_value_t *value = ct_const(ctx, module_ident, select->key, expr->line, expr->column);
            CT_ASSERTF(value, expr->line, expr->column, "'%s.%s' is not a const", alias, select->key);
            return value;
        }
    }
    ct_value_t *left = ct_eval_expr(ctx, &select->left);

    // the read-only properties of an inst operand, such as rd.id
    if (left->kind == CT_OBJECT) {
        ct_value_t *prop = table_get(left->props, select->key);
        CT_ASSERTF(prop, expr->line, expr->column, "operand has no property '%s'", select->key);
        return prop;
    }

    // an item argument that is a function has .name, .signature and .body
    if (left->kind == CT_SYNTAX && left->props) {
        ct_value_t *prop = table_get(left->props, select->key);
        CT_ASSERTF(prop, expr->line, expr->column, "item argument has no property '%s'", select->key);
        return prop;
    }

    if (str_equal(select->key, "val") || str_equal(select->key, "uval")) {
        CT_ASSERTF(left->kind == CT_SYNTAX && left->has_val, expr->line, expr->column,
                   "'.%s' needs an integer literal argument", select->key);
        return ct_int_of(left->val, str_equal(select->key, "val") ? TYPE_INT64 : TYPE_UINT64);
    }

    CT_ASSERTF(false, expr->line, expr->column, "property '%s' is not supported in macro code", select->key);
    return NULL;
}

static ct_value_t *ct_eval_access(ct_ctx_t *ctx, ast_expr_t *expr) {
    ast_access_t *access = expr->value;
    ct_value_t *left = ct_eval_expr(ctx, &access->left);
    CT_ASSERTF(left->kind == CT_ARRAY, expr->line, expr->column, "only arrays can be indexed in macro code");

    int64_t index = ct_must_int(ctx, ct_eval_expr(ctx, &access->key), &access->key);
    CT_ASSERTF(index >= 0 && index < left->items->count, expr->line, expr->column,
               "index %ld out of range [0, %d) in macro code", index, left->items->count);
    return left->items->take[index];
}

// The characters a token takes in the source. Its column is where it ends; a string token keeps
// its content without the quotes, a @name or #name token without the leading sign.
static int ct_token_source_len(token_t *t) {
    if (t->type == TOKEN_LITERAL_STRING) {
        return t->length + 2;
    }
    if (t->type == TOKEN_FILE_LABEL) {
        return t->length + 2;
    }
    if (t->type == TOKEN_MACRO_IDENT || t->type == TOKEN_LABEL) {
        return t->length + 1;
    }
    return t->length;
}

static void ct_text_append(autobuf_t *buf, char *text, int len) {
    autobuf_push(buf, (uint8_t *) text, len);
}

/**
 * The source text of a piece of code, the way @stringify gives it. Tokens that touch in the
 * source touch in the text, any other gap is one space, and a statement end reads `; `.
 */
static ct_value_t *ct_stringify(slice_t *tokens) {
    autobuf_t *buf = autobuf_new(64);
    token_t *prev = NULL;

    for (int i = 0; i < tokens->count; ++i) {
        token_t *t = tokens->take[i];

        // a statement end at the edges says nothing
        if (t->type == TOKEN_STMT_EOF && (i == 0 || i == tokens->count - 1)) {
            continue;
        }

        if (prev) {
            bool same_line = prev->line == t->line;
            bool touching = same_line && t->column - ct_token_source_len(t) <= prev->column;
            if (!touching && prev->type != TOKEN_STMT_EOF) {
                ct_text_append(buf, " ", 1);
            }
        }

        if (t->type == TOKEN_STMT_EOF) {
            ct_text_append(buf, "; ", 2);
        } else if (t->type == TOKEN_LITERAL_STRING) {
            ct_text_append(buf, "'", 1);
            for (int j = 0; j < t->length; ++j) {
                char c = t->literal[j];
                if (c == '\'' || c == '\\') {
                    ct_text_append(buf, "\\", 1);
                    ct_text_append(buf, &c, 1);
                } else if (c == '\n') {
                    ct_text_append(buf, "\\n", 2);
                } else if (c == '\t') {
                    ct_text_append(buf, "\\t", 2);
                } else {
                    ct_text_append(buf, &c, 1);
                }
            }
            ct_text_append(buf, "'", 1);
        } else if (t->type == TOKEN_MACRO_IDENT) {
            ct_text_append(buf, "@", 1);
            ct_text_append(buf, t->literal, t->length);
        } else {
            ct_text_append(buf, t->literal, strlen(t->literal));
        }

        prev = t;
    }

    ct_value_t *value = ct_value_new(CT_STRING);
    value->str_len = buf->len;
    value->str_value = mallocz(buf->len + 1);
    memcpy(value->str_value, buf->data, buf->len);
    return value;
}

/**
 * A const fn runs in a scope of its own, its arguments and results take the declared types
 */
static ct_value_t *ct_call_const_fn(ct_ctx_t *ctx, ast_fndef_t *fn, ast_call_t *call, ast_expr_t *expr) {
    int arg_count = call->args ? call->args->length : 0;
    CT_ASSERTF(arg_count == fn->params->length, expr->line, expr->column, "const fn '%s' takes %ld arguments",
               fn->fn_name, fn->params->length);

    table_t *scope = table_new();
    for (int i = 0; i < arg_count; ++i) {
        ast_var_decl_t *param = ct_list_value(fn->params, i);
        ast_expr_t *arg = ct_list_value(call->args, i);
        table_set(scope, param->ident, ct_convert(ctx, ct_eval_expr(ctx, arg), param->type, arg->line, arg->column));
    }

    slice_t *scopes = ctx->scopes;
    ct_value_t *ret = ctx->ret;
    bool returned = ctx->returned;
    ctx->scopes = slice_new();
    slice_push(ctx->scopes, scope);
    ctx->ret = NULL;
    ctx->returned = false;

    ct_value_t *result = ct_eval_body(ctx, fn->body);

    ctx->scopes = scopes;
    ctx->ret = ret;
    ctx->returned = returned;
    CT_ASSERTF(result, expr->line, expr->column, "const fn '%s' returns no value", fn->fn_name);

    if (fn->return_type.kind == TYPE_TUPLE) {
        list_t *types = fn->return_type.tuple->elements;
        CT_ASSERTF(result->kind == CT_ARRAY && result->items->count == types->length, expr->line, expr->column,
                   "const fn '%s' must return a tuple of %ld values", fn->fn_name, types->length);
        for (int i = 0; i < types->length; ++i) {
            result->items->take[i] = ct_convert(ctx, result->items->take[i], *(type_t *) ct_list_value(types, i),
                                                expr->line, expr->column);
        }
        return result;
    }
    return ct_convert(ctx, result, fn->return_type, expr->line, expr->column);
}

static ct_value_t *ct_arg_int(ct_ctx_t *ctx, ast_call_t *call, int i) {
    ast_expr_t *arg = ct_list_value(call->args, i);
    ct_value_t *value = ct_eval_expr(ctx, arg);
    ct_must_int(ctx, value, arg);
    return value;
}

/**
 * @popcnt, @clz, @ctz, @bits, @rotr, @fits_signed and @fits_unsigned work on the bits of a value's width,
 * NULL for another name
 */
static ct_value_t *ct_eval_bit_builtin(ct_ctx_t *ctx, ast_expr_t *expr, char *name, ast_call_t *call) {
    int arg_count = call->args ? call->args->length : 0;

    if (str_equal(name, "@popcnt") || str_equal(name, "@clz") || str_equal(name, "@ctz")) {
        CT_ASSERTF(arg_count == 1, expr->line, expr->column, "%s takes one argument", name);
        ct_value_t *v = ct_arg_int(ctx, call, 0);
        CT_ASSERTF(v->width, expr->line, expr->column, "%s expects a fixed-width integer in macro code", name);
        int bits = ct_bits(v->width);
        uint64_t u = bits == 64 ? (uint64_t) v->int_value : (uint64_t) v->int_value & ((1ULL << bits) - 1);

        int64_t result;
        if (str_equal(name, "@popcnt")) {
            result = __builtin_popcountll(u);
        } else if (str_equal(name, "@clz")) {
            result = u == 0 ? bits : __builtin_clzll(u) - (64 - bits);
        } else {
            result = u == 0 ? bits : __builtin_ctzll(u);
        }
        return ct_int_of(result, TYPE_UINT32);
    }

    if (str_equal(name, "@bits")) {
        CT_ASSERTF(arg_count == 3, expr->line, expr->column, "@bits takes a value, a high bit and a low bit");
        ct_value_t *v = ct_arg_int(ctx, call, 0);
        int64_t hi = ct_arg_int(ctx, call, 1)->int_value;
        int64_t lo = ct_arg_int(ctx, call, 2)->int_value;
        CT_ASSERTF(lo >= 0 && lo <= hi && hi < ct_bits(v->width), expr->line, expr->column,
                   "@bits(%ld, %ld) out of range in macro code", hi, lo);

        int width = (int) (hi - lo + 1);
        uint64_t mask = width == 64 ? ~0ULL : (1ULL << width) - 1;
        return ct_int_of((int64_t) (((uint64_t) v->int_value >> lo) & mask), v->width);
    }

    if (str_equal(name, "@rotr")) {
        CT_ASSERTF(arg_count == 3, expr->line, expr->column, "@rotr takes a value, a count and a width");
        ct_value_t *v = ct_arg_int(ctx, call, 0);
        int64_t n = ct_arg_int(ctx, call, 1)->int_value;
        int64_t w = ct_arg_int(ctx, call, 2)->int_value;
        CT_ASSERTF(w > 0 && w <= ct_bits(v->width) && n >= 0, expr->line, expr->column,
                   "@rotr width %ld out of range in macro code", w);

        uint64_t mask = w == 64 ? ~0ULL : (1ULL << w) - 1;
        uint64_t x = (uint64_t) v->int_value & mask;
        n %= w;
        uint64_t result = n == 0 ? x : ((x >> n) | (x << (w - n))) & mask;
        return ct_int_of((int64_t) result, v->width);
    }

    if (str_equal(name, "@fits_signed") || str_equal(name, "@fits_unsigned")) {
        CT_ASSERTF(arg_count == 2, expr->line, expr->column, "%s takes a value and a bit count", name);
        __int128 v = ct_math(ct_arg_int(ctx, call, 0));
        int64_t n = ct_arg_int(ctx, call, 1)->int_value;
        CT_ASSERTF(n > 0 && n <= 64, expr->line, expr->column, "%s bit count %ld out of range", name, n);

        if (str_equal(name, "@fits_signed")) {
            __int128 max = ((__int128) 1 << (n - 1)) - 1;
            return ct_bool(v >= -max - 1 && v <= max);
        }
        return ct_bool(v >= 0 && v <= ((__int128) 1 << n) - 1);
    }

    return NULL;
}

static ct_value_t *ct_eval_call(ct_ctx_t *ctx, ast_expr_t *expr) {
    ast_call_t *call = expr->value;
    int arg_count = call->args ? call->args->length : 0;

    // compile-time builtins such as @assert
    if (call->left.assert_type == AST_EXPR_IDENT) {
        ast_ident *ident = call->left.value;
        if (str_equal(ident->literal, "@stringify")) {
            CT_ASSERTF(arg_count == 1, expr->line, expr->column, "@stringify takes one argument");
            ast_expr_t *arg_expr = ct_list_value(call->args, 0);
            ct_value_t *code = ct_eval_expr(ctx, arg_expr);
            CT_ASSERTF(code->kind == CT_SYNTAX, arg_expr->line, arg_expr->column,
                       "@stringify takes code, such as a macro parameter");
            return ct_stringify(code->tokens);
        }

        if (str_equal(ident->literal, "@assert")) {
            CT_ASSERTF(arg_count == 2, expr->line, expr->column, "@assert takes a condition and a message");
            ast_expr_t *cond_expr = ct_list_value(call->args, 0);
            ast_expr_t *msg_expr = ct_list_value(call->args, 1);
            bool cond = ct_must_bool(ctx, ct_eval_expr(ctx, cond_expr), cond_expr);
            ct_value_t *msg = ct_eval_expr(ctx, msg_expr);
            CT_ASSERTF(msg->kind == CT_STRING, msg_expr->line, msg_expr->column, "@assert message must be a string");
            if (!cond) {
                ctx->m->rel_path = ctx->call_rel_path;
                dump_errorf(ctx->m, CT_STAGE_ANALYZER, ctx->call_line, ctx->call_column, "%s", msg->str_value);
            }
            return ct_value_new(CT_VOID);
        }

        ct_value_t *bit_result = ct_eval_bit_builtin(ctx, expr, ident->literal, call);
        if (bit_result) {
            return bit_result;
        }

        ast_fndef_t *const_fn = table_get(ctx->source->module->const_fn_table, ident->literal);
        if (const_fn) {
            return ct_call_const_fn(ctx, const_fn, call, expr);
        }

        CT_ASSERTF(false, expr->line, expr->column, "'%s' cannot be called in macro code", ident->literal);
    }

    // methods: lines.push(code), xs.len()
    CT_ASSERTF(call->left.assert_type == AST_EXPR_SELECT, expr->line, expr->column,
               "only push/len and compile-time builtins can be called in macro code");
    ast_expr_select_t *select = call->left.value;
    ct_value_t *target = ct_eval_expr(ctx, &select->left);

    if (str_equal(select->key, "push")) {
        CT_ASSERTF(target->kind == CT_ARRAY && arg_count == 1, expr->line, expr->column,
                   "push takes one value and only works on arrays in macro code");
        ast_expr_t *arg = ct_list_value(call->args, 0);
        slice_push(target->items, ct_convert_item(ctx, target, ct_eval_expr(ctx, arg), arg->line, arg->column));
        return ct_value_new(CT_VOID);
    }

    if (str_equal(select->key, "len")) {
        CT_ASSERTF(arg_count == 0, expr->line, expr->column, "len takes no argument");
        if (target->kind == CT_ARRAY) {
            return ct_int(target->items->count);
        }
        if (target->kind == CT_STRING) {
            return ct_int(target->str_len);
        }
        CT_ASSERTF(false, expr->line, expr->column, "len only works on arrays and strings in macro code");
    }

    CT_ASSERTF(false, expr->line, expr->column, "method '%s' is not supported in macro code", select->key);
    return NULL;
}

static ct_value_t *ct_eval_vec_new(ct_ctx_t *ctx, ast_expr_t *expr) {
    ast_vec_new_t *vec_new = expr->value;
    ct_value_t *value = ct_value_new(CT_ARRAY);
    value->items = slice_new();
    if (!vec_new->elements) {
        return value;
    }

    for (int i = 0; i < vec_new->elements->length; ++i) {
        slice_push(value->items, ct_eval_expr(ctx, ct_list_value(vec_new->elements, i)));
    }
    return value;
}

static ct_value_t *ct_eval_expr(ct_ctx_t *ctx, ast_expr_t *expr) {
    switch (expr->assert_type) {
        case AST_EXPR_LITERAL:
            return ct_eval_literal(ctx, expr);
        case AST_EXPR_IDENT: {
            ast_ident *ident = expr->value;
            return ct_lookup(ctx, ident->literal, expr->line, expr->column);
        }
        case AST_EXPR_BINARY:
            return ct_eval_binary(ctx, expr);
        case AST_EXPR_UNARY:
            return ct_eval_unary(ctx, expr);
        case AST_EXPR_TERNARY: {
            ast_ternary_expr_t *ternary = expr->value;
            bool cond = ct_must_bool(ctx, ct_eval_expr(ctx, &ternary->condition), &ternary->condition);
            return ct_eval_expr(ctx, cond ? &ternary->consequent : &ternary->alternate);
        }
        case AST_EXPR_SELECT:
            return ct_eval_select(ctx, expr);
        case AST_EXPR_ACCESS:
            return ct_eval_access(ctx, expr);
        case AST_CALL:
            return ct_eval_call(ctx, expr);
        case AST_EXPR_VEC_NEW:
            return ct_eval_vec_new(ctx, expr);
        case AST_EXPR_QUOTE:
            return ct_eval_quote(ctx, expr->value);
        case AST_EXPR_AS:
            return ct_eval_as(ctx, expr);
        case AST_EXPR_TUPLE_NEW: {
            // a tuple is an array of values
            ast_tuple_new_t *tuple = expr->value;
            ct_value_t *value = ct_value_new(CT_ARRAY);
            value->items = slice_new();
            for (int i = 0; i < tuple->elements->length; ++i) {
                slice_push(value->items, ct_eval_expr(ctx, ct_list_value(tuple->elements, i)));
            }
            return value;
        }
        default:
            CT_ASSERTF(false, expr->line, expr->column, "expression is not supported in macro code");
    }

    return NULL;
}

static void ct_assign(ct_ctx_t *ctx, ast_expr_t *left, ct_value_t *value) {
    if (left->assert_type == AST_EXPR_IDENT) {
        ast_ident *ident = left->value;
        ct_value_t *old = ct_lookup(ctx, ident->literal, left->line, left->column);
        table_t *scope = ct_scope_of(ctx, ident->literal);
        CT_ASSERTF(scope, left->line, left->column, "const '%s' cannot be assigned", ident->literal);
        if (old->kind == CT_INT && old->width) {
            value = ct_convert(ctx, value, type_kind_new(old->width), left->line, left->column);
        }
        table_set(scope, ident->literal, value);
        return;
    }

    if (left->assert_type == AST_EXPR_ACCESS) {
        ast_access_t *access = left->value;
        ct_value_t *array = ct_eval_expr(ctx, &access->left);
        CT_ASSERTF(array->kind == CT_ARRAY, left->line, left->column, "only arrays can be indexed in macro code");
        int64_t index = ct_must_int(ctx, ct_eval_expr(ctx, &access->key), &access->key);
        CT_ASSERTF(index >= 0 && index < array->items->count, left->line, left->column,
                   "index %ld out of range [0, %d) in macro code", index, array->items->count);
        array->items->take[index] = ct_convert_item(ctx, array, value, left->line, left->column);
        return;
    }

    CT_ASSERTF(false, left->line, left->column, "only variables and array elements can be assigned in macro code");
}

static bool ct_loop_should_stop(ct_ctx_t *ctx) {
    if (ctx->continuing) {
        ctx->continuing = false;
    }
    if (ctx->breaking) {
        ctx->breaking = false;
        return true;
    }
    return ctx->returned;
}

// every turn of a loop is a step, so a loop with an empty body cannot run forever
static void ct_loop_step(ct_ctx_t *ctx, ast_stmt_t *stmt) {
    ctx->steps++;
    CT_ASSERTF(ctx->steps <= CT_MAX_STEPS, stmt->line, stmt->column, "macro code runs more than %d steps",
               CT_MAX_STEPS);
}

static void ct_scope_push(ct_ctx_t *ctx) {
    slice_push(ctx->scopes, table_new());
}

static void ct_scope_pop(ct_ctx_t *ctx) {
    ctx->scopes->count--;
}

// a nested block, what it declares ends with it
static void ct_eval_block(ct_ctx_t *ctx, slice_t *body) {
    ct_scope_push(ctx);
    ct_eval_body(ctx, body);
    ct_scope_pop(ctx);
}

static void ct_eval_for_iterator(ct_ctx_t *ctx, ast_stmt_t *stmt) {
    ast_for_iterator_stmt_t *for_stmt = stmt->value;

    // for i in start..end
    if (for_stmt->is_range) {
        int64_t start = ct_must_int(ctx, ct_eval_expr(ctx, &for_stmt->range_start), &for_stmt->range_start);
        int64_t end = ct_must_int(ctx, ct_eval_expr(ctx, &for_stmt->range_end), &for_stmt->range_end);
        ct_scope_push(ctx);
        for (int64_t i = start; i < end; ++i) {
            ct_loop_step(ctx, stmt);
            ct_define(ctx, for_stmt->first.ident, ct_int(i));
            ct_eval_block(ctx, for_stmt->body);
            if (ct_loop_should_stop(ctx)) {
                break;
            }
        }
        ct_scope_pop(ctx);
        return;
    }

    // for v in array, for i, v in array
    ct_value_t *array = ct_eval_expr(ctx, &for_stmt->iterate);
    CT_ASSERTF(array->kind == CT_ARRAY, stmt->line, stmt->column, "for in only iterates arrays in macro code");
    ct_scope_push(ctx);
    for (int i = 0; i < array->items->count; ++i) {
        ct_loop_step(ctx, stmt);
        if (for_stmt->second) {
            ct_define(ctx, for_stmt->first.ident, ct_int(i));
            ct_define(ctx, for_stmt->second->ident, array->items->take[i]);
        } else {
            ct_define(ctx, for_stmt->first.ident, array->items->take[i]);
        }

        ct_eval_block(ctx, for_stmt->body);
        if (ct_loop_should_stop(ctx)) {
            break;
        }
    }
    ct_scope_pop(ctx);
}

static void ct_eval_stmt(ct_ctx_t *ctx, ast_stmt_t *stmt) {
    ctx->steps++;
    CT_ASSERTF(ctx->steps <= CT_MAX_STEPS, stmt->line, stmt->column, "macro code runs more than %d steps",
               CT_MAX_STEPS);

    switch (stmt->assert_type) {
        case AST_STMT_VARDEF: {
            ast_vardef_stmt_t *vardef = stmt->value;
            ct_value_t *value = vardef->right ? ct_eval_expr(ctx, vardef->right) : ct_int(0);
            if (vardef->right) {
                value = ct_convert(ctx, value, vardef->var_decl.type, vardef->right->line, vardef->right->column);
            }
            ct_define(ctx, vardef->var_decl.ident, value);
            return;
        }
        case AST_STMT_VAR_TUPLE_DESTR: {
            // var (a, b) = f(), the values of a tuple
            ast_var_tuple_def_stmt_t *def = stmt->value;
            ct_value_t *value = ct_eval_expr(ctx, &def->right);
            list_t *elements = def->tuple_destr->elements;
            CT_ASSERTF(value->kind == CT_ARRAY && value->items->count == elements->length, stmt->line, stmt->column,
                       "tuple destructuring needs a tuple of %ld values in macro code", elements->length);
            for (int i = 0; i < elements->length; ++i) {
                ast_expr_t *element = ct_list_value(elements, i);
                CT_ASSERTF(element->assert_type == AST_VAR_DECL, element->line, element->column,
                           "only variables can be declared by a tuple in macro code");
                ast_var_decl_t *decl = element->value;
                ct_define(ctx, decl->ident, value->items->take[i]);
            }
            return;
        }
        case AST_STMT_ASSIGN: {
            ast_assign_stmt_t *assign = stmt->value;
            ct_assign(ctx, &assign->left, ct_eval_expr(ctx, &assign->right));
            return;
        }
        case AST_STMT_EXPR_FAKE: {
            ast_expr_fake_stmt_t *fake = stmt->value;
            ct_eval_expr(ctx, &fake->expr);
            return;
        }
        case AST_STMT_IF: {
            ast_if_stmt_t *if_stmt = stmt->value;
            if (ct_must_bool(ctx, ct_eval_expr(ctx, &if_stmt->condition), &if_stmt->condition)) {
                ct_eval_block(ctx, if_stmt->consequent);
            } else if (if_stmt->alternate) {
                ct_eval_block(ctx, if_stmt->alternate);
            }
            return;
        }
        case AST_STMT_FOR_TRADITION: {
            // the loop variable of the init lives as long as the loop
            ast_for_tradition_stmt_t *for_stmt = stmt->value;
            ct_scope_push(ctx);
            if (for_stmt->init) {
                ct_eval_stmt(ctx, for_stmt->init);
            }
            while (ct_must_bool(ctx, ct_eval_expr(ctx, &for_stmt->cond), &for_stmt->cond)) {
                ct_loop_step(ctx, stmt);
                ct_eval_block(ctx, for_stmt->body);
                if (ct_loop_should_stop(ctx)) {
                    break;
                }
                if (for_stmt->update) {
                    ct_eval_stmt(ctx, for_stmt->update);
                }
            }
            ct_scope_pop(ctx);
            return;
        }
        case AST_STMT_FOR_COND: {
            ast_for_cond_stmt_t *for_stmt = stmt->value;
            while (ct_must_bool(ctx, ct_eval_expr(ctx, &for_stmt->condition), &for_stmt->condition)) {
                ct_loop_step(ctx, stmt);
                ct_eval_block(ctx, for_stmt->body);
                if (ct_loop_should_stop(ctx)) {
                    break;
                }
            }
            return;
        }
        case AST_STMT_FOR_ITERATOR: {
            ct_eval_for_iterator(ctx, stmt);
            return;
        }
        case AST_STMT_BREAK: {
            ctx->breaking = true;
            return;
        }
        case AST_STMT_CONTINUE: {
            ctx->continuing = true;
            return;
        }
        case AST_STMT_RETURN: {
            ast_return_stmt_t *return_stmt = stmt->value;
            ctx->ret = return_stmt->expr ? ct_eval_expr(ctx, return_stmt->expr) : ct_value_new(CT_VOID);
            ctx->returned = true;
            ast_expr_t *at = return_stmt->expr;
            ctx->ret_line = at ? at->line : stmt->line;
            ctx->ret_column = at ? at->column : stmt->column;
            return;
        }
        default:
            CT_ASSERTF(false, stmt->line, stmt->column, "statement is not supported in macro code");
    }
}

ct_value_t *ct_eval_body(ct_ctx_t *ctx, slice_t *body) {
    for (int i = 0; i < body->count; ++i) {
        ct_eval_stmt(ctx, body->take[i]);
        if (ctx->returned || ctx->breaking || ctx->continuing) {
            break;
        }
    }

    return ctx->ret;
}

static token_t *ct_token_copy(token_t *token) {
    token_t *copy = NEW(token_t);
    *copy = *token;
    return copy;
}

void ct_value_tokens(ct_value_t *value, int line, int column, slice_t *out) {
    switch (value->kind) {
        case CT_VOID:
            return;
        case CT_SYNTAX: {
            bool paren = value->group && value->tokens->count > 1;
            if (paren) {
                slice_push(out, token_new(TOKEN_LEFT_PAREN, "(", line, column));
            }
            for (int i = 0; i < value->tokens->count; ++i) {
                slice_push(out, ct_token_copy(value->tokens->take[i]));
            }
            if (paren) {
                slice_push(out, token_new(TOKEN_RIGHT_PAREN, ")", line, column));
            }
            return;
        }
        case CT_ARRAY: {
            // the pieces of an array are statements, keep them apart
            for (int i = 0; i < value->items->count; ++i) {
                int before = out->count;
                ct_value_tokens(value->items->take[i], line, column, out);
                if (out->count > before && ((token_t *) out->take[out->count - 1])->type != TOKEN_STMT_EOF) {
                    slice_push(out, token_new(TOKEN_STMT_EOF, ";", line, column));
                }
            }
            return;
        }
        case CT_INT: {
            if (value->int_value < 0 && ct_is_signed(value->width)) {
                slice_push(out, token_new(TOKEN_LEFT_PAREN, "(", line, column));
                slice_push(out, token_new(TOKEN_MINUS, "-", line, column));
                slice_push(out, token_new(TOKEN_LITERAL_INT, dsprintf("%lu", (uint64_t) -value->int_value), line,
                                          column));
                slice_push(out, token_new(TOKEN_RIGHT_PAREN, ")", line, column));
                return;
            }
            if (value->width && !is_signed(value->width)) {
                slice_push(out, token_new(TOKEN_LITERAL_INT, dsprintf("%lu", (uint64_t) value->int_value), line,
                                          column));
                return;
            }
            slice_push(out, token_new(TOKEN_LITERAL_INT, dsprintf("%ld", value->int_value), line, column));
            return;
        }
        case CT_BOOL: {
            bool b = value->int_value != 0;
            slice_push(out, token_new(b ? TOKEN_TRUE : TOKEN_FALSE, b ? "true" : "false", line, column));
            return;
        }
        case CT_STRING: {
            slice_push(out, token_new_with_len(TOKEN_LITERAL_STRING, value->str_value, value->str_len, line, column));
            return;
        }
        case CT_OBJECT:
            return;
    }
}

ct_value_t *ct_eval_quote(ct_ctx_t *ctx, ast_quote_expr_t *quote) {
    ct_value_t *result = ct_value_new(CT_SYNTAX);
    result->tokens = slice_new();

    for (int i = 0; i < quote->items->count; ++i) {
        ast_quote_item_t *item = quote->items->take[i];

        // a token written in the template belongs to this expansion
        if (item->token) {
            token_t *copy = ct_token_copy(item->token);
            copy->mark = ctx->mark;
            slice_push(result->tokens, copy);
            continue;
        }

        ct_value_t *value;
        if (item->ident) {
            value = ct_lookup(ctx, item->ident, item->line, item->column);
        } else {
            value = ct_eval_expr(ctx, item->expr);
        }
        ct_value_tokens(value, item->line, item->column, result->tokens);
    }

    return result;
}
