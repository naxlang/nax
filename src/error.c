#include "error.h"
#include "module_index.h"
#include <stdarg.h>

_Thread_local jmp_buf *error_catch = NULL;
_Thread_local module_t *error_module = NULL;

jmp_buf test_compiler_jmp_buf = {0};
int test_has_compiler_error = 0;
char test_error_msg[2048] = {0};

// An error in code made by a macro expansion names the macro at the end, as Rust's "this error
// originates in the macro": while the expansion is parsed, or at the position of a node it made.
static char *error_macro(module_t *m, int line, int column) {
    if (m->parser_macro) {
        return m->parser_macro;
    }
    if (m->current_macro && line == m->current_macro_line && column == m->current_macro_column) {
        return m->current_macro;
    }
    return NULL;
}

void push_errorf(module_t *m, ct_stage stage, int line, int column, char *format, ...) {
    ct_error_t *error = NEW(ct_error_t);

    va_list args;
    va_start(args, format);
    vsprintf(error->msg, format, args);
    va_end(args);

    char *display = module_keys_display(error->msg);
    snprintf(error->msg, sizeof(error->msg), "%s", display);

    error->stage = stage;
    error->column = column;
    error->line = line;

    slice_push(m->errors, error);
}

void dump_errorf(module_t *m, ct_stage stage, int line, int column, char *format, ...) {
    // intercept 用于 parser 前瞻错误屏蔽
    // The parser only counts the errors of a type it tries, and most statements try one: no text is made for them.
    if (m->intercept_errors != NULL) {
        static ct_error_t intercepted = {0};
        slice_push(m->intercept_errors, &intercepted);
        return;
    }

    ct_error_t *error = NEW(ct_error_t);

    va_list args;
    va_start(args, format);
    vsprintf(error->msg, format, args);
    va_end(args);

    char *display = module_keys_display(error->msg);
    char *macro = error_macro(m, line, column);
    if (macro) {
        snprintf(error->msg, sizeof(error->msg), "%s (in macro '%s')", display, macro);
    } else {
        snprintf(error->msg, sizeof(error->msg), "%s", display);
    }


    error->stage = stage;
    error->column = column;
    error->line = line;

    // 直接打印错误并退出，暂未实现错误恢复机制
    slice_push(m->errors, error);
    dump_errors_exit(m);
}

void dump_global_errorf(char *rel_path, int line, int column, char *format, ...) {
    char msg[1024];

    va_list args;
    va_start(args, format);
    vsnprintf(msg, sizeof(msg), format, args);
    va_end(args);

#ifdef TEST_MODE
    COMPILER_THROW("%s:%d:%d: %s\n", rel_path, line, column, msg);
#endif

#ifdef ASSERT_ERROR
    assertf(false, "%s:%d:%d: %s\n", rel_path, line, column, msg);
#else
    fprintf(stderr, "%s:%d:%d: %s\n", rel_path, line, column, msg);
    exit(EXIT_FAILURE);
#endif
}

void dump_errors_exit(module_t *m) {
    if (m->errors->count == 0) {
        return;
    }

    if (error_catch) {
        error_module = m;
        error_longjmp(*error_catch);
    }

    // 将所有的错误按格式输出即可
    for (int i = 0; i < m->errors->count; ++i) {
        ct_error_t *error = m->errors->take[i];

#ifdef TEST_MODE
        COMPILER_THROW("%s:%d:%d: %s\n", m->rel_path, error->line, error->column, error->msg);
#endif

#ifdef ASSERT_ERROR
        assertf(false, "%s:%d:%d: %s\n", m->rel_path, error->line, error->column, error->msg);
#else
        fprintf(stderr, "%s:%d:%d: %s\n", m->rel_path, error->line, error->column, error->msg);
#endif
    }

    exit(EXIT_FAILURE);
}
