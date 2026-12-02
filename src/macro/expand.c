#include "expand.h"

#include "src/comptime/eval.h"
#include "src/error.h"
#include "src/module.h"
#include "src/syntax/parser.h"
#include "utils/helper.h"

#define MACRO_MAX_DEPTH 64

#define MACRO_ASSERTF(cond, call, fmt, ...)                                                        \
    if (!(cond)) {                                                                                 \
        dump_errorf(m, CT_STAGE_PARSER, (call)->line, (call)->column, fmt, ##__VA_ARGS__);         \
    }

// every expansion gets its own hygiene mark, unique across modules
static uint32_t macro_mark_seq = 0;

static ast_macrodef_t *macro_lookup(module_t *m, table_t *module_table, ast_macro_call_t *call) {
    // the file where the call was written: a call inside a template of util resolves in util
    source_file_t *scope = call->scope;
    if (!call->qualifier) {
        return table_get(scope->module->macro_table, call->ident);
    }

    // alias.@name, the alias comes from an import of that file
    ast_import_t *import = table_get(scope->import_table, call->qualifier);
    MACRO_ASSERTF(import, call, "macro '%s.%s' not defined", call->qualifier, call->ident);

    char *module_key = import->module_key ? import->module_key : import->module_ident;
    module_t *target = table_get(module_table, module_key);
    MACRO_ASSERTF(target, call, "macro '%s.%s' not defined", call->qualifier, call->ident);

    ast_macrodef_t *def = table_get(target->macro_table, call->ident);
    MACRO_ASSERTF(!def || def->is_pub, call, "macro '%s.%s' is not pub", call->qualifier, call->ident);
    return def;
}

static bool macro_token_is(slice_t *tokens, int index, token_type_t type) {
    return index < tokens->count && ((token_t *) tokens->take[index])->type == type;
}

/**
 * An integer literal argument, optionally negative, can be read through .val
 */
static bool macro_arg_int(slice_t *tokens, int64_t *out) {
    bool negative = macro_token_is(tokens, 0, TOKEN_MINUS);
    int index = negative ? 1 : 0;
    if (tokens->count != index + 1 || !macro_token_is(tokens, index, TOKEN_LITERAL_INT)) {
        return false;
    }

    token_t *t = tokens->take[index];
    int64_t value = (int64_t) strtoull(t->literal, NULL, 10);
    *out = negative ? (int64_t) (0 - (uint64_t) value) : value;
    return true;
}

/**
 * Matches an argument against a constraint by its syntax only. The analyzer and infer check the
 * expansion afterwards, so a wrong kind of argument is still reported there.
 */
static bool macro_arg_matches(module_t *m, ast_macro_call_t *call, char *constraint, slice_t *tokens) {
    if (tokens->count == 0) {
        return false;
    }

    token_t *first = tokens->take[0];
    bool single_ident = tokens->count == 1 && first->type == TOKEN_IDENT;

    if (str_equal(constraint, "expr") || str_equal(constraint, "pat") || str_equal(constraint, "stmt") ||
        str_equal(constraint, "ty")) {
        return true;
    }

    if (str_equal(constraint, "ident")) {
        return single_ident;
    }

    // one {...} whose closing brace is the last token, `{a} + {b}` is not a block
    if (str_equal(constraint, "block")) {
        if (first->type != TOKEN_LEFT_CURLY) {
            return false;
        }
        int depth = 0;
        for (int i = 0; i < tokens->count; ++i) {
            token_t *t = tokens->take[i];
            if (t->type == TOKEN_LEFT_CURLY) {
                depth++;
            } else if (t->type == TOKEN_RIGHT_CURLY && --depth == 0) {
                return i == tokens->count - 1;
            }
        }
        return false;
    }

    if (str_equal(constraint, "imm")) {
        int64_t value;
        return single_ident || macro_arg_int(tokens, &value);
    }

    MACRO_ASSERTF(false, call, "unknown macro constraint '%s'", constraint);
    return false;
}

static ct_value_t *macro_arg_value(slice_t *tokens, char *constraint) {
    ct_value_t *value = ct_value_new(CT_SYNTAX);
    value->tokens = slice_new();

    // a block argument stands for the statements inside its braces
    int start = 0;
    int end = tokens->count;
    if (str_equal(constraint, "block")) {
        start = 1;
        end = tokens->count - 1;
    }

    for (int i = start; i < end; ++i) {
        slice_push(value->tokens, tokens->take[i]);
    }

    value->has_val = macro_arg_int(tokens, &value->val);
    value->group = str_equal(constraint, "expr");
    return value;
}

/**
 * Binds the arguments to the arm's parameters, NULL when the arm does not match
 */
static table_t *macro_match_arm(module_t *m, ast_macro_call_t *call, ast_macro_arm_t *arm) {
    int fixed = arm->params->count;
    ast_macro_param_t *rest = NULL;
    if (fixed > 0 && ((ast_macro_param_t *) arm->params->take[fixed - 1])->is_rest) {
        rest = arm->params->take[fixed - 1];
        fixed--;
    }

    if (call->args->count < fixed || (!rest && call->args->count != fixed)) {
        return NULL;
    }

    table_t *env = table_new();
    for (int i = 0; i < fixed; ++i) {
        ast_macro_param_t *param = arm->params->take[i];
        slice_t *tokens = call->args->take[i];
        if (!macro_arg_matches(m, call, param->constraint, tokens)) {
            return NULL;
        }
        table_set(env, param->ident, macro_arg_value(tokens, param->constraint));
    }

    if (rest) {
        ct_value_t *items = ct_value_new(CT_ARRAY);
        items->items = slice_new();
        for (int i = fixed; i < call->args->count; ++i) {
            slice_t *tokens = call->args->take[i];
            if (!macro_arg_matches(m, call, rest->constraint, tokens)) {
                return NULL;
            }
            slice_push(items->items, macro_arg_value(tokens, rest->constraint));
        }
        table_set(env, rest->ident, items);
    }

    return env;
}

/**
 * Runs the matching arm and returns the tokens of the code it produces
 */
static slice_t *macro_eval(module_t *m, ast_macro_call_t *call, ast_macrodef_t *def, uint32_t mark) {
    ast_macro_arm_t *arm = NULL;
    table_t *env = NULL;
    for (int i = 0; i < def->arms->count; ++i) {
        env = macro_match_arm(m, call, def->arms->take[i]);
        if (env) {
            arm = def->arms->take[i];
            break;
        }
    }
    MACRO_ASSERTF(arm, call, "no branch of macro '%s' matches the arguments", call->ident);

    slice_t *scopes = slice_new();
    slice_push(scopes, env);
    ct_ctx_t ctx = {
            .m = m,
            .scopes = scopes,
            .mark = mark,
            .call_rel_path = m->rel_path,
            .call_line = call->line,
            .call_column = call->column,
    };

    // a mistake in the macro body is reported in the file that defines the macro
    source_file_t *def_source = def->source;
    m->rel_path = def_source->rel_path;
    ct_value_t *result;
    if (arm->quote) {
        result = ct_eval_quote(&ctx, arm->quote->value);
    } else {
        result = ct_eval_body(&ctx, arm->body);
    }
    m->rel_path = ctx.call_rel_path;

    bool is_code = result && (result->kind == CT_SYNTAX || result->kind == CT_ARRAY);
    MACRO_ASSERTF(is_code, call, "macro '%s' must return code made by quote", call->ident);

    slice_t *raw = slice_new();
    ct_value_tokens(result, call->line, call->column, raw);

    // joining pieces of code leaves extra statement ends, such as one after an inserted block
    // body, drop those that would start an empty statement
    slice_t *tokens = slice_new();
    for (int i = 0; i < raw->count; ++i) {
        token_t *t = raw->take[i];
        if (t->type == TOKEN_STMT_EOF) {
            token_t *prev = tokens->count > 0 ? tokens->take[tokens->count - 1] : NULL;
            if (!prev || prev->type == TOKEN_STMT_EOF || prev->type == TOKEN_LEFT_CURLY) {
                continue;
            }
        }

        // a token written in another file has no position in this one, a mistake in it is
        // reported at the call
        if (t->source && t->source != call->source) {
            t->line = call->line;
            t->column = call->column;
        }
        slice_push(tokens, t);
    }
    return tokens;
}

static linked_t *macro_token_list(slice_t *tokens, ast_macro_call_t *call) {
    linked_t *list = linked_new();
    for (int i = 0; i < tokens->count; ++i) {
        token_t *copy = NEW(token_t);
        *copy = *(token_t *) tokens->take[i];
        linked_push(list, copy);
    }
    linked_push(list, token_new(TOKEN_EOF, "EOF", call->line, call->column));
    return list;
}

static int macro_stmt_index(slice_t *stmt_list, ast_stmt_t *stmt) {
    for (int i = 0; i < stmt_list->count; ++i) {
        if (stmt_list->take[i] == stmt) {
            return i;
        }
    }
    return -1;
}

/**
 * Puts the parsed expansion where the call was: spliced into the statement list, or as the body of
 * the call's block. first_nested is the first call recorded by the expansion.
 */
static void macro_place(module_t *m, ast_macro_call_t *call, slice_t *stmts, int first_nested) {
    // statement position: splice the statements into the list in place of the call
    if (call->stmt_list) {
        int index = macro_stmt_index(call->stmt_list, call->stmt);
        assert(index >= 0);
        slice_remove(call->stmt_list, index);
        for (int i = 0; i < stmts->count; ++i) {
            slice_insert(call->stmt_list, index + i, stmts->take[i]);
        }

        for (int i = first_nested; i < m->macro_calls->count; ++i) {
            ast_macro_call_t *nested = m->macro_calls->take[i];
            if (nested->stmt_list == stmts) {
                nested->stmt_list = call->stmt_list;
            }
        }
        return;
    }

    // expression position: the statements fill the block, the last one gives its value
    MACRO_ASSERTF(stmts->count > 0, call, "macro '%s' expands to no value", call->ident);
    ast_stmt_t *last = stmts->take[stmts->count - 1];

    // the parser keeps `call() catch e { ... }` at the start of a statement as a catch statement
    // of its own, wrap it back into an expression to take its value
    if (last->assert_type == AST_CATCH) {
        ast_ret_stmt_t *ret = NEW(ast_ret_stmt_t);
        ret->expr = (ast_expr_t) {
                .line = last->line,
                .column = last->column,
                .assert_type = AST_CATCH,
                .value = last->value,
        };
        last->value = ret;
        last->assert_type = AST_STMT_EXPR_FAKE;
    }

    MACRO_ASSERTF(last->assert_type == AST_STMT_EXPR_FAKE, call, "macro '%s' must end with a value",
                  call->ident);
    last->assert_type = AST_STMT_RET;

    // a call that ends the expansion gives the value, so it is no longer a statement
    for (int i = first_nested; i < m->macro_calls->count; ++i) {
        ast_macro_call_t *nested = m->macro_calls->take[i];
        if (nested->stmt == last) {
            nested->stmt_list = NULL;
        }
    }

    call->block->body = stmts;
}

static void macro_expand_call(module_t *m, table_t *module_table, ast_macro_call_t *call) {
    call->expanded = true;
    module_set_current_source(m, call->source);
    m->current_line = call->line;
    m->current_column = call->column;

    MACRO_ASSERTF(call->depth < MACRO_MAX_DEPTH, call, "macro '%s' expands too deep, more than %d levels",
                  call->ident, MACRO_MAX_DEPTH);

    ast_macrodef_t *def = macro_lookup(m, module_table, call);
    MACRO_ASSERTF(def, call, "macro '%s' not defined", call->ident);

    uint32_t mark = ++macro_mark_seq;
    // hygiene: the template tokens carry the mark, the analyzer resolves variables by it
    slice_t *tokens = macro_eval(m, call, def, mark);

    // calls inside the expansion are recorded behind the current one
    int first_nested = m->macro_calls->count;
    char *name = call->qualifier ? dsprintf("%s.%s", call->qualifier, call->ident) : call->ident;
    slice_t *stmts = parser_macro_expansion(m, macro_token_list(tokens, call), name);
    int end_nested = m->macro_calls->count;
    for (int i = first_nested; i < end_nested; ++i) {
        ast_macro_call_t *nested = m->macro_calls->take[i];
        nested->depth = call->depth + 1;
    }

    macro_place(m, call, stmts, first_nested);

    // expand them right away, depth first: a macro that calls itself twice reaches the depth limit
    // after a few levels, where expanding level by level would first build 2^n calls
    for (int i = first_nested; i < end_nested; ++i) {
        ast_macro_call_t *nested = m->macro_calls->take[i];
        if (!nested->expanded) {
            macro_expand_call(m, module_table, nested);
        }
    }
}

void macro_expand(module_t *m, table_t *module_table) {
    // the calls the parser recorded; each expands its own nested calls before the next one
    for (int i = 0; i < m->macro_calls->count; ++i) {
        ast_macro_call_t *call = m->macro_calls->take[i];
        if (call->expanded) {
            continue;
        }
        macro_expand_call(m, module_table, call);
    }

    if (m->sources->count > 0) {
        module_set_current_source(m, m->sources->take[0]);
    }
}
