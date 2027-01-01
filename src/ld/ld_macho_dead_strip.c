/*
 * What nothing reaches from the entry of the program is left out, as ld64 does with -dead_strip.
 *
 * Clang marks its objects with MH_SUBSECTIONS_VIA_SYMBOLS: every symbol begins a piece of its section that can be placed,
 * or left out, by itself. Such a section is split into its pieces, each an input section of its own, before anything is
 * placed. A section of any other object is one piece. A piece is live when a relocation of a live one refers to it; the
 * rest becomes `ignored`, and a symbol without a live reference becomes undefined, so that nothing asks dyld for it.
 */
#include "ld_internal.h"

#include <stdlib.h>
#include <string.h>

#include "utils/arena_malloc.h"

typedef struct {
    ld_object_t *object;
    uint32_t section; /* index in object->sections */
} ld_piece_t;

typedef struct {
    ld_context_t *ctx;
    ld_piece_t *pending; /* live, and what they refer to is not looked at yet */
    size_t count;
    size_t capacity;
    bool out_of_memory;
} ld_marker_t;

static uint32_t ld_strip_read_u32(const uint8_t *data) {
    uint32_t value;
    memcpy(&value, data, sizeof(value));
    return value;
}

static ld_relocation_t ld_strip_relocation(const ld_input_section_t *section, uint32_t index) {
    const uint8_t *raw = section->relocations + (size_t) index * 8U;
    uint32_t word = ld_strip_read_u32(raw + 4U);
    return (ld_relocation_t) {
            .address = ld_strip_read_u32(raw),
            .symbolnum = word & 0x00ffffffU,
            .pcrel = (uint8_t) ((word >> 24U) & 1U),
            .length = (uint8_t) ((word >> 25U) & 3U),
            .external = (uint8_t) ((word >> 27U) & 1U),
            .type = (uint8_t) ((word >> 28U) & 0xfU),
    };
}

static bool ld_strip_name_is(const char name[16], const char *expected) {
    return strncmp(name, expected, 16) == 0;
}

static bool ld_strip_in_section(const ld_object_t *object, const ld_input_symbol_t *symbol) {
    return (symbol->entry.n_type & LD_N_STAB) == 0 && (symbol->entry.n_type & LD_N_TYPE) == LD_N_SECT &&
           symbol->section != 0 && symbol->section <= object->section_count;
}

/* The other types are lists of equal parts, or are read as a whole when the program starts. */
static bool ld_strip_splittable(const ld_input_section_t *section) {
    uint32_t type = section->header.flags & LD_SECTION_TYPE;
    return !section->ignored && (type == LD_S_REGULAR || type == LD_S_ZEROFILL || type == LD_S_COALESCED) &&
           (section->header.flags & (LD_S_ATTR_NO_DEAD_STRIP | LD_S_ATTR_LIVE_SUPPORT)) == 0 &&
           strncmp(section->header.sectname, "__objc_", 7) != 0 &&
           !ld_strip_name_is(section->header.sectname, "__eh_frame");
}

typedef struct {
    uint32_t section;
    uint64_t offset;
} ld_piece_start_t;

static int ld_strip_compare_starts(const void *left, const void *right) {
    const ld_piece_start_t *a = left, *b = right;
    if (a->section != b->section) return a->section < b->section ? -1 : 1;
    return a->offset < b->offset ? -1 : a->offset > b->offset;
}

/* The piece of the section with this index that holds the input address; the end of the section is in the last. */
uint32_t ld_macho_piece_at(const ld_object_t *object, uint32_t section_index, uint64_t address) {
    const ld_input_section_t *section = &object->sections[section_index];
    uint32_t low = 0, high = section->piece_count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2U;
        if (object->sections[section->first_piece + middle].header.addr <= address) {
            low = middle + 1U;
        } else {
            high = middle;
        }
    }
    return low == 0 ? section_index : section->first_piece + low - 1U;
}

static uint32_t ld_strip_trailing_zeros(uint64_t value) {
    uint32_t count = 0;
    while (value != 0 && (value & 1U) == 0) {
        value >>= 1U;
        count++;
    }
    return count;
}

