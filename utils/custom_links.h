#ifndef NAX_CUSTOM_LINKS_H
#define NAX_CUSTOM_LINKS_H

#include "ct_list.h"
#include "src/types.h"
#include "type.h"
#include "utils/sc_map.h"

/**
 * 这里存储了 nax 所有全局变量
 */
typedef struct {
    // base 一定要放在第一个位置，这关乎到能否争取进行重定位
    addr_t base; // data 中的数据对应的虚拟内存中的地址(通常在 .data section 中)
    int64_t size;
    int64_t hash;
} symdef_t;

// Every compiled fn has one, for a panic to tell the file and for the gc to know a return address by.
typedef struct {
    int32_t base; // from rt_fndef_data to the code, FNDEF_BASE: known to the linker, nothing is left for the start
    uint32_t size; // 这里的 size 是 fn 编译成二进制后占用的空间的大小
    uint32_t name_offset;
    uint32_t relpath_offset; // 文件路径
} fndef_t;

// The frame of the fn with the same index, for the gc and for a backtrace. They are at rt_fnframe_offset in rt_data, and
// only in a program with .n code, ct_has_fn.
typedef struct {
    uint32_t stack_size; // 基于当前函数 frame 占用的栈的大小(主要包括 args 和 locals，不包括 prev rbp 和 return addr)
    uint32_t gc_bits_offset; // uint64_t gc_bits_size = calc_gc_bits_size(f->stack_size, POINTER_SIZE);
    uint32_t line;
    uint32_t column;
} fnframe_t;

typedef struct {
    uint64_t offset; // 从 fn label 开始计算的 offset (跳过当前 call)
    uint64_t line; // line
    uint64_t column; // column
    void *data; // fn_base 对应的 fn_name, 只占用 8byte 的地址数据, collect 收集完成时会被替换成 fndef list 中对应的 index
} caller_t;


// gc 基于此进行全部符号的遍历
// 连接器传输到 runtime 中的符号数据
#define SYMBOL_STRTABLE_DATA "rt_strtable_data"

#define SYMBOL_DATA "rt_data"

#define SYMBOL_SYMDEF_COUNT "rt_symdef_count"
#define SYMBOL_SYMDEF_DATA "rt_symdef_data"

#define SYMBOL_FNDEF_COUNT "rt_fndef_count"
#define SYMBOL_FNDEF_DATA "rt_fndef_data"
#define SYMBOL_FNFRAME_OFFSET "rt_fnframe_offset"

#define SYMBOL_CALLER_COUNT "rt_caller_count"
#define SYMBOL_CALLER_DATA "rt_caller_data"

#define SYMBOL_RTYPE_COUNT "rt_rtype_count"
#define SYMBOL_RTYPE_DATA "rt_rtype_data"
#define SYMBOL_RTYPE_SLOTS_OFFSET "rt_rtype_slots_offset"
#define SYMBOL_RTYPE_SLOTS_CAP "rt_rtype_slots_cap"

#define SYMBOL_ERRSET_COUNT "rt_errset_count"
#define SYMBOL_ERRSET_OFFSET "rt_errset_offset"
#define SYMBOL_MAIN_IS_FN "main_is_fn"
#define SYMBOL_RUN_MAIN "rt_run_main"


extern addr_t rt_fn_main_base;

extern char rt_strtable_data; // Put the symbol through the linker
extern char *rt_strtable_ptr;

#define STRTABLE(_offset) (rt_strtable_ptr + _offset)

extern uint8_t rt_data;
extern uint8_t *rt_data_ptr;

#define RTDATA(_offset) (rt_data_ptr + _offset)

extern uint64_t rt_symdef_count;
extern symdef_t rt_symdef_data; // &rt_symdef_data 指向 .data.symdef section 所在地址
extern symdef_t *rt_symdef_ptr;

extern uint64_t rt_fndef_count;
extern fndef_t rt_fndef_data;
extern fndef_t *rt_fndef_ptr;
extern uint64_t rt_fnframe_offset;

#define FNDEF_BASE(_fn) ((addr_t) &rt_fndef_data + (int64_t) (_fn)->base)
#define FNDEF_FRAME(_fn) (&((fnframe_t *) RTDATA(rt_fnframe_offset))[(_fn) - &rt_fndef_data])

extern uint64_t rt_caller_count;
extern caller_t rt_caller_data; // caller_reader_t reads it

