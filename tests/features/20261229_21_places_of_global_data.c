#include "src/build/build.h"
#include "tests/test.h"

#ifdef __DARWIN
#include "include/mach-o/loader.h"
#include "include/mach-o/nlist.h"

// Constants that hold addresses are not in __DATA, for dyld writes to their pages, and variables that start as zero have
// no bytes in the file: neither lies between data that nothing writes to.
static void check_segments(void) {
    FILE *f = fopen(BUILD_OUTPUT, "rb");
    assertf(f, "cannot open %s", BUILD_OUTPUT);
    fseek(f, 0, SEEK_END);
    size_t size = (size_t) ftell(f);
    rewind(f);
    uint8_t *image = mallocz(size);
    assert_true(fread(image, 1, size, f) == size);
    fclose(f);

    const struct mach_header_64 *header = (const struct mach_header_64 *) image;
    const struct section_64 *sections[256] = {NULL}; // by n_sect, from 1
    const struct symtab_command *symtab = NULL;
    int section_count = 0;
    const uint8_t *at = image + sizeof(*header);
    for (uint32_t i = 0; i < header->ncmds; ++i) {
        const struct load_command *command = (const struct load_command *) at;
        if (command->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *segment = (const struct segment_command_64 *) at;
            for (uint32_t j = 0; j < segment->nsects; ++j) {
                sections[++section_count] = (const struct section_64 *) (segment + 1) + j;
            }
        } else if (command->cmd == LC_SYMTAB) {
            symtab = (const struct symtab_command *) at;
        }
        at += command->cmdsize;
    }
    assert_true(symtab != NULL);

    int vtables = 0, run_main = 0, symdefs = 0, zeros = 0, literals = 0;
    const struct nlist_64 *symbols = (const struct nlist_64 *) (image + symtab->symoff);
    for (uint32_t i = 0; i < symtab->nsyms; ++i) {
        const char *name = (const char *) image + symtab->stroff + symbols[i].n_un.n_strx;
        if (strstr(name, ".zero_")) {
            const struct section_64 *zero = sections[symbols[i].n_sect];
            assertf((zero->flags & SECTION_TYPE) == S_ZEROFILL, "%s is in %.16s", name, zero->sectname);
            zeros++;
            continue;
        }
        if (strstr(name, "main.g_")) {
            const struct section_64 *literal = sections[symbols[i].n_sect];
            assertf(strncmp(literal->segname, "__TEXT", 16) == 0, "%s is in %.16s", name, literal->segname);
            literals++;
            continue;
        }
        int *count = strstr(name, ".vtable") || strstr(name, "_vtable") ? &vtables
                     : str_equal(name, "_rt_run_main")                  ? &run_main
                     : str_equal(name, "_rt_symdef_data")               ? &symdefs
                                                                        : NULL;
        if (!count || (symbols[i].n_type & N_STAB) || (symbols[i].n_type & N_TYPE) != N_SECT) continue;
        const struct section_64 *section = sections[symbols[i].n_sect];
        assertf(strncmp(section->segname, "__DATA_CONST", 16) == 0, "%s is in %.16s,%.16s", name, section->segname,
                section->sectname);
        (*count)++;
    }
    assertf(vtables == 2 && run_main == 1 && symdefs == 1 && zeros == 3 && literals > 0,
            "found %d vtables, %d rt_run_main, %d rt_symdef_data, %d zeros, %d literals", vtables, run_main, symdefs,
            zeros, literals);
}
#endif

#ifdef __LINUX
#include <elf.h>

// Variables that start as zero have no bytes in the file.
static void check_segments(void) {
    FILE *f = fopen(BUILD_OUTPUT, "rb");
    assertf(f, "cannot open %s", BUILD_OUTPUT);
    fseek(f, 0, SEEK_END);
    size_t size = (size_t) ftell(f);
    rewind(f);
    uint8_t *image = mallocz(size);
    assert_true(fread(image, 1, size, f) == size);
    fclose(f);

    const Elf64_Ehdr *header = (const Elf64_Ehdr *) image;
    const Elf64_Shdr *sections = (const Elf64_Shdr *) (image + header->e_shoff);
    int zeros = 0;
    for (int i = 0; i < header->e_shnum; ++i) {
        if (sections[i].sh_type != SHT_SYMTAB) continue;
        const Elf64_Sym *symbols = (const Elf64_Sym *) (image + sections[i].sh_offset);
        const char *names = (const char *) image + sections[sections[i].sh_link].sh_offset;
        for (size_t j = 0; j < sections[i].sh_size / sizeof(Elf64_Sym); ++j) {
            const char *name = names + symbols[j].st_name;
            if (!strstr(name, ".zero_")) continue;
            const Elf64_Shdr *zero = &sections[symbols[j].st_shndx];
            assertf(zero->sh_type == SHT_NOBITS, "%s has bytes in the file", name);
            zeros++;
        }
    }
    assertf(zeros == 3, "found %d zeros", zeros);
}
#endif

int main(void) {
    feature_testar_test(NULL);
#if defined(__DARWIN) || defined(__LINUX)
    check_segments();
#endif
}