/* Cuts a section at the starts. It keeps the part before the first one, the others go to the end of object->sections. */
static int ld_strip_split_section(ld_context_t *ctx, ld_object_t *object, uint32_t section_index,
                                  const ld_piece_start_t *starts, uint32_t count, uint8_t *relocations) {
    ld_input_section_t *whole = &object->sections[section_index];
    const ld_section_64_t header = whole->header;
    const uint8_t *data = whole->data;
    const uint8_t *old_relocations = whole->relocations;
    whole->first_piece = (uint32_t) object->section_count;
    whole->piece_count = count;
    whole->header.size = starts[0].offset;
    whole->header.nreloc = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t begin = starts[i].offset;
        uint64_t end = i + 1U < count ? starts[i + 1U].offset : header.size;
        ld_input_section_t *piece = &object->sections[object->section_count++];
        *piece = (ld_input_section_t) {.header = header, .object = object, .data = data ? data + begin : NULL};
        piece->header.addr += begin;
        piece->header.size = end - begin;
        if (data) piece->header.offset += (uint32_t) begin;
        uint32_t align = ld_strip_trailing_zeros(begin);
        if (align < header.align) piece->header.align = align;
        piece->header.nreloc = 0;
    }
    if (header.nreloc == 0) return LD_OK;

    /* Each gets its relocations in the order they had, for those that go in pairs stand one after the other. */
    uint32_t *owners = malloc((size_t) header.nreloc * sizeof(*owners));
    if (!owners) return ld_fail(ctx, LD_IO_ERROR, "out of memory splitting sections of '%s'", object->file->path);
    for (uint32_t i = 0; i < header.nreloc; i++) {
        uint64_t address = header.addr + ld_strip_read_u32(old_relocations + (size_t) i * 8U);
        owners[i] = ld_macho_piece_at(object, section_index, address);
        object->sections[owners[i]].header.nreloc++;
    }
    size_t used = 0;
    for (uint32_t i = 0; i <= count; i++) {
        ld_input_section_t *piece = i == 0 ? whole : &object->sections[whole->first_piece + i - 1U];
        piece->relocations = relocations + used * 8U;
        used += piece->header.nreloc;
        piece->header.nreloc = 0;
    }
    for (uint32_t i = 0; i < header.nreloc; i++) {
        ld_input_section_t *piece = &object->sections[owners[i]];
        const uint8_t *from = old_relocations + (size_t) i * 8U;
        uint8_t *to = relocations + (piece->relocations - relocations) + (size_t) piece->header.nreloc++ * 8U;
        uint32_t address = ld_strip_read_u32(from) - (uint32_t) (piece->header.addr - header.addr);
        memcpy(to, &address, sizeof(address));
        memcpy(to + 4U, from + 4U, 4U);
    }
    free(owners);
    return LD_OK;
}

