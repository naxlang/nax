#include "eval.h"

#include <stdio.h>

#include "src/error.h"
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

static ct_value_t *ct_int(int64_t i) {
    ct_value_t *value = ct_value_new(CT_INT);
    value->int_value = i;
    return value;
}

static ct_value_t *ct_bool(bool b) {
    ct_value_t *value = ct_value_new(CT_BOOL);
    value->int_value = b;
    return value;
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
            value->str_value = str_connect(left->str_value, right->str_value);
            value->str_len = strlen(value->str_value);
            return value;
        }

        if (binary->op == AST_OP_EE || binary->op == AST_OP_NE) {
            bool equal = str_equal(left->str_value, right->str_value);
            return ct_bool(binary->op == AST_OP_EE ? equal : !equal);
        }
    }

    if (left->kind == CT_BOOL && right->kind == CT_BOOL && (binary->op == AST_OP_EE || binary->op == AST_OP_NE)) {
        bool equal = left->int_value == right->int_value;
        return ct_bool(binary->op == AST_OP_EE ? equal : !equal);
    }

    int64_t a = ct_must_int(ctx, left, &binary->left);
    int64_t b = ct_must_int(ctx, right, &binary->right);

    // a result that does not fit in int64 is an error, as in Rust's compile-time evaluation
    int64_t result;
    switch (binary->op) {
        case AST_OP_ADD:
            CT_ASSERTF(!__builtin_add_overflow(a, b, &result), expr->line, expr->column,
                       "integer overflow in macro code");
            return ct_int(result);
        case AST_OP_SUB:
            CT_ASSERTF(!__builtin_sub_overflow(a, b, &result), expr->line, expr->column,
                       "integer overflow in macro code");
            return ct_int(result);
        case AST_OP_MUL:
            CT_ASSERTF(!__builtin_mul_overflow(a, b, &result), expr->line, expr->column,
                       "integer overflow in macro code");
            return ct_int(result);
        case AST_OP_DIV:
            CT_ASSERTF(b != 0, expr->line, expr->column, "division by zero in macro code");
            CT_ASSERTF(!(a == INT64_MIN && b == -1), expr->line, expr->column, "integer overflow in macro code");
            return ct_int(a / b);
        case AST_OP_REM:
            CT_ASSERTF(b != 0, expr->line, expr->column, "division by zero in macro code");
            // INT64_MIN % -1 traps on amd64, the remainder of any division by -1 is 0
            if (b == -1) {
                return ct_int(0);
            }
            return ct_int(a % b);
        case AST_OP_AND:
            return ct_int(a & b);
        case AST_OP_OR:
            return ct_int(a | b);
        case AST_OP_XOR:
            return ct_int(a ^ b);
        case AST_OP_LSHIFT:
            CT_ASSERTF(b >= 0 && b < 64, expr->line, expr->column, "shift count %ld out of range in macro code", b);
            return ct_int((int64_t) ((uint64_t) a << b));
        case AST_OP_RSHIFT:
            CT_ASSERTF(b >= 0 && b < 64, expr->line, expr->column, "shift count %ld out of range in macro code", b);
            return ct_int(a >> b);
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
    }

    return NULL;
}

static ct_value_t *ct_eval_unary(ct_ctx_t *ctx, ast_expr_t *expr) {
    ast_unary_expr_t *unary = expr->value;
    ct_value_t *operand = ct_eval_expr(ctx, &unary->operand);

    switch (unary->op) {
        case AST_OP_NOT:
            return ct_bool(!ct_must_bool(ctx, operand, &unary->operand));
        case AST_OP_NEG: {
            int64_t i = ct_must_int(ctx, operand, &unary->operand);
            CT_ASSERTF(i != INT64_MIN, expr->line, expr->column, "integer overflow in macro code");
            return ct_int(-i);
        }
        case AST_OP_BNOT:
            return ct_int(~ct_must_int(ctx, operand, &unary->operand));
        default:
            CT_ASSERTF(false, expr->line, expr->column, "operator '%s' is not supported in macro code",
                       ast_expr_op_str[unary->op]);
    }

    return NULL;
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

static ct_value_t *ct_lookup(ct_ctx_t *ctx, char *ident, int line, int column) {
    table_t *scope = ct_scope_of(ctx, ident);
    CT_ASSERTF(scope, line, column, "'%s' is not defined in macro code", ident);
    return table_get(scope, ident);
}

static ct_value_t *ct_eval_select(ct_ctx_t *ctx, ast_expr_t *expr) {
    ast_expr_select_t *select = expr->value;
    ct_value_t *left = ct_eval_expr(ctx, &select->left);

    if (str_equal(select->key, "val")) {
        CT_ASSERTF(left->kind == CT_SYNTAX && left->has_val, expr->line, expr->column,
                   "'.val' needs an integer literal argument");
        return ct_int(left->val);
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
        slice_push(target->items, ct_eval_expr(ctx, ct_list_value(call->args, 0)));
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
        default:
            CT_ASSERTF(false, expr->line, expr->column, "expression is not supported in macro code");
    }

    return NULL;
}

static void ct_assign(ct_ctx_t *ctx, ast_expr_t *left, ct_value_t *value) {
    if (left->assert_type == AST_EXPR_IDENT) {
        ast_ident *ident = left->value;
        ct_lookup(ctx, ident->literal, left->line, left->column);
        table_set(ct_scope_of(ctx, ident->literal), ident->literal, value);
        return;
    }

    if (left->assert_type == AST_EXPR_ACCESS) {
        ast_access_t *access = left->value;
        ct_value_t *array = ct_eval_expr(ctx, &access->left);
        CT_ASSERTF(array->kind == CT_ARRAY, left->line, left->column, "only arrays can be indexed in macro code");
        int64_t index = ct_must_int(ctx, ct_eval_expr(ctx, &access->key), &access->key);
        CT_ASSERTF(index >= 0 && index < array->items->count, left->line, left->column,
                   "index %ld out of range [0, %d) in macro code", index, array->items->count);
        array->items->take[index] = value;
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
            ct_define(ctx, vardef->var_decl.ident, value);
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
            if (value->int_value < 0) {
                slice_push(out, token_new(TOKEN_LEFT_PAREN, "(", line, column));
                slice_push(out, token_new(TOKEN_MINUS, "-", line, column));
                slice_push(out, token_new(TOKEN_LITERAL_INT, dsprintf("%lu", (uint64_t) -value->int_value), line,
                                          column));
                slice_push(out, token_new(TOKEN_RIGHT_PAREN, ")", line, column));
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
