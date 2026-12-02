#ifndef NAX_SRC_COMPTIME_EVAL_H_
#define NAX_SRC_COMPTIME_EVAL_H_

#include "src/ast.h"

typedef enum {
    CT_VOID = 1,
    CT_INT,
    CT_BOOL,
    CT_STRING,
    CT_ARRAY,
    CT_SYNTAX,
} ct_kind_t;

// A value of the macro interpreter, it exists only at compile time
typedef struct {
    ct_kind_t kind;
    int64_t int_value; // CT_INT, CT_BOOL
    char *str_value; // CT_STRING
    int64_t str_len;
    slice_t *items; // CT_ARRAY: ct_value_t*
    slice_t *tokens; // CT_SYNTAX: token_t*

    // an expr argument is inserted as one expression, like Rust's $x:expr, so `$x * 2` with
    // `1 + 2` gives 6. It is put in parentheses when it has more than one token.
    bool group;

    // a CT_SYNTAX argument that is an integer literal can be read through .val
    bool has_val;
    int64_t val;
} ct_value_t;

typedef struct {
    module_t *m;
    slice_t *scopes; // table_t* (ident -> ct_value_t*) per block, the innermost last
    uint32_t mark; // hygiene mark given to the template tokens of this expansion

    // the macro call, where a failed @assert is reported: it rejects the caller's arguments
    char *call_rel_path;
    int call_line;
    int call_column;
    int64_t steps;
    bool returned;
    bool breaking;
    bool continuing;
    ct_value_t *ret;
} ct_ctx_t;

ct_value_t *ct_value_new(ct_kind_t kind);

ct_value_t *ct_eval_body(ct_ctx_t *ctx, slice_t *body);

ct_value_t *ct_eval_quote(ct_ctx_t *ctx, ast_quote_expr_t *quote);

/**
 * The code a value stands for when it is inserted by $ or returned from a macro
 */
void ct_value_tokens(ct_value_t *value, int line, int column, slice_t *out);

#endif //NAX_SRC_COMPTIME_EVAL_H_