static int ld_strip_split_object(ld_context_t *ctx, ld_object_t *object) {
    if ((object->flags & LD_MH_SUBSECTIONS_VIA_SYMBOLS) == 0 || object->section_count == 0) return LD_OK;
    size_t section_count = object->section_count;
    int result = LD_OK;
    bool *splittable = calloc(section_count, sizeof(*splittable));
    ld_piece_start_t *starts = malloc((object->symbol_count + 1U) * sizeof(*starts));
    if (!splittable || !starts) goto out_of_memory;
    for (size_t i = 0; i < section_count; i++) splittable[i] = ld_strip_splittable(&object->sections[i]);
    size_t relocation_count = 0;
    for (size_t i = 0; i < section_count; i++) {
        const ld_input_section_t *section = &object->sections[i];
        if (section->ignored) continue;
        relocation_count += section->header.nreloc;
        for (uint32_t j = 0; j < section->header.nreloc; j++) {
            ld_relocation_t relocation = ld_strip_relocation(section, j);
            if (relocation.address >= section->header.size) splittable[i] = false; /* an error, told of later */
            /* a section that is referred to by its number and not by a symbol stays whole */
            if (!relocation.external && relocation.type != LD_ARM64_RELOC_ADDEND && relocation.symbolnum != 0 &&
                relocation.symbolnum <= section_count) {
                splittable[relocation.symbolnum - 1U] = false;
            }
        }
    }

    size_t start_count = 0;
    for (size_t i = 0; i < object->symbol_count; i++) {
        const ld_input_symbol_t *symbol = &object->symbols[i];
        if (!ld_strip_in_section(object, symbol) || (symbol->entry.n_desc & LD_N_ALT_ENTRY) != 0 ||
            !splittable[symbol->section - 1U]) {
            continue;
        }
        const ld_section_64_t *header = &object->sections[symbol->section - 1U].header;
        uint64_t offset = symbol->entry.n_value - header->addr;
        if (offset == 0 || offset >= header->size) continue;
        starts[start_count++] = (ld_piece_start_t) {.section = symbol->section - 1U, .offset = offset};
    }
    if (start_count == 0) goto done;
    qsort(starts, start_count, sizeof(*starts), ld_strip_compare_starts);
    size_t unique = 1;
    for (size_t i = 1; i < start_count; i++) {
        if (ld_strip_compare_starts(&starts[unique - 1U], &starts[i]) != 0) starts[unique++] = starts[i];
    }

    ld_input_section_t *sections = realloc(object->sections, (section_count + unique) * sizeof(*sections));
    if (!sections) goto out_of_memory;
    object->sections = sections;
    object->section_order = malloc((section_count + unique) * sizeof(*object->section_order));
    object->piece_relocations = malloc(relocation_count * 8U + 1U);
    if (!object->section_order || !object->piece_relocations) goto out_of_memory;
    uint8_t *relocations = object->piece_relocations;
    size_t next = 0, ordered = 0;
    for (size_t i = 0; i < section_count; i++) {
        size_t first = next;
        while (next < unique && starts[next].section == i) next++;
        object->section_order[ordered++] = (uint32_t) i;
        if (next == first) continue;
        size_t relocation_bytes = (size_t) object->sections[i].header.nreloc * 8U;
        result = ld_strip_split_section(ctx, object, (uint32_t) i, starts + first, (uint32_t) (next - first),
                                        relocations);
        if (result != LD_OK) goto done;
        relocations += relocation_bytes;
        for (uint32_t j = 0; j < object->sections[i].piece_count; j++) {
            object->section_order[ordered++] = object->sections[i].first_piece + j;
        }
    }
    for (size_t i = 0; i < object->symbol_count; i++) {
        ld_input_symbol_t *symbol = &object->symbols[i];
        if (!ld_strip_in_section(object, symbol)) continue;
        symbol->section = ld_macho_piece_at(object, symbol->section - 1U, symbol->entry.n_value) + 1U;
    }
    goto done;

out_of_memory:
    result = ld_fail(ctx, LD_IO_ERROR, "out of memory splitting sections of '%s'", object->file->path);
done:
    free(splittable);
    free(starts);
    return result;
}

static void ld_mark_section(ld_marker_t *marker, ld_object_t *object, uint32_t section_index) {
    ld_input_section_t *section = &object->sections[section_index];
    if (section->live || section->ignored) return;
    section->live = true;
    if (marker->count == marker->capacity) {
        size_t capacity = marker->capacity ? marker->capacity * 2U : 1024U;
        ld_piece_t *pending = realloc(marker->pending, capacity * sizeof(*pending));
        if (!pending) {
            marker->out_of_memory = true;
            return;
        }
        marker->pending = pending;
        marker->capacity = capacity;
    }
    marker->pending[marker->count++] = (ld_piece_t) {.object = object, .section = section_index};
}

/* section$start$ and section$end$ stand for all there is of a section. */
static void ld_mark_boundary(ld_marker_t *marker, const ld_symbol_t *symbol) {
    if (symbol->boundary_kind != LD_BOUNDARY_SECTION_START && symbol->boundary_kind != LD_BOUNDARY_SECTION_END) return;
    for (size_t i = 0; i < marker->ctx->objects.count; i++) {
        ld_object_t *object = marker->ctx->objects.items[i];
        for (size_t j = 0; object->selected && j < object->section_count; j++) {
            const ld_section_64_t *header = &object->sections[j].header;
            if (strncmp(header->segname, symbol->boundary_segment, 16) == 0 &&
                strncmp(header->sectname, symbol->boundary_section, 16) == 0) {
                ld_mark_section(marker, object, (uint32_t) j);
            }
        }
    }
}

static void ld_mark_symbol(ld_marker_t *marker, ld_symbol_t *symbol) {
    while (symbol && !symbol->live) {
        symbol->live = true;
        if (symbol->alias) {
            symbol = symbol->alias_target;
            continue;
        }
        ld_mark_boundary(marker, symbol);
        if (symbol->kind == LD_SYMBOL_DEFINED && symbol->object && symbol->input &&
            ld_strip_in_section(symbol->object, symbol->input)) {
            ld_mark_section(marker, symbol->object, symbol->input->section - 1U);
        }
        symbol = symbol->objc_selector_stub ? symbol->objc_dispatch : NULL;
    }
}