extern uint64_t rt_rtype_count;
extern rtype_t rt_rtype_data[];

// the table that finds a type by its hash, in rt_data: ct_rtype_slots as the compiler leaves it
extern uint64_t rt_rtype_slots_offset;
extern uint64_t rt_rtype_slots_cap;

// the errset table in rt_data: for each errset, id 1 first, the strtable offsets of its display name and
// its message
extern uint64_t rt_errset_count;
extern uint64_t rt_errset_offset;

#define ERRSET_NAME(_id) STRTABLE(((uint64_t *) RTDATA(rt_errset_offset))[((_id) - 1) * 2])
#define ERRSET_MSG(_id) STRTABLE(((uint64_t *) RTDATA(rt_errset_offset))[((_id) - 1) * 2 + 1])

// - strtable
extern uint64_t ct_strtable_len;
extern uint64_t ct_strtable_cap;
extern char *ct_strtable_data;
extern struct sc_map_s64 ct_startable_map;

// - data
extern uint64_t ct_data_len;
extern uint64_t ct_data_cap;
extern uint8_t *ct_data;

#define CTDATA(_offset) (ct_data + _offset)

// - symdef
extern uint64_t ct_symdef_size; // 数量
extern uint8_t *ct_symdef_data; // 序列化后的 data 大小
extern uint64_t ct_symdef_count;
extern symdef_t *ct_symdef_list;

// - fndef
extern uint64_t ct_fndef_size;
extern uint8_t *ct_fndef_data;
extern uint64_t ct_fndef_count;
extern fndef_t *ct_fndef_list;
extern uint64_t ct_fnframe_offset;

// Whether the program has code from a .n file. Only that code takes memory from the gc, has its frames scanned and
// reflects, so without any the program carries neither the frames of its fns, nor their names, nor the globals, nor what
// its types are made of.
extern bool ct_has_fn;

// - caller
extern uint8_t *ct_caller_data;
extern uint64_t ct_caller_size;
extern list_t *ct_caller_list;

// - rtype
extern uint64_t ct_rtype_count; // 从 list 中提取而来
extern uint8_t *ct_rtype_data;
extern uint64_t ct_rtype_size; // rtype + gc_bits + element_kinds 的总数据量大小, sh_size 预申请需要该值，已经在 reflect_type 时计算完毕
extern list_t *ct_rtype_list;
// open addressing by hash: the index in ct_rtype_list + 1, 0 is free. A lookup writes nothing, threads can look types
// up at the same time as long as none is registered
extern uint32_t *ct_rtype_slots;
extern uint64_t ct_rtype_slots_cap; // a power of two
extern uint64_t ct_rtype_slots_offset; // in ct_data, once the program is compiled
extern bool ct_rtype_frozen; // the threads of the backend run: every type they need is registered
extern atomic_bool *ct_rtype_used; // for each index in ct_rtype_list, whether the program carries the type, ct_rtype_use
extern slice_t *ct_rtype_used_early; // hashes in use before their type is registered
extern pthread_mutex_t ct_rtype_used_early_lock;

// - errset
extern slice_t *ct_errset_names; // display names, the errset with id i + 1 at index i
extern slice_t *ct_errset_msgs; // messages, at the index of the name

static inline uint8_t *fndefs_serialize() {
    return (uint8_t *) ct_fndef_list;
}


// 由于不包含 gc_bits，所以可以直接使用 ct_symdef_list 生成 symdef_data
static inline uint8_t *symdefs_serialize() {
    return (uint8_t *) ct_symdef_list;
}


// The callers in the binary: a few bytes each, as the line tables of Go and DWARF are, for a program has 25000 of them
// and only a panic reads them, once, from the first on. Each is told as the steps from the one before it: the offset in
// its fn with a bit that a fn begins (then by how many fns on), the line, and the column with a bit that the file it was
// inlined from follows.
typedef struct {
    const uint8_t *at;
    uint64_t fn; // index of the fndef
    uint64_t offset; // of the return address in the fn
    uint64_t line;
    uint64_t column;
    uint64_t path; // strtable offset + 1 of the file inlined from, or 0
} caller_reader_t;

static inline uint8_t *caller_put(uint8_t *p, uint64_t v) {
    while (v >= 0x80) {
        *p++ = (uint8_t) (v | 0x80);
        v >>= 7;
    }
    *p++ = (uint8_t) v;
    return p;
}

