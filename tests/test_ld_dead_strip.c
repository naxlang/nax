/* -dead_strip and --gc-sections: what nothing reaches from the entry is not in the program. */
#include "test_ld_elf_common.h"
#include "test_ld_macho_common.h"

#include "src/ld/elf_format.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Every piece is one word that is looked for in the output. */
#define PIECE_WORD(index) (UINT32_C(0xd4200000) | (uint32_t) (0x5a0U + (index)) << 5U) /* brk */

typedef struct {
    const char *name;    /* its global symbol, or for "." none */
    const char *section; /* ELF only */
    uint32_t type;       /* ELF: SHT, 0 for PROGBITS */
    uint64_t flags;      /* ELF: more SHF */
    const char *leads_to;
    bool no_dead_strip; /* Mach-O */
    bool expected;
} piece_t;

static int link_object(const uint8_t *object, size_t size, ld_os_t os, const char *entry, const char *flags,
                       uint8_t **image, size_t *image_size, diagnostic_capture_t *capture) {
    char object_path[] = "/tmp/nax-ld-strip-object-XXXXXX";
    write_fixture(object_path, object, size);
    char output_path[] = "/tmp/nax-ld-strip-output-XXXXXX";
    int fd = mkstemp(output_path);
    assert(fd >= 0 && close(fd) == 0);
    unlink(output_path);

    ld_options_t options;
    ld_options_init(&options);
    options.os = os;
    options.arch = LD_ARCH_ARM64;
    options.pie = os == LD_OS_DARWIN;
    options.output_path = output_path;
    options.entry_symbol = entry;
    options.adhoc_codesign = false;
    options.strip = true;
    options.diagnostic = capture_diagnostic;
    options.diagnostic_context = capture;
    assert(!options.dead_strip);
    assert(ld_parse_flags(&options, flags) == LD_OK);
    assert(ld_add_input(&options, object_path) == LD_OK);
    int result = ld_link(&options);
    ld_options_deinit(&options);
    unlink(object_path);
    if (result == LD_OK) {
        mode_t mode;
        *image = read_test_fixture(output_path, image_size, &mode);
    }
    unlink(output_path);
    return result;
}

static bool has_word(const uint8_t *image, size_t size, uint32_t word) {
    for (size_t i = 0; i + sizeof(word) <= size; i += sizeof(word)) {
        if (memcmp(image + i, &word, sizeof(word)) == 0) return true;
    }
    return false;
}

static void check_pieces(const uint8_t *object, size_t size, ld_os_t os, const char *entry, const piece_t *pieces,
                         size_t count) {
    uint8_t *image = NULL;
    size_t image_size = 0;
    diagnostic_capture_t capture = {0};
    int result = link_object(object, size, os, entry, "--gc-sections", &image, &image_size, &capture);
    if (result != LD_OK) fprintf(stderr, "%s\n", capture.message);
    assert(result == LD_OK);
    for (size_t i = 0; i < count; i++) {
        bool found = has_word(image, image_size, PIECE_WORD(i));
        if (found != pieces[i].expected) fprintf(stderr, "piece %s: found %d\n", pieces[i].name, found);
        assert(found == pieces[i].expected);
    }
    free(image);

    /* With all of it the reference of the unreached piece has no target. */
    capture = (diagnostic_capture_t) {0};
    assert(link_object(object, size, os, entry, "--gc-sections --no-gc-sections", &image, &image_size, &capture) != LD_OK);
    assert(strstr(capture.message, "missing") != NULL);
}

static uint32_t append_string(char *table, size_t *size, const char *value) {
    uint32_t offset = (uint32_t) *size;
    memcpy(table + offset, value, strlen(value) + 1U);
    *size += strlen(value) + 1U;
    return offset;
}

