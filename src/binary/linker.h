#ifndef NAX_LINKER_H
#define NAX_LINKER_H

/**
 * 包含 loader 和 linker 两部分
 */
#include "src/binary/elf/elf.h"
#include "src/binary/mach/mach.h"
#include "src/build/config.h"
#include "src/lir.h"
#include "src/symbol/symbol.h"
#include "src/types.h"
#include "utils/custom_links.h"
#include "utils/slice.h"
#include "utils/table.h"
#include <stdint.h>
#include <stdlib.h>

#define CONFIG_NEW_MACHO 1

#define SEC_TACK(_sh_index) ((section_t *) ctx->sections->take[_sh_index])

#define SEC_START(_type, _section) ((_type *) _section->data)

#define SEC_END(_type, _section) ((_type *) (_section->data + _section->data_count))

#define addr_t uint64_t

#define REL_SECTION_FMT ".rela%s"


/* Whether to generate a GOT/PLT entry and when. NO_GOTPLT_ENTRY is first so
   that unknown relocation don't create a GOT or PLT entry */
enum gotplt_entry {
    NO_GOTPLT_ENTRY = 0, /* never generate (eg. GLOB_DAT & JMP_SLOT relocs) */
    BUILD_GOT_ONLY = 1, /* only build GOT (eg. TPOFF relocs) */
    AUTO_GOTPLT_ENTRY = 2, /* generate if sym is UNDEF */
    ALWAYS_GOTPLT_ENTRY = 3 /* always generate (eg. PLTOFF relocs) */
};

/* relocation type for 32 bit data relocation */
#define R_DATA_32 R_X86_64_32S
#define R_DATA_PTR R_X86_64_64
#define R_JMP_SLOT R_X86_64_JUMP_SLOT
#define R_GLOB_DAT R_X86_64_GLOB_DAT
#define R_COPY R_X86_64_COPY
#define R_RELATIVE R_X86_64_RELATIVE


/* special flag to indicate that the section should not be linked to the other ones */
#define SHF_PRIVATE 0x80000000
/* section is dynsymtab_section */
#define SHF_DYNSYM 0x40000000

#define ST_ASM_SET 0x04

#define ARMAG "!<arch>\012" /* For COFF and a.out archives */
#define ARFMAG "`\n"

typedef struct {
    char ar_name[16]; /* name of this member */
    char ar_date[12]; /* file mtime */
    char ar_uid[6]; /* owner uid; printed as decimal */
    char ar_gid[6]; /* owner gid; printed as decimal */
    char ar_mode[8]; /* file mode, printed as octal   */
    char ar_size[10]; /* file size, printed as decimal */
    char ar_fmag[2]; /* should contain ARFMAG */
} archive_header_t;


typedef struct {
    section_t *section; // 引用全局 section
    uint64_t offset;
    bool is_new; // 是否为当前 object file 中第一次定义的 section
    bool link_once;
} local_section_t;

/**
 * 加载归档文件
 * @param ctx
 */
void load_archive(elf_context_t *ctx, int fd);

/**
 * 加载可重定位目标文件文件到全局 section 中
 */
void load_object_file(elf_context_t *ctx, int fd, uint64_t file_offset);

/**
 * 从文件中加载数据到 section data 中
 * @param l
 */
void *elf_file_load_data(int fd, uint64_t offset, uint64_t size);


section_t *elf_section_new(elf_context_t *ctx, char *name, uint64_t sh_type, uint64_t sh_flags);

/**
 * 全局 section data 写入点
 * size 位需要写入的数据的长度
 * @return
 */
void *section_ptr_add(section_t *section, addr_t size);

/**
 * data_count forward
 * @return
 */
size_t elf_section_data_forward(section_t *section, addr_t size, uint64_t align);

void elf_section_realloc(section_t *section, uint64_t new_size);

uint64_t elf_set_sym(elf_context_t *ctx, Elf64_Sym *sym, char *name);

uint64_t elf_put_sym(section_t *symtab_section, table_t *symtab_hash, Elf64_Sym *sym, char *name);

uint64_t elf_put_str(section_t *s, char *str);

uint64_t elf_put_data(section_t *s, uint8_t *data, uint64_t size);

uint64_t elf_put_data_aligned(section_t *s, uint8_t *data, uint64_t size, uint64_t alignment);

void elf_resolve_common_symbols(elf_context_t *ctx);

void elf_build_got_entries(elf_context_t *ctx, uint64_t got_sym_index);

