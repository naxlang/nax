#ifndef NAX_MODULE_H
#define NAX_MODULE_H

#include <inttypes.h>

#include "src/build/config.h"
#include "src/symbol/symbol.h"
#include "types.h"
#include "utils/helper.h"
#include "utils/linked.h"

extern int64_t global_var_unique_count;

// module_path + path + ident
static inline char *ident_with_prefix(char *module_ident, char *ident) {
    // template 是没有 module_ident 的
    if (!module_ident) {
        return ident;
    }

    return str_connect_by(module_ident, ident, ".");
}

// prefix.ident_count, or ident_count without a prefix
static inline char *ident_with_count(char *prefix, char *ident, int64_t count) {
    assert(count >= 0);
    size_t prefix_len = prefix ? strlen(prefix) + 1 : 0;
    size_t len = strlen(ident);
    char digits[24];
    int first = sizeof(digits);
    do {
        digits[--first] = (char) ('0' + count % 10);
        count /= 10;
    } while (count > 0);

    char *result = mallocz(prefix_len + len + 1 + sizeof(digits) - first + 1);
    if (prefix) {
        memcpy(result, prefix, prefix_len - 1);
        result[prefix_len - 1] = '.';
    }
    memcpy(result + prefix_len, ident, len);
    result[prefix_len + len] = '_';
    memcpy(result + prefix_len + len + 1, digits + first, sizeof(digits) - first);
    return result;
}

static inline char *label_ident_with_prefix(module_t *m, char *ident) {
    assert(m->label_prefix);
    return ident_with_count(m->label_prefix, ident, m->var_unique_count++);
}

// The name of a local in the whole program: module.ident_<fn>_<n>. Each fn has its own numbers, as they are analyzed at
// the same time
static inline char *local_unique_ident(module_t *m, char *ident) {
    return ident_with_count(NULL, ident_with_count(m->ident, ident, m->analyzer_fn), m->analyzer_locals++);
}

// the name a local was written with: pkg.main.b_7_3 is b
static inline char *var_display_ident(char *unique) {
    char *dot = strrchr(unique, '.');
    char *name = strdup(dot ? dot + 1 : unique);
    for (int i = 0; i < 2; ++i) {
        char *underscore = strrchr(name, '_');
        if (underscore && underscore[1] != '\0' && strspn(underscore + 1, "0123456789") == strlen(underscore + 1)) {
            *underscore = '\0';
        }
    }
    return name;
}

static inline char *var_unique_ident(module_t *m, char *ident) {
    if (!m->ident) {
        return ident_with_count(NULL, ident, (*m->unnamed_unique_count)++);
    }
    return ident_with_count(m->ident, ident, m->var_unique_count++);
}

/**
 * @param import  the import for this module (may be NULL for a builtin module)
 * @param source_paths char*, all active source parts of the module
 */
module_t *module_new(ast_import_t *import, slice_t *source_paths, module_type_t type);

// parses the sources of the new modules on all cores, then resolves their imports and registers what they declare
void modules_parse(slice_t *modules);

void module_set_current_source(module_t *m, source_file_t *sf);

// registers the global symbols of top-level declarations of sf, such as those a top-level macro call expands to
void module_register_decls(module_t *m, source_file_t *sf, slice_t *stmts);

/**
 * 从 base_ns 开始，去掉结尾的 .n 部分
 * @param full_path
 * @return
 */
static inline char *module_unique_ident(ast_import_t *import) {
    if (!import) {
        return "";
    }

    char *temp_dir = path_dir(import->package_dir);
    char *ident = str_replace(import->full_path, temp_dir, "");
    free(temp_dir);
    ident = ltrim(ident, "/");

    ident = rtrim(ident, ".n");
    ident = str_replace(ident, "/", ".");

    return ident;
}

#endif//NAX_MODULE_H
