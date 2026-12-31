#include "expand.h"

#include "src/comptime/eval.h"
#include "src/error.h"
#include "src/lir.h"
#include "src/module.h"
#include "src/syntax/parser.h"
#include "utils/helper.h"

#define MACRO_MAX_DEPTH 64

#define MACRO_ASSERTF(cond, call, fmt, ...)                                                        \
    if (!(cond)) {                                                                                 \
        dump_errorf(m, CT_STAGE_PARSER, (call)->line, (call)->column, fmt, ##__VA_ARGS__);         \
    }

// a call written as NAME operands names an instruction, not a macro
#define MACRO_DEFINED(cond, call, macro_fmt, inst_fmt, ...) \
    MACRO_ASSERTF(cond, call, (call)->inst_form ? inst_fmt : macro_fmt, ##__VA_ARGS__)

// every expansion gets its own hygiene mark, unique across modules
static uint32_t macro_mark_seq = 0;

// "mark:name" of the declarations each top-level expansion made, see macro_generated_name
static table_t *macro_generated = NULL;

bool macro_generated_name(uint32_t mark, char *ident) {
    return mark > 0 && macro_generated && table_exist(macro_generated, dsprintf("%u:%s", mark, ident));
}

static bool macro_token_is(slice_t *tokens, int index, token_type_t type) {
    return index < tokens->count && ((token_t *) tokens->take[index])->type == type;
}

// the fn keyword of a function declaration, after the labels and pub above it, -1 for another declaration such as
// `var f = fn() {...}`
static int macro_fn_keyword(slice_t *tokens) {
    for (int i = 0; i < tokens->count; ++i) {
        token_t *t = tokens->take[i];
        if (t->type == TOKEN_FN) {
            bool starts = i == 0 || macro_token_is(tokens, i - 1, TOKEN_STMT_EOF) || macro_token_is(tokens, i - 1, TOKEN_PUB);
            return starts ? i : -1;
        }
        if (t->type == TOKEN_LEFT_CURLY) {
            return -1;
        }
    }
    return -1;
}

// the { that opens the body of a declaration ending in }, -1 without one
static int macro_fn_body(slice_t *tokens) {
    if (tokens->count == 0 || ((token_t *) tokens->take[tokens->count - 1])->type != TOKEN_RIGHT_CURLY) {
        return -1;
    }

    int depth = 0;
    for (int i = tokens->count - 1; i >= 0; --i) {
        token_t *t = tokens->take[i];
        if (t->type == TOKEN_RIGHT_CURLY) {
            depth++;
        } else if (t->type == TOKEN_LEFT_CURLY && --depth == 0) {
            return i;
        }
    }
    return -1;
}

static ct_value_t *macro_syntax_of(slice_t *tokens, int start, int end) {
    ct_value_t *value = ct_value_new(CT_SYNTAX);
    value->tokens = slice_new();
    for (int i = start; i < end; ++i) {
        slice_push(value->tokens, tokens->take[i]);
    }
    return value;
}

static ast_macrodef_t *macro_lookup(module_t *m, table_t *module_table, ast_macro_call_t *call) {
    // the file where the call was written: a call inside a template of util resolves in util
    source_file_t *scope = call->scope;
    if (!call->qualifier) {
        return table_get(scope->module->macro_table, call->ident);
    }

    // alias.@name, the alias comes from an import of that file
    ast_import_t *import = table_get(scope->import_table, call->qualifier);
    MACRO_DEFINED(import, call, "macro '%s.%s' not defined", "unknown instruction '%s.%s'", call->qualifier, call->ident);

    char *module_key = import->module_key ? import->module_key : import->module_ident;
    module_t *target = table_get(module_table, module_key);
    MACRO_DEFINED(target, call, "macro '%s.%s' not defined", "unknown instruction '%s.%s'", call->qualifier, call->ident);

    ast_macrodef_t *def = table_get(target->macro_table, call->ident);
    MACRO_ASSERTF(!def || def->is_pub, call, "macro '%s.%s' is not pub", call->qualifier, call->ident);
    return def;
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

// the kinds whose argument is parsed as that syntax once the arm is chosen, see macro_parse_args
static bool macro_parsed_kind(char *kind) {
    return str_equal(kind, "expr") || str_equal(kind, "stmt") || str_equal(kind, "pat") || str_equal(kind, "ty") ||
           str_equal(kind, "item");
}

static bool macro_is_open(token_t *t) {
    return t->type == TOKEN_LEFT_PAREN || t->type == TOKEN_LEFT_SQUARE || t->type == TOKEN_LEFT_CURLY;
}

static bool macro_is_close(token_t *t) {
    return t->type == TOKEN_RIGHT_PAREN || t->type == TOKEN_RIGHT_SQUARE || t->type == TOKEN_RIGHT_CURLY;
}

// one token, or one (...), [...] or {...} whose closing bracket is the last token: `{a} + {b}` is not one
static bool macro_token_tree(slice_t *tokens, bool curly) {
    token_t *first = tokens->take[0];
    if (!macro_is_open(first)) {
        return !curly && tokens->count == 1 && !macro_is_close(first);
    }
    if (curly && first->type != TOKEN_LEFT_CURLY) {
        return false;
    }

    int depth = 0;
    for (int i = 0; i < tokens->count; ++i) {
        token_t *t = tokens->take[i];
        if (macro_is_open(t)) {
            depth++;
        } else if (macro_is_close(t) && --depth == 0) {
            return i == tokens->count - 1;
        }
    }
    return false;
}

// a literal token, a number may be negative
static bool macro_literal(slice_t *tokens) {
    bool negative = macro_token_is(tokens, 0, TOKEN_MINUS);
    int index = negative ? 1 : 0;
    if (tokens->count != index + 1) {
        return false;
    }

    token_type_t type = ((token_t *) tokens->take[index])->type;
    if (type == TOKEN_LITERAL_INT || type == TOKEN_LITERAL_FLOAT) {
        return true;
    }
    return !negative && (type == TOKEN_LITERAL_STRING || type == TOKEN_TRUE || type == TOKEN_FALSE ||
                         type == TOKEN_NULL);
}

/**
 * An imm argument: an integer, the name of a constant or an expression of them such as K * 4 or @sizeof(T). The
 * expansion comes before the constants are known, so what is no number is reported where the instruction uses it
 */
static bool macro_arg_imm(slice_t *tokens) {
    token_t *first = tokens->take[0];
    int64_t value;
    if (macro_literal(tokens)) {
        return macro_arg_int(tokens, &value);
    }
    if (tokens->count == 1) {
        return first->type == TOKEN_IDENT;
    }
    if (first->type == TOKEN_LEFT_SQUARE || first->type == TOKEN_LEFT_CURLY) {
        return false;
    }

    // util.K is a constant, arm64.X9 a register
    return !(tokens->count == 3 && first->type == TOKEN_IDENT && macro_token_is(tokens, 1, TOKEN_DOT) &&
             arch_to_uint8(first->literal));
}

/**
 * Matches an argument against a kind by its first tokens, to choose the arm. The chosen arm then parses its expr,
 * imm, stmt, pat, ty and item arguments, see macro_parse_args
 */
static bool macro_arg_matches(char *constraint, slice_t *tokens) {
    if (tokens->count == 0) {
        return false;
    }

    token_t *first = tokens->take[0];
    bool single_ident = tokens->count == 1 && first->type == TOKEN_IDENT;

    if (macro_parsed_kind(constraint)) {
        return true;
    }

    if (str_equal(constraint, "ident")) {
        return single_ident;
    }

    if (str_equal(constraint, "literal")) {
        return macro_literal(tokens);
    }

    if (str_equal(constraint, "tt")) {
        return macro_token_tree(tokens, false);
    }

    if (str_equal(constraint, "block")) {
        return macro_token_tree(tokens, true);
    }

    // asm operands: [...] is memory, an identifier names a register, a variable or a label
    bool is_mem = first->type == TOKEN_LEFT_SQUARE;
    bool is_reg = single_ident || (tokens->count == 3 && first->type == TOKEN_IDENT &&
                                   macro_token_is(tokens, 1, TOKEN_DOT) && macro_token_is(tokens, 2, TOKEN_IDENT));
    if (str_equal(constraint, "imm")) {
        return macro_arg_imm(tokens);
    }
    if (str_equal(constraint, "reg") || str_equal(constraint, "reg32") || str_equal(constraint, "reg64") ||
        str_equal(constraint, "freg") || str_equal(constraint, "freg32") || str_equal(constraint, "freg64") ||
        str_equal(constraint, "vreg")) {
        return is_reg;
    }
    if (str_equal(constraint, "label") || str_equal(constraint, "sym")) {
        return single_ident;
    }

    // the parser refused any other kind
    assert(str_equal(constraint, "mem"));
    return is_mem;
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
    // a negative number stays as it is, a macro that gets it from this one can read its .val
    value->group = str_equal(constraint, "expr") || (str_equal(constraint, "imm") && !value->has_val);

    // a function has f.name, f.signature up to the body and f.body, the statements inside its braces
    int keyword = str_equal(constraint, "item") ? macro_fn_keyword(tokens) : -1;
    int body = keyword >= 0 ? macro_fn_body(tokens) : -1;
    if (body > keyword) {
        int name_end = keyword + 1;
        while (name_end < body && !macro_token_is(tokens, name_end, TOKEN_LEFT_PAREN) &&
               !macro_token_is(tokens, name_end, TOKEN_LEFT_ANGLE) &&
               !macro_token_is(tokens, name_end, TOKEN_LESS_THAN)) {
            name_end++;
        }

        value->props = table_new();
        table_set(value->props, "name", macro_syntax_of(tokens, keyword + 1, name_end));
        table_set(value->props, "signature", macro_syntax_of(tokens, 0, body));
        table_set(value->props, "body", macro_syntax_of(tokens, body + 1, tokens->count - 1));
    }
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
        if (!macro_arg_matches(param->constraint, tokens)) {
            return NULL;
        }
        table_set(env, param->ident, macro_arg_value(tokens, param->constraint));
    }

    if (rest) {
        ct_value_t *items = ct_value_new(CT_ARRAY);
        items->items = slice_new();
        for (int i = fixed; i < call->args->count; ++i) {
            slice_t *tokens = call->args->take[i];
            if (!macro_arg_matches(rest->constraint, tokens)) {
                return NULL;
            }
            slice_push(items->items, macro_arg_value(tokens, rest->constraint));
        }
        table_set(env, rest->ident, items);
    }

    return env;
}

static linked_t *macro_token_list(slice_t *tokens, ast_macro_call_t *call);

/**
 * Parses the expr, imm, stmt, pat, ty and item arguments of the chosen arm. Like Rust, the arm is not given up when one
 * does not parse: the mistake is reported in that argument
 */
static void macro_parse_args(module_t *m, ast_macro_call_t *call, ast_macro_arm_t *arm) {
    for (int i = 0; i < call->args->count; ++i) {
        // the arguments past the last parameter belong to the rest parameter
        ast_macro_param_t *param = arm->params->take[i < arm->params->count ? i : arm->params->count - 1];
        if (macro_parsed_kind(param->constraint) || str_equal(param->constraint, "imm")) {
            parser_macro_arg(m, macro_token_list(call->args->take[i], call), param->constraint);
        }
    }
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
    macro_parse_args(m, call, arm);

    slice_t *scopes = slice_new();
    slice_push(scopes, env);
    ct_ctx_t ctx = {
            .m = m,
            .scopes = scopes,
            .const_fns = ((source_file_t *) def->source)->module->const_fn_table,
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

/**
 * An inst is not expanded: the call becomes an asm instruction, its arguments asm operands.
 * The assembler runs the inst once the registers are allocated, see macro_encode
 */
static void macro_inst_call(module_t *m, ast_macro_call_t *call, ast_macrodef_t *def) {
    ast_asm_inst_t *inst = NEW(ast_asm_inst_t);
    inst->macro = def;
    inst->line = call->line;
    inst->column = call->column;
    inst->dsts = call->dsts ? call->dsts : slice_new();
    inst->srcs = slice_new();
    for (int i = 0; i < call->args->count; ++i) {
        slice_push(inst->srcs, parser_macro_asm_operand(m, macro_token_list(call->args->take[i], call)));
    }

    call->stmt->assert_type = AST_STMT_ASM;
    call->stmt->value = inst;
}

/**
 * Registers the declarations a top-level call expanded to, and remembers their names under the expansion's mark:
 * the template that declared them refers to them by those names
 */
static void macro_declare(module_t *m, ast_macro_call_t *call, char *name, slice_t *stmts, uint32_t mark) {
    if (!macro_generated) {
        macro_generated = table_new();
    }

    for (int i = 0; i < stmts->count; ++i) {
        ast_stmt_t *stmt = stmts->take[i];
        MACRO_ASSERTF(stmt->assert_type != AST_STMT_IMPORT, call, "macro '%s' cannot expand to an import", name);

        char *ident = NULL;
        if (stmt->assert_type == AST_FNDEF && ((ast_fndef_t *) stmt->value)->impl_type.kind == 0) {
            ident = ((ast_fndef_t *) stmt->value)->symbol_name;
        } else if (stmt->assert_type == AST_STMT_TYPEDEF) {
            ident = ((ast_typedef_stmt_t *) stmt->value)->ident;
        } else if (stmt->assert_type == AST_STMT_CONSTDEF) {
            ident = ((ast_constdef_stmt_t *) stmt->value)->ident;
        } else if (stmt->assert_type == AST_STMT_VARDEF) {
            ident = ((ast_vardef_stmt_t *) stmt->value)->var_decl.ident;
        }

        if (ident) {
            table_set(macro_generated, dsprintf("%u:%s", mark, ident), (void *) 1);
        }
    }

    module_register_decls(m, call->source, stmts);
}

static void macro_expand_call(module_t *m, table_t *module_table, ast_macro_call_t *call) {
    call->expanded = true;
    module_set_current_source(m, call->source);
    m->current_line = call->line;
    m->current_column = call->column;

    MACRO_ASSERTF(call->depth < MACRO_MAX_DEPTH, call, "macro '%s' expands too deep, more than %d levels",
                  call->ident, MACRO_MAX_DEPTH);

    ast_macrodef_t *def = macro_lookup(m, module_table, call);
    // an instruction or a label is named as it was written, alias.NAME
    bool as_written = (call->inst_form || call->label_form) && call->qualifier;
    char *written = as_written ? dsprintf("%s.%s", call->qualifier, call->ident) : call->ident;
    MACRO_ASSERTF(def || !call->label_form, call, "unknown label '%s'", written);
    MACRO_DEFINED(def, call, "macro '%s' not defined", "unknown instruction '%s'", written);

    // an inst is called as an instruction: NAME operands
    if (def->is_inst) {
        MACRO_ASSERTF(call->in_asm, call, "inst '%s' can only be used in asm", call->ident);
        MACRO_ASSERTF(call->inst_form, call, "inst '%s' cannot be called with @", call->ident);
        return macro_inst_call(m, call, def);
    }
    MACRO_ASSERTF(!call->dsts, call, "macro '%s' is not an inst", call->ident);
    if (call->inst_form) {
        // only an inst is written as NAME operands, a macro keeps the @ so it reads apart from an instruction
        char *args = "";
        for (int i = 0; i < call->args->count; ++i) {
            slice_t *tokens = call->args->take[i];
            char *arg = "";
            for (int j = 0; j < tokens->count; ++j) {
                arg = dsprintf("%s%s", arg, ((token_t *) tokens->take[j])->literal);
            }
            args = i == 0 ? arg : dsprintf("%s, %s", args, arg);
        }
        char *at = call->qualifier ? dsprintf("%s.@%s", call->qualifier, call->ident) : dsprintf("@%s", call->ident);
        MACRO_ASSERTF(false, call, "macro '%s' must be called as %s(%s)", written, at, args);
    }

    uint32_t mark = ++macro_mark_seq;
    // hygiene: the template tokens carry the mark, the analyzer resolves variables by it
    slice_t *tokens = macro_eval(m, call, def, mark);

    // calls inside the expansion are recorded behind the current one
    int first_nested = m->macro_calls->count;
    char *name = call->qualifier ? dsprintf("%s.%s", call->qualifier, call->ident) : call->ident;
    slice_t *stmts = parser_macro_expansion(m, macro_token_list(tokens, call), name, call->in_asm, call->top_level);
    int end_nested = m->macro_calls->count;
    for (int i = first_nested; i < end_nested; ++i) {
        ast_macro_call_t *nested = m->macro_calls->take[i];
        nested->depth = call->depth + 1;
    }

    if (call->top_level) {
        macro_declare(m, call, name, stmts, mark);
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

static ct_value_t *macro_object(void) {
    ct_value_t *object = ct_value_new(CT_OBJECT);
    object->props = table_new();
    return object;
}

static ct_value_t *macro_bool(bool b) {
    ct_value_t *value = ct_value_new(CT_BOOL);
    value->int_value = b;
    return value;
}

// .id is the hardware number, .size the width in bytes, .is_sp tells sp from the zero register
static ct_value_t *macro_reg_object(reg_t *reg) {
    reg_t *sp = reg_asm_generic("SP", TYPE_UINT64);
    ct_value_t *object = macro_object();
    table_set(object->props, "id", ct_int_of(reg->index, TYPE_UINT32));
    table_set(object->props, "size", ct_int_of(reg->size, TYPE_UINT32));
    table_set(object->props, "is_sp", macro_bool(sp && str_equal(reg->name, sp->name)));
    return object;
}

static ct_value_t *macro_operand_object(lir_operand_t *operand) {
    if (operand->assert_type == LIR_OPERAND_REG) {
        return macro_reg_object(operand->value);
    }

    if (operand->assert_type == LIR_OPERAND_IMM) {
        lir_imm_t *imm = operand->value;
        ct_value_t *object = macro_object();
        table_set(object->props, "val", ct_int_of(imm->int_value, TYPE_INT64));
        table_set(object->props, "uval", ct_int_of(imm->int_value, TYPE_UINT64));
        return object;
    }

    assert(operand->assert_type == LIR_OPERAND_INDIRECT_ADDR);
    lir_indirect_addr_t *addr = operand->value;
    assert(addr->base->assert_type == LIR_OPERAND_REG);
    ct_value_t *object = macro_object();
    table_set(object->props, "base", macro_reg_object(addr->base->value));
    bool has_index = addr->index && addr->index->assert_type == LIR_OPERAND_REG;
    table_set(object->props, "has_index", macro_bool(has_index));
    table_set(object->props, "disp", ct_int_of(addr->offset, TYPE_INT64));

    // .index and .scale exist only with an index, the macro checks .has_index first
    if (has_index) {
        table_set(object->props, "index", macro_reg_object(addr->index->value));
        table_set(object->props, "scale", ct_int_of(addr->scale, TYPE_UINT32));
    }
    return object;
}

static void macro_put_bytes(uint8_t *out, uint64_t *count, uint64_t value, uint64_t n) {
    for (uint64_t i = 0; i < n; ++i) {
        if (out) {
            out[*count] = (uint8_t) (value >> (i * 8));
        }
        *count += 1;
    }
}

/**
 * Lays the result out little endian: an integer by its width, an untyped array item as one byte. An empty array is
 * no code, for a target that needs nothing where another one needs an instruction
 */
static void macro_code_bytes(module_t *m, ct_ctx_t *ctx, ast_macrodef_t *def, ct_value_t *result, uint8_t *out,
                             uint64_t *count) {
    if (result && result->kind == CT_INT) {
        if (result->width == 0) {
            dump_errorf(m, CT_STAGE_ANALYZER, ctx->ret_line, ctx->ret_column,
                        "inst '%s' returns untyped integer, expect u8, u16, u32 or u64", def->ident);
        }
        macro_put_bytes(out, count, (uint64_t) result->int_value, type_kind_sizeof(result->width));
        return;
    }

    if (!result || result->kind != CT_ARRAY) {
        dump_errorf(m, CT_STAGE_ANALYZER, ctx->ret_line, ctx->ret_column, "inst '%s' returns no machine code",
                    def->ident);
    }

    for (int i = 0; i < result->items->count; ++i) {
        ct_value_t *item = result->items->take[i];
        if (item->kind != CT_INT) {
            dump_errorf(m, CT_STAGE_ANALYZER, ctx->ret_line, ctx->ret_column,
                        "inst '%s' returns no machine code", def->ident);
        }

        if (item->width == 0) {
            if (item->int_value < 0 || item->int_value > 255) {
                dump_errorf(m, CT_STAGE_ANALYZER, ctx->ret_line, ctx->ret_column,
                            "literal %ld out of range for type 'u8' in macro code", item->int_value);
            }
            macro_put_bytes(out, count, (uint64_t) item->int_value, 1);
            continue;
        }
        macro_put_bytes(out, count, (uint64_t) item->int_value, type_kind_sizeof(item->width));
    }
}

uint8_t *macro_encode(lir_op_t *op, int64_t label_offset, uint64_t *count) {
    lir_raw_asm_t *raw = op->raw;
    ast_macrodef_t *def = raw->def;
    ast_macro_arm_t *arm = raw->arm;
    // several modules may have inlined the op, their assemblers run at the same time
    module_t *m = NEW(module_t);
    *m = *raw->m;
    m->errors = slice_new();
    slice_t *inputs = op->first->value;
    slice_t *outputs = op->second->value;

    table_t *env = table_new();
    for (int i = 0; i < arm->params->count; ++i) {
        ast_macro_param_t *param = arm->params->take[i];
        if (str_equal(param->constraint, "label")) {
            ct_value_t *object = macro_object();
            table_set(object->props, "offset", ct_int_of(label_offset, TYPE_INT64));
            table_set(env, param->ident, object);
            continue;
        }
        table_set(env, param->ident, macro_operand_object(inputs->take[i]));
    }
    for (int i = 0; i < arm->outputs->count; ++i) {
        ast_macro_param_t *param = arm->outputs->take[i];
        if (!str_equal(param->ident, "_")) {
            table_set(env, param->ident, macro_operand_object(outputs->take[i]));
        }
    }

    slice_t *scopes = slice_new();
    slice_push(scopes, env);
    source_file_t *def_source = def->source;
    ct_ctx_t ctx = {
            .m = m,
            .scopes = scopes,
            .const_fns = def_source->module->const_fn_table,
            .call_rel_path = raw->rel_path,
            .call_line = raw->line,
            .call_column = raw->column,
            // a body that returns nothing is reported at the macro name
            .ret_line = def->line,
            .ret_column = def->column,
    };

    // a mistake in the macro body is reported in the file that defines the macro
    m->rel_path = def_source->rel_path;
    ct_value_t *result = ct_eval_body(&ctx, arm->body);

    uint64_t n = 0;
    macro_code_bytes(m, &ctx, def, result, NULL, &n);
    // the callers tell a macro by its bytes, so an empty one still gets a buffer
    uint8_t *bytes = mallocz(n > 0 ? n : 1);
    uint64_t written = 0;
    macro_code_bytes(m, &ctx, def, result, bytes, &written);

    // the length is fixed by the first pass, the label offsets depend on it
    m->rel_path = raw->rel_path;
    if (*count > 0 && *count != n) {
        dump_errorf(m, CT_STAGE_ANALYZER, raw->line, raw->column, "inst '%s' length changed between passes",
                    def->ident);
    }

    *count = n;
    return bytes;
}