Elf64_Rela *elf_put_relocate(elf_context_t *ctx, section_t *sym_section, section_t *apply_section,
                             uint64_t offset, int type, int sym_index, int64_t addend);

Elf64_Rela *
elf_put_rel_data(elf_context_t *ctx, section_t *apply_section, uint64_t rel_offset, char *name, uint64_t symbol_type,
                 int64_t addend);

/**
 * the four bytes at rel_offset become the distance from the start of apply_section's data to the symbol
 */
Elf64_Rela *
elf_put_rel_distance(elf_context_t *ctx, section_t *apply_section, uint64_t rel_offset, char *name, uint64_t symbol_type);

void elf_relocate_symbols(elf_context_t *ctx, section_t *sym_section);

void elf_relocate_sections(elf_context_t *ctx);

void elf_relocate_section(elf_context_t *ctx, section_t *apply_section, section_t *rel_section);

sym_attr_t *elf_get_sym_attr(elf_context_t *ctx, uint64_t sym_index, bool alloc);

uint64_t elf_get_sym_addr(elf_context_t *ctx, char *name, bool force);

Elf64_Sym *elf_find_sym(elf_context_t *ctx, char *name);

void elf_fill_got(elf_context_t *ctx);

void elf_fill_got_entry(elf_context_t *ctx, Elf64_Rela *rel);

int tidy_section_headers(elf_context_t *ctx);

void sort_symbols(elf_context_t *ctx, section_t *s);

elf_context_t *elf_context_new(char *output, uint8_t type);

void alloc_section_names(elf_context_t *ctx, bool is_obj);

uint64_t elf_put_global_symbol(elf_context_t *ctx, char *name, void *value, uint8_t value_size);

// the ident of a package member without the __pkg_%016x. of its package
static inline char *package_key_skip(char *ident) {
    size_t key = strlen("__pkg_") + 16;
    return strncmp(ident, "__pkg_", 6) == 0 && strlen(ident) > key && ident[key] == '.' ? ident + key + 1 : ident;
}

/**
 * 基于 symbol fn 生成基础的 fn list
 * The symbol SYMBOL_FNDEF_DATA stands at the start of the section the list goes to. COFF puts its relocations itself.
 */
static inline uint64_t collect_fndef_list(void *ctx) {
    ct_fndef_list = mallocz(symbol_fn_list->count * sizeof(fndef_t));

    uint64_t count = 0;
    fnframe_t *frames = mallocz(symbol_fn_list->count * sizeof(fnframe_t));

    int64_t mach_start = 0;
    if (BUILD_OS == OS_DARWIN) {
        mach_context_t *mach_ctx = ctx;
        mach_start = mach_put_sym(mach_ctx->symtab_command,
                                  &(struct nlist_64) {
                                          .n_type = N_SECT | N_EXT,
                                          .n_sect = mach_ctx->data_fndef_section->sh_index,
                                          .n_value = 0, // in section data offset
                                  },
                                  SYMBOL_FNDEF_DATA);
    }

    // a crash on Windows tells the names, everywhere else they are for people who look for a bug in the gc
    bool with_names = ct_has_fn || BUILD_OS == OS_WINDOWS;

    // - 遍历全局符号表中的所有 fn 数据就行了
    SLICE_FOR(symbol_fn_list) {
        symbol_t *s = SLICE_VALUE(symbol_fn_list);

        ast_fndef_t *fn = s->ast_value;
        closure_t *c = fn->closure;
        // builtin continue
        if (!c) {
            continue;
        }

        if (c->text_count == 0) {
            continue;
        }

        c->rt_fndef_index = count;

        uint64_t rel_offset = count * sizeof(fndef_t) + offsetof(fndef_t, base);
        fndef_t *f = &ct_fndef_list[count];

        assertf(c->stack_offset <= UINT32_MAX && c->text_count <= UINT32_MAX, "fn %s is too large", c->linkident);
        f->base = 0; // 等待符号重定位
        f->size = c->text_count; // 至少要等所有等 module 都 assembly 完成才能计算出 text_count
        f->name_offset = strtable_put(with_names ? package_key_skip(c->linkident) : "");
        f->relpath_offset = strtable_put(c->fndef->rel_path);

        if (ct_has_fn) {
            // stack_offset: native 的时候已经进行了 16byte 对齐了
            uint64_t gc_bits_size = calc_gc_bits_size(c->stack_offset, POINTER_SIZE);
            bitmap_grow_to(c->stack_gc_bits, gc_bits_size);
            assert(gc_bits_size <= c->stack_gc_bits->size);
            frames[count] = (fnframe_t) {
                    .stack_size = c->stack_offset,
                    .gc_bits_offset = data_put(c->stack_gc_bits->bits, gc_bits_size),
                    .line = c->fndef->line,
                    .column = c->fndef->column,
            };
        }

        if (BUILD_OS == OS_LINUX) {
            elf_context_t *elf_ctx = ctx;
            elf_put_rel_distance(ctx, elf_ctx->data_fndef_section, rel_offset, c->linkident, STT_FUNC);
        } else if (BUILD_OS == OS_DARWIN) {
            mach_context_t *mach_ctx = ctx;
            mach_put_rel_distance(ctx, mach_ctx->data_fndef_section, (int32_t) rel_offset, c->linkident, mach_start);
        }

        count++;
    }

    ct_fndef_count = count;
    if (ct_has_fn) ct_fnframe_offset = data_put((uint8_t *) frames, count * sizeof(fnframe_t));
    log_debug("[collect_fndef_list] count=%lu", ct_fndef_count);

    return count * sizeof(fndef_t);
}

