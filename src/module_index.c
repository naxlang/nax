#include "module_index.h"

#include <dirent.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "src/build/config.h"
#include "src/error.h"
#include "src/package.h"
#include "src/symbol/symbol.h"
#include "utils/helper.h"

/**
 * package_dir -> package_unit_t*
 */
static table_t *package_unit_table = NULL;
static table_t *module_display_table = NULL;
static table_t *source_table = NULL; // path -> char*, the files the scan of a package has read

typedef struct {
    char *path; // absolute path
    char *rel_dir; // directory path relative to the package, "" for the root
    char *base; // file name without .n / .x
    char *mod_ident; // NULL means there is no mod declaration
    bool active; // false when leading #!target excludes the current target
} scan_source_t;

static bool ident_is_valid(char *ident) {
    char first = ident ? ident[0] : '\0';
    return (first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z') || first == '_';
}

static bool ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

char *module_ident_join(char *package_name, char *module_path) {
    if (!module_path || strlen(module_path) == 0) {
        return package_name;
    }

    return str_connect_by(package_name, module_path, ".");
}

static uint64_t package_path_hash(char *path) {
    uint64_t hash = UINT64_C(1469598103934665603);
    for (unsigned char *p = (unsigned char *) path; *p; ++p) {
        hash ^= *p;
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

char *module_key_join(char *package_dir, char *module_path) {
    char canonical[PATH_MAX] = "";
    char *identity = realpath(package_dir, canonical) ? canonical : package_dir;
    char *package_key = dsprintf("__pkg_%016" PRIx64, package_path_hash(identity));
    return module_ident_join(package_key, module_path);
}

static void module_key_register(char *key, char *display) {
    if (!module_display_table) {
        module_display_table = table_new();
    }
    table_set(module_display_table, key, display);
}

char *module_keys_display(char *message) {
    char *result = strdup(message);
    if (!module_display_table) {
        return result;
    }

    for (int i = 0; i < module_display_table->capacity; ++i) {
        table_entry *entry = &module_display_table->entries[i];
        if (!entry->key) {
            continue;
        }
        result = str_replace(result, entry->key, entry->value);
    }
    return result;
}

char *module_source_rel_path(char *package_dir, char *source_path) {
    char *rel = str_replace(source_path, package_dir, "");
    rel = ltrim(rel, "/");
    str_replace_char(rel, '\\', '/');
    return rel;
}

/**
 * a nax source is either .n (normal mode) or .x (x mode)
 */
char *module_source_ext(char *filename) {
    if (ends_with(filename, SOURCE_EXT_N)) {
        return SOURCE_EXT_N;
    }
    if (ends_with(filename, SOURCE_EXT_X)) {
        return SOURCE_EXT_X;
    }
    return NULL;
}

bool module_unit_has_source_named(module_unit_t *unit, char *name) {
    char *expect_n = str_connect(name, SOURCE_EXT_N);
    char *expect_x = str_connect(name, SOURCE_EXT_X);

    for (int i = 0; i < unit->sources->count; ++i) {
        char *source = unit->sources->take[i];
        char *basename = strrchr(source, '/');
        basename = basename ? basename + 1 : source;

        if (str_equal(basename, expect_n) || str_equal(basename, expect_x)) {
            free(expect_n);
            free(expect_x);
            return true;
        }
    }

    free(expect_n);
    free(expect_x);
    return false;
}

static char *module_source_diag_path(char *package_dir, char *source_path) {
    // package dir maybe eqs /root
    char *parent = path_dir(package_dir);
    if (str_equal(parent, "") || str_equal(parent, "/")) {
        free(parent);
        return source_path;
    }

    char *rel = str_replace(source_path, parent, "");
    free(parent);
    rel = ltrim(rel, "/");
    str_replace_char(rel, '\\', '/');
    return rel;
}

static void header_advance(const char **p, int *line, int *col) {
    if (**p == '\n') {
        (*line)++;
        *col = 1;
    } else {
        (*col)++;
    }
    (*p)++;
}

static void header_skip_ws_and_comments(const char **p, const char *end, int *line, int *col) {
    while (*p < end) {
        if (**p == ' ' || **p == '\t' || **p == '\r' || **p == '\n') {
            header_advance(p, line, col);
            continue;
        }

        if (*p + 1 < end && (*p)[0] == '/' && (*p)[1] == '/') {
            header_advance(p, line, col);
            header_advance(p, line, col);
            while (*p < end && **p != '\n') {
                header_advance(p, line, col);
            }
            continue;
        }

        if (*p + 1 < end && (*p)[0] == '/' && (*p)[1] == '*') {
            header_advance(p, line, col);
            header_advance(p, line, col);
            while (*p < end && !(*p + 1 < end && (*p)[0] == '*' && (*p)[1] == '/')) {
                header_advance(p, line, col);
            }
            if (*p + 1 < end) {
                header_advance(p, line, col);
                header_advance(p, line, col);
            }
            continue;
        }

        break;
    }
}

/**
 * Skip spaces, tabs and single-line block comments. Returns false if a block comment spans a newline.
 */
static bool header_skip_inline_ws(const char **p, const char *end, int *line, int *col) {
    while (*p < end) {
        if (**p == ' ' || **p == '\t' || **p == '\r') {
            header_advance(p, line, col);
            continue;
        }

        if (*p + 1 < end && (*p)[0] == '/' && (*p)[1] == '*') {
            header_advance(p, line, col);
            header_advance(p, line, col);
            while (*p < end && !(*p + 1 < end && (*p)[0] == '*' && (*p)[1] == '/')) {
                if (**p == '\n') {
                    return false;
                }
                header_advance(p, line, col);
            }
            if (*p + 1 >= end) {
                return false;
            }
            header_advance(p, line, col);
            header_advance(p, line, col);
            continue;
        }

        break;
    }

    return true;
}

static bool header_eval_target_line(char *diag_path, const char *p, const char *end, int line, int col) {
    bool match = false;

    while (true) {
        header_skip_inline_ws(&p, end, &line, &col);

        const char *name_start = p;
        int name_line = line;
        int name_col = col;
        while (p < end && ident_char(*p)) {
            header_advance(&p, &line, &col);
        }

        size_t len = (size_t) (p - name_start);
        char *name = NULL;
        if (len > 0) {
            name = mallocz(len + 1);
            memcpy(name, name_start, len);
        } else if (p < end) {
            name = mallocz(2);
            name[0] = *p;
        } else {
            name = strdup("");
        }

        bool item_match = false;
        bool known = len > 0 && target_item_eval(name, NULL, &item_match);
        if (!known) {
            dump_global_errorf(diag_path, name_line, name_col, "unknown target '%s'", name);
            free(name);
            return false;
        }
        free(name);

        match = match || item_match;

        header_skip_inline_ws(&p, end, &line, &col);
        if (p < end && *p == ',') {
            header_advance(&p, &line, &col);
            continue;
        }

        break;
    }

    header_skip_ws_and_comments(&p, end, &line, &col);
    if (p < end) {
        dump_global_errorf(diag_path, line, col, "unexpected token in #!target directive");
        return false;
    }

    return match;
}

/**
 * Read optional leading `#!target <t1>[, <t2> ...]` and optional leading `mod <ident>`.
 * Skips the UTF-8 BOM, blank lines and comments.
 * `#!target` applies to the whole file regardless of whether `mod` is present.
 */
static void module_source_read_header(char *source_path, char *diag_path, char **mod_ident_out, bool *active_out) {
    *mod_ident_out = NULL;
    *active_out = true;

    char *source = file_read(source_path);
    if (!source) {
        return;
    }
    if (!source_table) {
        source_table = table_new();
    }
    table_set(source_table, source_path, source);

    const char *p = source;
    const char *src_end = source + strlen(source);
    int line = 1;
    int col = 1;

    // UTF-8 BOM
    if (src_end - p >= 3 && (unsigned char) p[0] == 0xEF && (unsigned char) p[1] == 0xBB &&
        (unsigned char) p[2] == 0xBF) {
        p += 3;
    }

    header_skip_ws_and_comments(&p, src_end, &line, &col);

    // optional file-level #!target
    if (p + 1 < src_end && p[0] == '#' && p[1] == '!') {
        int label_line = line;
        int label_col = col;
        header_advance(&p, &line, &col); // #
        header_advance(&p, &line, &col); // !

        const char *label_start = p;
        while (p < src_end && ident_char(*p)) {
            header_advance(&p, &line, &col);
        }
        size_t label_len = (size_t) (p - label_start);
        char *label = mallocz(label_len + 1);
        memcpy(label, label_start, label_len);

        if (!str_equal(label, MACRO_TARGET)) {
            dump_global_errorf(diag_path, label_line, label_col, "unknown file label '%s'", label);
            free(label);
            *active_out = false;
            return;
        }
        free(label);

        const char *target_start = p;
        int target_line = line;
        int target_col = col;

        while (p < src_end && *p != '\n') {
            if (p + 1 < src_end && p[0] == '/' && p[1] == '/') {
                while (p < src_end && *p != '\n') {
                    header_advance(&p, &line, &col);
                }
                break;
            }
            if (p + 1 < src_end && p[0] == '/' && p[1] == '*') {
                header_advance(&p, &line, &col);
                header_advance(&p, &line, &col);
                while (p < src_end && !(p + 1 < src_end && p[0] == '*' && p[1] == '/')) {
                    header_advance(&p, &line, &col);
                }
                if (p + 1 < src_end) {
                    header_advance(&p, &line, &col);
                    header_advance(&p, &line, &col);
                }
                continue;
            }
            header_advance(&p, &line, &col);
        }

        *active_out = header_eval_target_line(diag_path, target_start, p, target_line, target_col);

        header_skip_ws_and_comments(&p, src_end, &line, &col);
        if (p + 1 < src_end && p[0] == '#' && p[1] == '!') {
            int next_line = line;
            int next_col = col;
            header_advance(&p, &line, &col);
            header_advance(&p, &line, &col);
            const char *next_start = p;
            while (p < src_end && ident_char(*p)) {
                header_advance(&p, &line, &col);
            }
            size_t next_len = (size_t) (p - next_start);
            char *next_label = mallocz(next_len + 1);
            memcpy(next_label, next_start, next_len);
            if (str_equal(next_label, MACRO_TARGET)) {
                dump_global_errorf(diag_path, next_line, next_col, "#!target redeclared");
            } else {
                dump_global_errorf(diag_path, next_line, next_col, "unknown file label '%s'", next_label);
            }
            free(next_label);
            *active_out = false;
            return;
        }
    }

    size_t mod_len = strlen(MOD_DECL_IDENT);
    if ((size_t) (src_end - p) < mod_len || strncmp(p, MOD_DECL_IDENT, mod_len) != 0) {
        return;
    }

    const char *cursor = p + mod_len;
    int cur_line = line;
    int cur_col = col + (int) mod_len;

    // mod must be followed by a space or tab, otherwise this is just an identifier starting with mod
    if (cursor >= src_end || (*cursor != ' ' && *cursor != '\t')) {
        return;
    }

    if (!header_skip_inline_ws(&cursor, src_end, &cur_line, &cur_col)) {
        return;
    }

    const char *ident_start = cursor;
    while (cursor < src_end && ident_char(*cursor)) {
        cursor++;
    }

    if (cursor == ident_start) {
        return;
    }

    size_t length = (size_t) (cursor - ident_start);
    char *mod_ident = mallocz(length + 1);
    memcpy(mod_ident, ident_start, length);
    *mod_ident_out = mod_ident;
}

bool module_source_is_active(char *source_path, char *diag_path) {
    char *mod_ident = NULL;
    bool active = true;
    module_source_read_header(source_path, diag_path, &mod_ident, &active);
    free(mod_ident);
    return active;
}

static int scan_source_compare(const void *a, const void *b) {
    return strcmp(*(char **) a, *(char **) b);
}

static int scan_item_compare(const void *a, const void *b) {
    scan_source_t *left = *(scan_source_t **) a;
    scan_source_t *right = *(scan_source_t **) b;
    return strcmp(left->path, right->path);
}

/**
 * Recursively scan the package directory, collecting every .n / .x file.
 * Stops at a nested package.toml, since a nested package owns a separate PackageInstanceId.
 */
static void package_scan_dir(package_unit_t *pu, slice_t *sources, table_t *visited_dirs, char *dir, char *rel_dir) {
    char canonical[PATH_MAX] = "";
    char *identity = realpath(dir, canonical) ? canonical : dir;
    if (table_exist(visited_dirs, identity)) {
        return;
    }
    table_set(visited_dirs, strdup(identity), (void *) 1);

    DIR *d = opendir(dir);
    if (!d) {
        return;
    }

    slice_t *entries = slice_new();
    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        if (str_equal(entry->d_name, ".") || str_equal(entry->d_name, "..")) {
            continue;
        }

        // hidden directories and files are not scanned
        if (entry->d_name[0] == '.') {
            continue;
        }

        slice_push(entries, strdup(entry->d_name));
    }
    closedir(d);

    // directory enumeration order must not affect the result, so sort before processing
    qsort(entries->take, (size_t) entries->count, sizeof(entries->take[0]), scan_source_compare);

    for (int i = 0; i < entries->count; ++i) {
        char *name = entries->take[i];
        char *full_path = path_join(strdup(dir), name);

        if (dir_exists(full_path)) {
            char *nested_conf = path_join(strdup(full_path), PACKAGE_TOML);
            bool nested_package = file_exists(nested_conf);
            free(nested_conf);

            if (nested_package) {
                continue;
            }

            char *child_rel = strlen(rel_dir) == 0 ? strdup(name) : path_join(strdup(rel_dir), name);
            package_scan_dir(pu, sources, visited_dirs, full_path, child_rel);
            continue;
        }

        char *ext = module_source_ext(name);
        if (!ext) {
            continue;
        }

        char *base = strdup(name);
        base[strlen(base) - 2] = '\0'; // strip .n / .x, both are two chars

        char *diag_path = module_source_diag_path(pu->package_dir, full_path);
        char *suffix = strrchr(base, '.');
        bool match;
        if (suffix && target_item_eval(suffix + 1, NULL, &match)) {
            dump_global_errorf(diag_path, 1, 1,
                               "a file name does not choose a target, rename the file and begin it with '#!target %s'",
                               suffix + 1);
        }

        scan_source_t *src = NEW(scan_source_t);
        src->path = full_path;
        src->rel_dir = rel_dir;
        src->base = base;
        module_source_read_header(full_path, diag_path, &src->mod_ident, &src->active);

        slice_push(sources, src);
    }
}

/**
 * Check that a source's mod declaration matches its expected name
 */
static void package_check_mod_ident(package_unit_t *pu, scan_source_t *src) {
    if (!src->mod_ident) {
        return;
    }

    char *rel_path = module_source_diag_path(pu->package_dir, src->path);

    if (!ident_is_valid(src->mod_ident)) {
        dump_global_errorf(rel_path, 1, 1, "'mod %s' is not a valid identifier", src->mod_ident);
        return;
    }

    if (strlen(src->rel_dir) == 0) {
        // package root, checked against package.toml name, independent of the physical directory name
        if (!str_equal(src->mod_ident, pu->package_name)) {
            dump_global_errorf(rel_path, 1, 1,
                               "'mod %s' does not match package name '%s', use 'mod %s'",
                               src->mod_ident, pu->package_name, pu->package_name);
        }
        return;
    }

    // a normal subdirectory, checked against the current directory basename
    char *dir_name = strrchr(src->rel_dir, '/');
    dir_name = dir_name ? dir_name + 1 : src->rel_dir;

    if (!str_equal(src->mod_ident, dir_name)) {
        dump_global_errorf(rel_path, 1, 1, "'mod %s' does not match directory '%s', use 'mod %s'",
                           src->mod_ident, dir_name, dir_name);
    }
}

static bool package_source_is_dir_entry(package_unit_t *pu, scan_source_t *src) {
    if (strlen(src->rel_dir) == 0) {
        return str_equal(src->base, pu->package_name);
    }

    char *dir_name = strrchr(src->rel_dir, '/');
    dir_name = dir_name ? dir_name + 1 : src->rel_dir;
    return str_equal(src->base, dir_name);
}

static char *module_unit_layout_desc(package_unit_t *pu, module_unit_t *unit) {
    char *first = unit->sources->count > 0 ? module_source_diag_path(pu->package_dir, unit->sources->take[0]) : "?";
    return dsprintf("%s (%s)", first, unit->is_dir_module ? "part of directory module" : "standalone file module");
}

static void package_unit_build(package_unit_t *pu) {
    table_t *visited_dirs = table_new();
    table_t *dir_mod_parts = table_new(); // module_path -> (void*) 1 when any part declares `mod`
    slice_t *sources = slice_new();

    package_scan_dir(pu, sources, visited_dirs, pu->package_dir, "");

    // sources are processed in path order so the result is independent of directory enumeration order
    qsort(sources->take, (size_t) sources->count, sizeof(sources->take[0]), scan_item_compare);

    for (int i = 0; i < sources->count; ++i) {
        scan_source_t *src = sources->take[i];

        table_set(pu->source_all, src->path, (void *) 1);

        // an inactive file's body is not built, but its mod header still has to be checked
        package_check_mod_ident(pu, src);

        bool is_dir_entry = package_source_is_dir_entry(pu, src);
        char *module_path;
        bool is_dir_module;
        if (src->mod_ident || is_dir_entry) {
            module_path = str_replace(strdup(src->rel_dir), "/", ".");
            is_dir_module = true;
            if (src->mod_ident) {
                table_set(dir_mod_parts, module_path, (void *) 1);
            }
        } else {
            module_path = strlen(src->rel_dir) == 0
                                  ? strdup(src->base)
                                  : str_connect_by(str_replace(strdup(src->rel_dir), "/", "."), src->base, ".");
            is_dir_module = false;
        }

        if (!src->active) {
            table_set(pu->inactive_index, module_path, src->path);
            continue;
        }

        module_unit_t *unit = table_get(pu->module_index, module_path);
        if (unit) {
            // only an identical full ModuleId is a conflict; a file module and a directory module sharing a name is one
            if (!unit->is_dir_module || !is_dir_module) {
                module_unit_t *conflict = NEW(module_unit_t);
                conflict->module_path = module_path;
                conflict->module_ident = module_ident_join(pu->package_name, module_path);
                conflict->module_key = module_key_join(pu->package_dir, module_path);
                module_key_register(conflict->module_key, conflict->module_ident);
                conflict->mod_ident = src->mod_ident;
                conflict->canonical_path = is_dir_entry ? src->path : NULL;
                conflict->is_dir_module = is_dir_module;
                conflict->sources = slice_new();
                slice_push(conflict->sources, src->path);

                char *rel_path = module_source_diag_path(pu->package_dir, src->path);
                dump_global_errorf(rel_path, 1, 1, "module %s is defined by two layouts: %s and %s",
                                   conflict->module_ident, module_unit_layout_desc(pu, unit),
                                   module_unit_layout_desc(pu, conflict));
                continue;
            }

            slice_push(unit->sources, src->path);
            if (is_dir_entry) {
                unit->canonical_path = src->path;
                unit->mod_ident = src->mod_ident;
            }
            table_set(pu->source_index, src->path, unit);
            continue;
        }

        unit = NEW(module_unit_t);
        unit->module_path = module_path;
        unit->module_ident = module_ident_join(pu->package_name, module_path);
        unit->module_key = module_key_join(pu->package_dir, module_path);
        module_key_register(unit->module_key, unit->module_ident);
        unit->mod_ident = src->mod_ident;
        unit->canonical_path = is_dir_entry ? src->path : NULL;
        unit->is_dir_module = is_dir_module;
        unit->sources = slice_new();
        unit->package_dir = pu->package_dir;
        unit->package_conf = pu->package_conf;
        slice_push(unit->sources, src->path);

        table_set(pu->module_index, module_path, unit);
        table_set(pu->source_index, src->path, unit);
        slice_push(pu->units, unit);
    }

    // A directory-named module is anchored by <directory>/<directory>.n. Only that single-file
    // form may omit mod; a package-root module and every multi-file directory module require it.
    for (int i = 0; i < pu->units->count; ++i) {
        module_unit_t *unit = pu->units->take[i];
        if (unit->is_dir_module) {
            char *last_dot = strrchr(unit->module_path, '.');
            char *expected = strlen(unit->module_path) == 0 ? pu->package_name
                             : last_dot                     ? last_dot + 1
                                                            : unit->module_path;

            if (!unit->canonical_path) {
                char *rel_path = module_source_diag_path(pu->package_dir, unit->sources->take[0]);
                dump_global_errorf(rel_path, 1, 1,
                                   "directory module %s must have entry '%s.n' declaring 'mod %s'",
                                   unit->module_ident, expected, expected);
            }

            bool multi_part = unit->sources->count > 1 || table_exist(dir_mod_parts, unit->module_path);
            if ((strlen(unit->module_path) == 0 || multi_part) && !unit->mod_ident) {
                char *rel_path = module_source_diag_path(pu->package_dir, unit->canonical_path);
                dump_global_errorf(rel_path, 1, 1, "module %s requires 'mod %s' in '%s.n'",
                                   unit->module_ident, expected, expected);
            }
        }

        // source parts within a module are sorted by in-package relative path in UTF-8 byte order
        qsort(unit->sources->take, (size_t) unit->sources->count, sizeof(unit->sources->take[0]),
              scan_source_compare);
    }
}

void package_unit_reset() {
    package_unit_table = NULL;
    module_display_table = NULL;
    source_table = NULL;
}

char *module_source_read(char *source_path) {
    char *source = source_table ? table_get(source_table, source_path) : NULL;
    return source ? source : file_read(source_path);
}

package_unit_t *package_unit_load(char *package_dir, toml_table_t *package_conf) {
    assert(package_dir);

    if (!package_unit_table) {
        package_unit_table = table_new();
    }

    package_unit_t *pu = table_get(package_unit_table, package_dir);
    if (pu) {
        return pu;
    }

    assertf(package_conf, "package.toml not found in '%s'", package_dir);

    toml_datum_t name = toml_string_in(package_conf, "name");
    assertf(name.ok, "package.toml in '%s' must have a 'name' field", package_dir);

    pu = NEW(package_unit_t);
    pu->package_dir = package_dir;
    pu->package_name = name.u.s;
    pu->package_conf = package_conf;
    pu->module_index = table_new();
    pu->source_index = table_new();
    pu->source_all = table_new();
    pu->inactive_index = table_new();
    pu->units = slice_new();

    // register before building to avoid recursively loading the same package
    table_set(package_unit_table, package_dir, pu);

    package_unit_build(pu);

    return pu;
}

module_unit_t *package_unit_find_module(package_unit_t *pu, char *module_path) {
    return table_get(pu->module_index, module_path);
}

module_unit_t *package_unit_find_source(package_unit_t *pu, char *source_path) {
    if (!source_path) {
        return NULL;
    }
    return table_get(pu->source_index, source_path);
}

bool package_unit_source_exists(package_unit_t *pu, char *source_path) {
    if (!source_path) {
        return false;
    }
    return table_exist(pu->source_all, source_path);
}