/* address: where in the input a reference by the number of a section leads to */
static void ld_mark_reference(ld_marker_t *marker, ld_object_t *object, const ld_relocation_t *relocation,
                              uint64_t address) {
    if (!relocation->external) {
        if (relocation->symbolnum != 0 && relocation->symbolnum <= object->section_count) {
            ld_mark_section(marker, object, ld_macho_piece_at(object, relocation->symbolnum - 1U, address));
        }
        return;
    }
    if (relocation->symbolnum >= object->symbol_count) return;
    const ld_input_symbol_t *symbol = &object->symbols[relocation->symbolnum];
    if (symbol->name && (symbol->entry.n_type & LD_N_EXT) != 0) {
        ld_mark_symbol(marker, ld_symbol_find(marker->ctx, symbol->name));
    } else if (ld_strip_in_section(object, symbol)) {
        ld_mark_section(marker, object, symbol->section - 1U);
    }
}

static void ld_mark_pending(ld_marker_t *marker) {
    while (marker->count > 0) {
        ld_piece_t piece = marker->pending[--marker->count];
        const ld_input_section_t *section = &piece.object->sections[piece.section];
        for (uint32_t i = 0; section->relocations && i < section->header.nreloc; i++) {
            ld_relocation_t relocation = ld_strip_relocation(section, i);
            /* its symbolnum is a number to add, and the relocation it belongs to follows */
            if (relocation.type == LD_ARM64_RELOC_ADDEND) continue;
            ld_mark_reference(marker, piece.object, &relocation, 0); /* by number only to sections that are whole */
        }
    }
}

/* The piece with the code that a record of __compact_unwind is about, by the relocation of its first field. */
uint32_t ld_macho_unwound_piece(const ld_object_t *object, const ld_input_section_t *section,
                                uint32_t relocation_index) {
    ld_relocation_t relocation = ld_strip_relocation(section, relocation_index);
    if (relocation.address + 8U > section->header.size) return UINT32_MAX;
    if (relocation.external) {
        if (relocation.symbolnum >= object->symbol_count) return UINT32_MAX;
        const ld_input_symbol_t *symbol = &object->symbols[relocation.symbolnum];
        return ld_strip_in_section(object, symbol) ? symbol->section - 1U : UINT32_MAX;
    }
    if (relocation.symbolnum == 0 || relocation.symbolnum > object->section_count) return UINT32_MAX;
    uint64_t address;
    memcpy(&address, section->data + relocation.address, sizeof(address));
    return ld_macho_piece_at(object, relocation.symbolnum - 1U, address);
}

/* Nothing but the unwind record of a function refers to its personality and to its exception table. */
static void ld_mark_unwind(ld_marker_t *marker, ld_object_t *object, const ld_input_section_t *section) {
    if (!section->relocations || !section->data) return;
    size_t record_count = (size_t) (section->header.size / sizeof(ld_compact_unwind_entry_t));
    bool *live = calloc(record_count + 1U, sizeof(*live));
    if (!live) {
        marker->out_of_memory = true;
        return;
    }
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t i = 0; i < section->header.nreloc; i++) {
            ld_relocation_t relocation = ld_strip_relocation(section, i);
            if (relocation.address + 8U > section->header.size) continue;
            bool *of_record = &live[relocation.address / sizeof(ld_compact_unwind_entry_t)];
            bool names_function = relocation.address % sizeof(ld_compact_unwind_entry_t) == 0;
            if (pass == 0 && names_function) {
                uint32_t piece = ld_macho_unwound_piece(object, section, i);
                *of_record = piece != UINT32_MAX && object->sections[piece].live;
            } else if (pass == 1 && !names_function && *of_record) {
                uint64_t address;
                memcpy(&address, section->data + relocation.address, sizeof(address));
                ld_mark_reference(marker, object, &relocation, address);
            }
        }
    }
    free(live);
}