/* One section of a word and an address for each piece; symbol i + 1 is piece i, those that no piece has come after. */
static uint8_t *make_elf(const piece_t *pieces, size_t count, size_t *result_size) {
    enum { WORDS = 16 };
    char names[1024] = {0}, strings[1024] = {0};
    size_t names_size = 1U, strings_size = 1U;
    size_t section_count = 1U + count * 2U + 3U;
    size_t symbol_limit = 1U + count * 2U;
    size_t symbols_at = LD_ELF64_EHDR_SIZE + count * WORDS;
    size_t relocations_at = symbols_at + symbol_limit * LD_ELF64_SYM_SIZE;
    size_t headers_at = relocations_at + count * LD_ELF64_RELA_SIZE;
    size_t strings_at = headers_at + section_count * LD_ELF64_SHDR_SIZE;
    uint8_t *bytes = calloc(1, strings_at + sizeof(names) + sizeof(strings));
    assert(bytes != NULL);
    uint8_t *headers = bytes + headers_at;
    size_t symbol_count = 1U + count;

    for (size_t i = 0; i < count; i++) {
        const piece_t *piece = &pieces[i];
        size_t at = LD_ELF64_EHDR_SIZE + i * WORDS;
        test_elf_write_u32(bytes + at, PIECE_WORD(i));
        uint8_t *symbol = bytes + symbols_at + (1U + i) * LD_ELF64_SYM_SIZE;
        test_elf_write_u32(symbol, append_string(strings, &strings_size, piece->name));
        symbol[4] = LD_ELF_SYM_INFO(LD_ELF_STB_GLOBAL, LD_ELF_STT_OBJECT);
        test_elf_write_u16(symbol + 6U, (uint16_t) (1U + i));
        test_elf_write_u64(symbol + 16U, WORDS);
        test_elf_write_section(headers + (1U + i) * LD_ELF64_SHDR_SIZE,
                               append_string(names, &names_size, piece->section),
                               piece->type ? piece->type : LD_ELF_SHT_PROGBITS,
                               LD_ELF_SHF_ALLOC | LD_ELF_SHF_WRITE | piece->flags, at, WORDS, 0U, 0U, 8U, 0U);

        size_t relocation_count = 0U;
        if (piece->leads_to) {
            size_t target = 0U;
            while (target < count && strcmp(pieces[target].name, piece->leads_to) != 0) target++;
            if (target == count) {
                target = symbol_count++ - 1U;
                uint8_t *undefined = bytes + symbols_at + (1U + target) * LD_ELF64_SYM_SIZE;
                test_elf_write_u32(undefined, append_string(strings, &strings_size, piece->leads_to));
                undefined[4] = LD_ELF_SYM_INFO(LD_ELF_STB_GLOBAL, LD_ELF_STT_NOTYPE);
            }
            uint8_t *relocation = bytes + relocations_at + i * LD_ELF64_RELA_SIZE;
            test_elf_write_u64(relocation, 8U);
            test_elf_write_u64(relocation + 8U, (uint64_t) (1U + target) << 32U | LD_ELF_R_AARCH64_ABS64);
            relocation_count = 1U;
        }
        test_elf_write_section(headers + (1U + count + i) * LD_ELF64_SHDR_SIZE,
                               append_string(names, &names_size, ".rela"), LD_ELF_SHT_RELA, 0U,
                               relocations_at + i * LD_ELF64_RELA_SIZE, relocation_count * LD_ELF64_RELA_SIZE,
                               (uint32_t) (1U + count * 2U), (uint32_t) (1U + i), 8U, LD_ELF64_RELA_SIZE);
    }

    size_t tail = 1U + count * 2U;
    uint32_t symtab_name = append_string(names, &names_size, ".symtab");
    uint32_t strtab_name = append_string(names, &names_size, ".strtab");
    uint32_t shstrtab_name = append_string(names, &names_size, ".shstrtab");
    assert(names_size <= sizeof(names) && strings_size <= sizeof(strings) && symbol_count <= symbol_limit);
    test_elf_write_section(headers + tail * LD_ELF64_SHDR_SIZE, symtab_name, LD_ELF_SHT_SYMTAB, 0U, symbols_at,
                           symbol_count * LD_ELF64_SYM_SIZE, (uint32_t) (tail + 1U), 1U, 8U, LD_ELF64_SYM_SIZE);
    test_elf_write_section(headers + (tail + 1U) * LD_ELF64_SHDR_SIZE, strtab_name, LD_ELF_SHT_STRTAB, 0U,
                           strings_at, strings_size, 0U, 0U, 1U, 0U);
    test_elf_write_section(headers + (tail + 2U) * LD_ELF64_SHDR_SIZE, shstrtab_name, LD_ELF_SHT_STRTAB, 0U,
                           strings_at + strings_size, names_size, 0U, 0U, 1U, 0U);
    memcpy(bytes + strings_at, strings, strings_size);
    memcpy(bytes + strings_at + strings_size, names, names_size);

    bytes[0] = LD_ELF_MAGIC_0;
    bytes[1] = LD_ELF_MAGIC_1;
    bytes[2] = LD_ELF_MAGIC_2;
    bytes[3] = LD_ELF_MAGIC_3;
    bytes[LD_ELF_EI_CLASS] = LD_ELF_CLASS_64;
    bytes[LD_ELF_EI_DATA] = LD_ELF_DATA_LSB;
    bytes[LD_ELF_EI_VERSION] = LD_ELF_VERSION_CURRENT;
    test_elf_write_u16(bytes + 16U, LD_ELF_ET_REL);
    test_elf_write_u16(bytes + 18U, LD_ELF_EM_AARCH64);
    test_elf_write_u32(bytes + 20U, LD_ELF_VERSION_CURRENT);
    test_elf_write_u64(bytes + 40U, headers_at);
    test_elf_write_u16(bytes + 52U, LD_ELF64_EHDR_SIZE);
    test_elf_write_u16(bytes + 58U, LD_ELF64_SHDR_SIZE);
    test_elf_write_u16(bytes + 60U, (uint16_t) section_count);
    test_elf_write_u16(bytes + 62U, (uint16_t) (tail + 2U));
    *result_size = strings_at + strings_size + names_size;
    return bytes;
}

