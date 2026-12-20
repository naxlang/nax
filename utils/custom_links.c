#include "custom_links.h"

#include <stdlib.h>
#include <string.h>

char *rt_strtable_ptr = NULL;

uint8_t *rt_data_ptr = NULL;

symdef_t *rt_symdef_ptr = NULL;

fndef_t *rt_fndef_ptr = NULL;

caller_t *rt_caller_ptr = NULL;

struct sc_map_64v rt_caller_map;

// - strtable
uint64_t ct_strtable_len = 0;
uint64_t ct_strtable_cap = 0;
char *ct_strtable_data = NULL;
struct sc_map_s64 ct_startable_map;

// - inline paths
char **ct_inline_paths = NULL;
int ct_inline_paths_count = 0;
int ct_inline_paths_cap = 0;

int inline_path_index(char *rel_path) {
    for (int i = 0; i < ct_inline_paths_count; ++i) {
        if (strcmp(ct_inline_paths[i], rel_path) == 0) {
            return i + 1;
        }
    }
    if (ct_inline_paths_count == ct_inline_paths_cap) {
        ct_inline_paths_cap = ct_inline_paths_cap ? ct_inline_paths_cap * 2 : 16;
        ct_inline_paths = realloc(ct_inline_paths, sizeof(char *) * ct_inline_paths_cap);
    }
    ct_inline_paths[ct_inline_paths_count++] = strdup(rel_path);
    return ct_inline_paths_count;
}

// - data
uint64_t ct_data_len = 0;
uint64_t ct_data_cap = 0;
uint8_t *ct_data = NULL;


// - symdef
uint64_t ct_symdef_size = 0; // 数量
uint8_t *ct_symdef_data = 0; // 序列化后的 data 大小
uint64_t ct_symdef_count = 0;
symdef_t *ct_symdef_list = 0;

// - fndef
uint64_t ct_fndef_size = 0;
uint8_t *ct_fndef_data = NULL;
uint64_t ct_fndef_count = 0;
fndef_t *ct_fndef_list = NULL;

// - caller 编译时处理, 所有的 caller 在注册到 caller list 中即可
uint8_t *ct_caller_data = NULL;
list_t *ct_caller_list = NULL;

// - rtype
uint64_t ct_rtype_count = 0; // 从 list 中提取而来
uint8_t *ct_rtype_data = NULL;
uint64_t ct_rtype_size = 0; // rtype + gc_bits + element_kinds 的总数据量大小, sh_size 预申请需要该值，已经在 reflect_type 时计算完毕
list_t *ct_rtype_list = NULL;
table_t *ct_rtype_table = NULL; // 避免 rtype_vec 重复写入

// - errset
slice_t *ct_errset_names = NULL;
slice_t *ct_errset_msgs = NULL;