static inline uint8_t *caller_put_step(uint8_t *p, uint64_t from, uint64_t to) {
    int64_t step = (int64_t) (to - from);
    return caller_put(p, ((uint64_t) step << 1) ^ (uint64_t) (step >> 63));
}

static inline uint64_t caller_take(caller_reader_t *r) {
    uint64_t v = 0;
    int shift = 0;
    uint8_t byte;
    do {
        byte = *r->at++;
        v |= (uint64_t) (byte & 0x7f) << shift;
        shift += 7;
    } while (byte & 0x80);
    return v;
}

static inline uint64_t caller_take_step(caller_reader_t *r, uint64_t from) {
    uint64_t v = caller_take(r);
    return from + ((v >> 1) ^ (0 - (v & 1)));
}

static inline void caller_next(caller_reader_t *r) {
    uint64_t offset = caller_take(r);
    if (offset & 1) {
        r->fn = caller_take_step(r, r->fn);
        r->offset = 0;
    }
    r->offset += offset >> 1;
    r->line = caller_take_step(r, r->line);
    uint64_t column = caller_take(r);
    r->column = column >> 1;
    r->path = column & 1 ? caller_take(r) : 0;
}

static inline uint8_t *callers_serialize() {
    // five numbers of at most ten bytes
    uint8_t *data = mallocz((uint64_t) ct_caller_list->length * 50 + 1);
    uint8_t *p = data;
    uint64_t fn = 0;
    uint64_t offset = 0;
    uint64_t line = 0;
    for (int i = 0; i < ct_caller_list->length; i++) {
        caller_t *caller = ct_list_value(ct_caller_list, i);
        assert(caller->data);
        uint64_t in = ((closure_t *) caller->data)->rt_fndef_index;
        bool begins = in != fn || caller->offset < offset;
        p = caller_put(p, (begins ? caller->offset : caller->offset - offset) << 1 | begins);
        if (begins) p = caller_put_step(p, fn, in);
        p = caller_put_step(p, line, caller->line);
        uint64_t column = caller->column & 0xFFFFFFFFULL;
        uint64_t path = caller->column >> 32;
        p = caller_put(p, column << 1 | (path != 0));
        if (path) p = caller_put(p, path);
        fn = in;
        offset = caller->offset;
        line = caller->line;
    }
    ct_caller_size = (uint64_t) (p - data);
    return data;
}

/**
 * 将 reflect_types 进行序列化,序列化后的 byte 总数就是 ct_rtype_size
 * @return
 */
static uint8_t *rtypes_serialize() {
    // 按 count 进行一次序列化，然后将 gc_bits 按顺序追加
    // 计算 ct_reflect_type
    uint8_t *data = mallocz(ct_rtype_size);

    // rtypes 整体一次性移动到 data 中，随后再慢慢移动 gc_bits
    uint64_t size = ct_rtype_list->length * sizeof(rtype_t);
    memmove(data, ct_rtype_list->take, size);

    return data;
}

static inline uint64_t strtable_put(char *str) {
    // 首次初始化检查
    if (ct_strtable_cap == 0) {
        // 初始化字符串表数据
        ct_strtable_cap = 1024; // 初始容量
        ct_strtable_data = mallocz(ct_strtable_cap);
        ct_strtable_len = 0;

        sc_map_init_s64(&ct_startable_map, 0, 0);
    }

    // 使用 strstr 检查字符串是否已存在
    uint64_t offset = sc_map_get_s64(&ct_startable_map, str);
    if (sc_map_found(&ct_startable_map)) {
        return offset;
    }

    // 计算字符串长度（包括 \0 分隔符）
    uint64_t str_len = strlen(str) + 1;

    // 检查是否需要扩容
    if ((ct_strtable_len + str_len) > ct_strtable_cap) {
        // 需要扩容
        while (ct_strtable_len + str_len > ct_strtable_cap) {
            ct_strtable_cap *= 2;
        }

        ct_strtable_data = (char *) realloc(ct_strtable_data, ct_strtable_cap);
    }

    // 记录当前偏移量
    offset = ct_strtable_len;

    // 复制字符串到字符串表（包括 \0）
    memcpy(ct_strtable_data + offset, str, str_len);

    // 更新字符串表长度
    ct_strtable_len += str_len;

    // map 只保存 key 指针，str 可能是临时的，所以存一份拷贝
    sc_map_put_s64(&ct_startable_map, strdup(str), offset);

    return offset;
}