static void test_elf_dead_strip(void) {
    static const piece_t pieces[] = {
            {"_start", ".data.start", .leads_to = "first", .expected = true},
            {"first", ".data.first", .leads_to = "second", .expected = true},
            {"second", ".data.second", .leads_to = "__start_listed", .expected = true},
            {"unreached", ".data.unreached", .leads_to = "missing"},
            {"unreached_ring", ".data.ring", .leads_to = "unreached"},
            /* a list of what other objects put in, found by the names of its ends */
            {"listed_1", "listed", .expected = true},
            {"not_listed", "unlisted"},
            /* what runs before the entry, and what asks to stay */
            {"constructor", ".init_array", LD_ELF_SHT_INIT_ARRAY, .leads_to = "constructed", .expected = true},
            {"constructed", ".data.constructed", .expected = true},
            {"retained", ".data.retained", .flags = LD_ELF_SHF_GNU_RETAIN, .expected = true},
    };
    size_t count = sizeof(pieces) / sizeof(pieces[0]), size;
    uint8_t *object = make_elf(pieces, count, &size);
    check_pieces(object, size, LD_OS_LINUX, "_start", pieces, count);
    free(object);
}

/* All pieces in __DATA,__data and the entry in __TEXT,__text, cut at the symbols. */
static uint8_t *make_macho(const piece_t *pieces, size_t count, bool subsections, size_t *result_size) {
    enum { WORDS = 16 };
    char strings[1024] = {0};
    size_t strings_size = 1U;
    size_t segment_size = sizeof(ld_segment_command_64_t) + 2U * sizeof(ld_section_64_t);
    size_t commands_size = segment_size + sizeof(ld_symtab_command_t);
    size_t text_at = (sizeof(ld_mach_header_64_t) + commands_size + 15U) & ~(size_t) 15U;
    size_t data_at = text_at + WORDS;
    size_t relocations_at = data_at + count * WORDS;
    size_t symbols_at = relocations_at + count * 8U;
    size_t strings_at = symbols_at + (2U + count) * sizeof(ld_nlist_64_t);
    uint8_t *bytes = calloc(1, strings_at + sizeof(strings));
    assert(bytes != NULL);

    ld_mach_header_64_t header = {
            .magic = LD_MH_MAGIC_64,
            .cputype = LD_CPU_TYPE_ARM64,
            .filetype = LD_MH_OBJECT,
            .ncmds = 2U,
            .sizeofcmds = (uint32_t) commands_size,
            .flags = subsections ? LD_MH_SUBSECTIONS_VIA_SYMBOLS : 0U,
    };
    memcpy(bytes, &header, sizeof(header));
    ld_segment_command_64_t segment = {
            .cmd = LD_LC_SEGMENT_64,
            .cmdsize = (uint32_t) segment_size,
            .vmsize = WORDS + count * WORDS,
            .fileoff = text_at,
            .filesize = WORDS + count * WORDS,
            .maxprot = LD_VM_PROT_READ | LD_VM_PROT_WRITE | LD_VM_PROT_EXECUTE,
            .initprot = LD_VM_PROT_READ | LD_VM_PROT_WRITE | LD_VM_PROT_EXECUTE,
            .nsects = 2U,
    };
    memcpy(bytes + sizeof(header), &segment, sizeof(segment));
    ld_section_64_t text = {
            .sectname = "__text",
            .segname = "__TEXT",
            .size = WORDS,
            .offset = (uint32_t) text_at,
            .align = 2U,
            .flags = LD_S_ATTR_PURE_INSTRUCTIONS | LD_S_ATTR_SOME_INSTRUCTIONS,
    };
    ld_section_64_t data = {
            .sectname = "__data",
            .segname = "__DATA",
            .addr = WORDS,
            .size = count * WORDS,
            .offset = (uint32_t) data_at,
            .align = 3U,
            .reloff = (uint32_t) relocations_at,
    };

    /* the text is one piece of its own that leads to the first one */
    const uint32_t words[WORDS / 4U] = {UINT32_C(0x90000000), UINT32_C(0x91000000), UINT32_C(0xd65f03c0)};
    memcpy(bytes + text_at, words, sizeof(words));
    ld_nlist_64_t symbol = {.n_strx = append_string(strings, &strings_size, "_main"),
                            .n_type = LD_N_SECT | LD_N_EXT,
                            .n_sect = 1U};
    memcpy(bytes + symbols_at, &symbol, sizeof(symbol));
    uint8_t *relocations = bytes + relocations_at;
    for (size_t i = 0; i < count; i++) {
        const piece_t *piece = &pieces[i];
        uint32_t word = PIECE_WORD(i);
        memcpy(bytes + data_at + i * WORDS, &word, sizeof(word));
        symbol = (ld_nlist_64_t) {.n_strx = append_string(strings, &strings_size, piece->name),
                                  .n_type = LD_N_SECT | LD_N_EXT,
                                  .n_sect = 2U,
                                  .n_desc = piece->no_dead_strip ? LD_N_NO_DEAD_STRIP : 0U,
                                  .n_value = WORDS + i * WORDS};
        memcpy(bytes + symbols_at + (1U + i) * sizeof(symbol), &symbol, sizeof(symbol));
        if (!piece->leads_to) continue;
        size_t target = 0U;
        while (target < count && strcmp(pieces[target].name, piece->leads_to) != 0) target++;
        uint32_t relocation[2] = {(uint32_t) (i * WORDS + 8U),
                                  (uint32_t) (1U + target) | 3U << 25U | 1U << 27U |
                                          (uint32_t) LD_ARM64_RELOC_UNSIGNED << 28U};
        memcpy(relocations + data.nreloc++ * 8U, relocation, sizeof(relocation));
    }
    symbol = (ld_nlist_64_t) {.n_strx = append_string(strings, &strings_size, "missing"), .n_type = LD_N_EXT};
    memcpy(bytes + symbols_at + (1U + count) * sizeof(symbol), &symbol, sizeof(symbol));
    assert(strings_size <= sizeof(strings) && count >= 1U);

    /* the relocations of the text stand after those of the data */
    uint32_t text_relocations[4] = {
            0U, 1U | 1U << 24U | 2U << 25U | 1U << 27U | (uint32_t) LD_ARM64_RELOC_PAGE21 << 28U,
            4U, 1U | 2U << 25U | 1U << 27U | (uint32_t) LD_ARM64_RELOC_PAGEOFF12 << 28U};
    assert(data.nreloc + 2U <= count);
    text.reloff = (uint32_t) (relocations_at + data.nreloc * 8U);
    text.nreloc = 2U;
    memcpy(bytes + text.reloff, text_relocations, sizeof(text_relocations));
    memcpy(bytes + sizeof(header) + sizeof(segment), &text, sizeof(text));
    memcpy(bytes + sizeof(header) + sizeof(segment) + sizeof(text), &data, sizeof(data));
    ld_symtab_command_t symtab = {
            .cmd = LD_LC_SYMTAB,
            .cmdsize = sizeof(symtab),
            .symoff = (uint32_t) symbols_at,
            .nsyms = (uint32_t) (2U + count),
            .stroff = (uint32_t) strings_at,
            .strsize = (uint32_t) strings_size,
    };
    memcpy(bytes + sizeof(header) + segment_size, &symtab, sizeof(symtab));
    memcpy(bytes + strings_at, strings, strings_size);
    *result_size = strings_at + strings_size;
    return bytes;
}