static bool ld_strip_is_root(const ld_input_section_t *section) {
    uint32_t type = section->header.flags & LD_SECTION_TYPE;
    return type == LD_S_MOD_INIT_FUNC_POINTERS || type == LD_S_MOD_TERM_FUNC_POINTERS ||
           type == LD_S_THREAD_LOCAL_INIT_FUNCTION_POINTERS ||
           (section->header.flags & (LD_S_ATTR_NO_DEAD_STRIP | LD_S_ATTR_LIVE_SUPPORT)) != 0 ||
           ld_strip_name_is(section->header.sectname, "__eh_frame");
}

static void ld_mark_roots(ld_marker_t *marker) {
    ld_context_t *ctx = marker->ctx;
    ld_mark_symbol(marker, ld_symbol_find(ctx, ctx->entry_name));
    for (size_t i = 0; i < ctx->options->required_symbols.count; i++) {
        ld_mark_symbol(marker, ld_symbol_find(ctx, ctx->options->required_symbols.items[i]));
    }
    for (ld_symbol_t *symbol = ctx->symbols; symbol; symbol = symbol->hh.next) {
        if (symbol->execute_header || symbol->referenced_dynamically) ld_mark_symbol(marker, symbol);
    }
    for (size_t i = 0; i < ctx->objects.count; i++) {
        ld_object_t *object = ctx->objects.items[i];
        if (!object->selected) continue;
        for (size_t j = 0; j < object->section_count; j++) {
            if (ld_strip_is_root(&object->sections[j])) ld_mark_section(marker, object, (uint32_t) j);
        }
        for (size_t j = 0; j < object->symbol_count; j++) {
            const ld_input_symbol_t *symbol = &object->symbols[j];
            if (ld_strip_in_section(object, symbol) && (symbol->entry.n_desc & LD_N_NO_DEAD_STRIP) != 0) {
                ld_mark_section(marker, object, symbol->section - 1U);
            }
        }
    }
}

int ld_macho_dead_strip(ld_context_t *ctx) {
    for (size_t i = 0; i < ctx->objects.count; i++) {
        if (!ctx->objects.items[i]->selected) continue;
        int result = ld_strip_split_object(ctx, ctx->objects.items[i]);
        if (result != LD_OK) return result;
    }

    ld_marker_t marker = {.ctx = ctx};
    ld_mark_roots(&marker);
    do {
        ld_mark_pending(&marker);
        for (size_t i = 0; i < ctx->objects.count; i++) {
            ld_object_t *object = ctx->objects.items[i];
            for (size_t j = 0; object->selected && j < object->section_count; j++) {
                const ld_input_section_t *section = &object->sections[j];
                if (ld_strip_name_is(section->header.segname, "__LD") &&
                    ld_strip_name_is(section->header.sectname, "__compact_unwind")) {
                    ld_mark_unwind(&marker, object, section);
                }
            }
        }
    } while (marker.count > 0 && !marker.out_of_memory);
    free(marker.pending);
    if (marker.out_of_memory) return ld_fail(ctx, LD_IO_ERROR, "out of memory looking for unreached code");

    for (size_t i = 0; i < ctx->objects.count; i++) {
        ld_object_t *object = ctx->objects.items[i];
        for (size_t j = 0; object->selected && j < object->section_count; j++) {
            if (!object->sections[j].live) object->sections[j].ignored = true;
        }
    }
    for (ld_symbol_t *symbol = ctx->symbols; symbol; symbol = symbol->hh.next) {
        if (symbol->live && symbol->kind == LD_SYMBOL_UNDEFINED) return ld_macho_undefined_symbol(ctx, symbol);
        if (symbol->live || symbol->linker_defined) continue;
        /* its piece may be live by another symbol, and then its name is still right */
        if (symbol->kind == LD_SYMBOL_DEFINED && !symbol->alias && symbol->object && symbol->input &&
            ld_strip_in_section(symbol->object, symbol->input) &&
            symbol->object->sections[symbol->input->section - 1U].live) {
            continue;
        }
        symbol->kind = LD_SYMBOL_UNDEFINED;
        symbol->alias = false;
        symbol->objc_selector_stub = false;
        symbol->dynamic = false;
    }
    size_t kept = 0;
    for (size_t i = 0; i < ctx->dynamic_symbols.count; i++) {
        ld_symbol_t *symbol = ctx->dynamic_symbols.items[i];
        if (symbol->live) ctx->dynamic_symbols.items[kept++] = symbol;
    }
    ctx->dynamic_symbols.count = kept;
    return LD_OK;
}