static inline uint64_t data_put(uint8_t *data, uint64_t len) {
    if (ct_data == NULL) {
        ct_data_cap = 1024;
        ct_data = mallocz(ct_data_cap);
        ct_data_len = 0;
    }

    uint64_t offset = align_up(ct_data_len, POINTER_SIZE);
    uint64_t required_size = offset + len;

    // 检查是否需要扩容
    if (required_size > ct_data_cap) {
        // 需要扩容
        while (required_size > ct_data_cap) {
            ct_data_cap *= 2;
        }
        ct_data = realloc(ct_data, ct_data_cap);
        assert(ct_data);
    }

    // Keep following 64-bit metadata aligned, including padding left by realloc.
    memset(ct_data + ct_data_len, 0, offset - ct_data_len);

    // 复制数据到数据区
    if (data) {
        memcpy(ct_data + offset, data, len);
    } else {
        memset(ct_data + offset, 0, len);
    }

    // 更新数据长度
    ct_data_len = required_size;

    return offset;
}

// Puts the errset table into the data section and returns its offset there.
static inline uint64_t errsets_put() {
    uint64_t offset = data_put(NULL, ct_errset_names->count * 2 * sizeof(uint64_t));
    for (int i = 0; i < ct_errset_names->count; ++i) {
        ((uint64_t *) CTDATA(offset))[i * 2] = strtable_put(ct_errset_names->take[i]);
        ((uint64_t *) CTDATA(offset))[i * 2 + 1] = strtable_put(ct_errset_msgs->take[i]);
    }
    return offset;
}


/**
 * 内联后，调用点之外的 op 仍需报告其「原始」源码位置（panic 文件名:行:列）。
 * lir_op_t.column 是 int：普通 op 存原始列；内联产生的 op 把 callee 的文件编号打包进去。
 *
 *   bit30 = 1 : 打包格式  bits[12..29] = 文件编号（1-based，指向 ct_inline_paths），bits[0..11] = 列（截断到 4095）
 *   bit30 = 0 : 原始列
 *
 * caller_t.column 的高 32 位 = (path strtable offset + 1)，为 0 表示沿用 fndef 的 relpath。
 */
#define LIR_COL_PACKED (1 << 30)
#define LIR_COL_MASK 0xFFF
#define LIR_FILE_MAX 0x3FFFF

extern slice_t *ct_inline_paths;

static inline int lir_col(int column) {
    return (column & LIR_COL_PACKED) ? (column & LIR_COL_MASK) : column;
}

static inline int lir_col_file(int column) {
    return (column & LIR_COL_PACKED) ? ((column >> 12) & LIR_FILE_MAX) : 0;
}

static inline int lir_col_pack(int column, int file) {
    if (file <= 0 || file > LIR_FILE_MAX) {
        return column;
    }
    int c = lir_col(column);
    if (c > LIR_COL_MASK) {
        c = LIR_COL_MASK;
    }
    return LIR_COL_PACKED | (file << 12) | c;
}

// 登记 rel_path，返回 1-based 编号
int inline_path_index(char *rel_path);

// 生成 caller_t.column: 低 32 位列，高 32 位路径
static inline uint64_t caller_column_encode(int column) {
    int file = lir_col_file(column);
    uint64_t col = (uint64_t) (uint32_t) lir_col(column);
    if (file > 0) {
        col |= (strtable_put(ct_inline_paths->take[file - 1]) + 1) << 32;
    }
    return col;
}

// a call at offset (the end of its instruction) in the code of c
static inline void closure_call_site(closure_t *c, uint64_t offset, int line, int column) {
    if (!c->call_sites) {
        c->call_sites = ct_list_new(sizeof(call_site_t));
    }
    call_site_t site = {.offset = offset, .line = line, .column = column};
    ct_list_push(c->call_sites, &site);
}

// The call sites of the closures go into the table of callers, once all modules are assembled: in the order of the
// closures
static inline void callers_collect(slice_t *closures) {
    SLICE_FOR(closures) {
        closure_t *c = SLICE_VALUE(closures);
        for (int i = 0; c->call_sites && i < c->call_sites->length; ++i) {
            call_site_t *site = ct_list_value(c->call_sites, i);
            caller_t caller = {
                    .data = c,
                    .offset = site->offset,
                    .line = site->line,
                    .column = caller_column_encode(site->column),
            };
            ct_list_push(ct_caller_list, &caller);
        }
    }
}

#endif //NAX_CUSTOM_LINKS_H