static void test_macho_dead_strip(void) {
    static const piece_t pieces[] = {
            {"first", .leads_to = "second", .expected = true},
            {"unreached", .leads_to = "missing"},
            {"second", .leads_to = "first", .expected = true},
            {"unreached_ring", .leads_to = "unreached"},
            {"asks_to_stay", .leads_to = "kept_by_it", .no_dead_strip = true, .expected = true},
            {"kept_by_it", .expected = true},
            {"unreached_last"},
    };
    size_t count = sizeof(pieces) / sizeof(pieces[0]), size;
    uint8_t *object = make_macho(pieces, count, true, &size);
    check_pieces(object, size, LD_OS_DARWIN, "_main", pieces, count);

    /* what only dlsym looks up is kept by its name, and a name that is not there is an error */
    uint8_t *image = NULL;
    size_t image_size = 0;
    diagnostic_capture_t capture = {0};
    assert(link_object(object, size, LD_OS_DARWIN, "_main", "-dead_strip -u unreached_last", &image, &image_size, &capture) == LD_OK);
    assert(has_word(image, image_size, PIECE_WORD(count - 1U)) && !has_word(image, image_size, PIECE_WORD(1)));
    free(image);
    assert(link_object(object, size, LD_OS_DARWIN, "_main", "-dead_strip -u nowhere", &image, &image_size, &capture) != LD_OK);
    assert(strstr(capture.message, "nowhere") != NULL);
    free(object);

    /* Without the word of the compiler that symbols part the sections, all of a reached section stays. */
    object = make_macho(pieces, count, false, &size);
    capture = (diagnostic_capture_t) {0};
    assert(link_object(object, size, LD_OS_DARWIN, "_main", "-dead_strip", &image, &image_size, &capture) != LD_OK);
    assert(strstr(capture.message, "missing") != NULL);
    free(object);
}

void test_ld_dead_strip(void) {
    test_elf_dead_strip();
    test_macho_dead_strip();
}