// Whether the runtime has to know a global: the gc looks into each, and the start puts null into a union nothing is
// assigned to.
static inline bool symdef_needed(symbol_t *s) {
    if (s->is_local) return false;
    type_kind kind = ((ast_var_decl_t *) s->ast_value)->type.kind;
    return kind == TYPE_UNION || (ct_has_fn && kind != TYPE_RAW_STRING);
}

static inline uint64_t collect_symdef_list(void *ctx) {
    ct_symdef_list = mallocz((symbol_var_list->count + 1) * sizeof(symdef_t));
    uint64_t rel_offset = 0;
    uint64_t count = 0;
    SLICE_FOR(symbol_var_list) {
        symbol_t *s = SLICE_VALUE(symbol_var_list);
        if (!symdef_needed(s)) {
            continue;
        }

        ast_var_decl_t *var_decl = s->ast_value;
        symdef_t *symdef = &ct_symdef_list[count++];
        symdef->hash = type_hash(var_decl->type);
        symdef->size = var_decl->type.storage_size;
        symdef->base = 0; // 这里引用了全局符号表段地址

        // 注册重定位完成堆 base 的处理
        if (BUILD_OS == OS_LINUX) {
            elf_context_t *elf_ctx = ctx;
            elf_put_rel_data(ctx, elf_ctx->data_symdef_section, rel_offset, var_decl->ident, STT_OBJECT, 0);
        } else if (BUILD_OS == OS_DARWIN) {
            mach_context_t *mach_ctx = ctx;
            mach_put_rel_data(ctx, mach_ctx->data_symdef_section, rel_offset, var_decl->ident, N_UNDF | N_EXT);
        }

        rel_offset += sizeof(symdef_t);
    }
    ct_symdef_count = count;
    // SYMBOL_SYMDEF_DATA has to stand in a section, and one of nothing is not written
    uint64_t size = (count > 0 ? count : 1) * sizeof(symdef_t);
    log_debug("[collect_symdef_list] count=%lu, size=%ld", ct_symdef_count, size);

    return size;
}


#define START_LABEL "_start"

/**
 * 包含可重定位文件和可执行文件的输出
 */
void elf_output(elf_context_t *ctx);

/**
 * - 编译指令
 */
static inline void elf_file_format(elf_context_t *ctx) {
    alloc_section_names(ctx, 1);

    size_t file_offset = sizeof(Elf64_Ehdr);
    for (int sh_index = 1; sh_index < ctx->sections->count; ++sh_index) {
        section_t *s = SEC_TACK(sh_index);
        file_offset = (file_offset + 15) & -16;
        s->sh_offset = file_offset;
        if (s->sh_type != SHT_NOBITS) {
            file_offset += s->sh_size;
        }
    }
    ctx->file_offset = file_offset;
}


/**
 * 构造 elf 可执行文件结构,依旧是段结构数据
 */
void elf_exe_file_format(elf_context_t *ctx);

static void *linker_realloc(void *ptr, unsigned long size) {
    void *ptr1;
    if (size == 0) {
        free(ptr);
        ptr1 = NULL;
    } else {
        ptr1 = realloc(ptr, size);
        assertf(ptr1, "memory full");
    }
    return ptr1;
}

#endif //NAX_LINKER_H
