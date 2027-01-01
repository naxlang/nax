#include "src/binary/coff/coff_writer.h"
#include "src/ld/coff_format.h"
#include "src/ld/ld.h"
#include "src/ld/ld_coff_internal.h"
#include "src/ld/ld_coff_reader.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// The instructions hold 0 where a relocation writes, except the ones that say they hold an addend.
enum {
    AT_BL = 0x00,
    AT_CBZ = 0x04,
    AT_TBZ = 0x08,
    AT_ADR = 0x0c,
    AT_ADRP = 0x10,
    AT_ADD = 0x14,
    AT_LDR_X = 0x18,
    AT_LDRB = 0x1c,
    AT_LDR_Q = 0x20,
    AT_ADD_ADDEND = 0x24,
    AT_SECREL_HIGH = 0x28,
    AT_SECREL_LOW = 0x2c,
    AT_SECREL_LDR = 0x30,
    AT_IMPORT = 0x34,
    AT_TARGET = 0x40,
    DATA_TARGET = 0x1230,
};

static const uint32_t code[] = {
        0x94000000, // bl target
        0xb4000000, // cbz x0, target
        0x36000000, // tbz w0, #0, target
        0x10000000, // adr x0, target
        0x90000000, // adrp x0, data
        0x91000000, // add x0, x0, :lo12:data
        0xf9400001, // ldr x1, [x0, :lo12:data]
        0x39400002, // ldrb w2, [x0, :lo12:data]
        0x3dc00000, // ldr q0, [x0, :lo12:data]
        0x91001000, // add x0, x0, :lo12:data + 4
        0x91400000, // add x0, x0, :secrel_hi12:data, lsl #12
        0x91000000, // add x0, x0, :secrel_lo12:data
        0xf9400000, // ldr x0, [x0, :secrel_lo12:data]
        0x94000000, // bl ExitProcess
        0xd65f03c0, // ret
        0xd503201f, // nop
        0xd65f03c0, // target: ret
};

static char message[4096];

static void diagnostic(void *context, ld_diag_level_t level, const char *text) {
    (void) context;
    (void) level;
    snprintf(message, sizeof(message), "%s", text);
}

static void relocate(coff_section_t *section, uint32_t offset, uint32_t symbol, uint16_t type) {
    assert(coff_section_add_relocation(section, offset, symbol, type) == COFF_WRITER_OK);
}

static uint32_t define(coff_object_t *object, const char *name, coff_section_t *section, uint32_t offset) {
    uint32_t index;
    assert(coff_object_define_symbol(object, name, section, offset, 0U, LD_COFF_STORAGE_CLASS_EXTERNAL, &index) ==
           COFF_WRITER_OK);
    return index;
}

// far is the distance of a cbz to its target, data_target where the symbol of the loads is
static void build_object(const char *path, uint32_t far, uint32_t data_target) {
    coff_object_t *object = coff_object_create_arm64("arm64.n");
    assert(object && coff_object_machine(object) == LD_COFF_MACHINE_ARM64);
    coff_section_t *text = coff_object_text(object);
    coff_section_t *data = coff_object_data(object);
    assert(coff_section_append(text, code, sizeof(code), 4U, NULL) == COFF_WRITER_OK);
    assert(coff_section_append_zeros(text, far, 4U, NULL) == COFF_WRITER_OK);
    assert(coff_section_append_zeros(data, DATA_TARGET + 32U, 16U, NULL) == COFF_WRITER_OK);

    uint32_t entry = define(object, "entry", text, 0U);
    uint32_t target = define(object, "target", text, AT_TARGET);
    uint32_t end = define(object, "end", text, (uint32_t) sizeof(code) + far);
    uint32_t value = define(object, "value", data, data_target);
    uint32_t import;
    assert(coff_object_get_or_add_symbol_reference(object, "ExitProcess", true, COFF_SYMBOL_TYPE_FUNCTION, &import) ==
           COFF_WRITER_OK);

    relocate(text, AT_BL, target, LD_COFF_REL_ARM64_BRANCH26);
    relocate(text, AT_CBZ, far ? end : target, LD_COFF_REL_ARM64_BRANCH19);
    relocate(text, AT_TBZ, target, LD_COFF_REL_ARM64_BRANCH14);
    relocate(text, AT_ADR, target, LD_COFF_REL_ARM64_REL21);
    relocate(text, AT_ADRP, value, LD_COFF_REL_ARM64_PAGEBASE_REL21);
    relocate(text, AT_ADD, value, LD_COFF_REL_ARM64_PAGEOFFSET_12A);
    relocate(text, AT_LDR_X, value, LD_COFF_REL_ARM64_PAGEOFFSET_12L);
    relocate(text, AT_LDRB, value, LD_COFF_REL_ARM64_PAGEOFFSET_12L);
    relocate(text, AT_LDR_Q, value, LD_COFF_REL_ARM64_PAGEOFFSET_12L);
    relocate(text, AT_ADD_ADDEND, value, LD_COFF_REL_ARM64_PAGEOFFSET_12A);
    relocate(text, AT_SECREL_HIGH, value, LD_COFF_REL_ARM64_SECREL_HIGH12A);
    relocate(text, AT_SECREL_LOW, value, LD_COFF_REL_ARM64_SECREL_LOW12A);
    relocate(text, AT_SECREL_LDR, value, LD_COFF_REL_ARM64_SECREL_LOW12L);
    relocate(text, AT_IMPORT, import, LD_COFF_REL_ARM64_BRANCH26);

    relocate(data, 0U, target, LD_COFF_REL_ARM64_ADDR64);
    relocate(data, 8U, target, LD_COFF_REL_ARM64_ADDR32NB);
    relocate(data, 12U, value, LD_COFF_REL_ARM64_SECREL);
    relocate(data, 16U, target, LD_COFF_REL_ARM64_REL32);

    // the entries of .pdata are of 8 bytes and the linker sorts them
    coff_section_t *pdata;
    assert(coff_object_add_section(object, ".pdata", LD_COFF_SCN_CNT_INITIALIZED_DATA | LD_COFF_SCN_MEM_READ, 4U,
                                   &pdata) == COFF_WRITER_OK);
    static const uint32_t unwind[] = {0U, 0x11U, 0U, 0x22U};
    assert(coff_section_append(pdata, unwind, sizeof(unwind), 4U, NULL) == COFF_WRITER_OK);
    relocate(pdata, 0U, target, LD_COFF_REL_ARM64_ADDR32NB);
    relocate(pdata, 8U, entry, LD_COFF_REL_ARM64_ADDR32NB);

    assert(coff_object_write_file(object, path) == COFF_WRITER_OK);
    coff_object_destroy(object);
}

// A short import, as an import library holds it
static void build_import(const char *path, uint16_t machine) {
    static const char names[] = "ExitProcess\0KERNEL32.dll";
    uint8_t bytes[LD_COFF_IMPORT_HEADER_SIZE + sizeof(names)] = {0};
    assert(ld_coff_write_u16(bytes, sizeof(bytes), 2U, 0xffffU));
    assert(ld_coff_write_u16(bytes, sizeof(bytes), 6U, machine));
    assert(ld_coff_write_u32(bytes, sizeof(bytes), 12U, sizeof(names)));
    assert(ld_coff_write_u16(bytes, sizeof(bytes), 18U, LD_COFF_IMPORT_CODE | LD_COFF_IMPORT_NAME << 2U));
    memcpy(bytes + LD_COFF_IMPORT_HEADER_SIZE, names, sizeof(names));
    FILE *file = fopen(path, "wb");
    assert(file && fwrite(bytes, 1U, sizeof(bytes), file) == sizeof(bytes) && fclose(file) == 0);
}

static int link_arm64(char *object, char *import, char *output) {
    char *inputs[] = {object, import};
    ld_options_t options = {
            .os = LD_OS_WINDOWS,
            .arch = LD_ARCH_ARM64,
            .output_path = output,
            .entry_symbol = "entry",
            .pie = true,
            .inputs = {.items = inputs, .count = 2U, .capacity = 2U},
            .diagnostic = diagnostic,
    };
    message[0] = '\0';
    return ld_link(&options);
}

static uint32_t read32(ld_coff_view_t view, uint64_t offset) {
    uint32_t value;
    assert(ld_coff_read_u32(view, offset, &value));
    return value;
}

static void find_section(ld_coff_view_t view, const char *name, uint32_t *rva, uint32_t *raw) {
    uint16_t count;
    assert(ld_coff_read_u16(view, LD_PE_OFFSET + 6U, &count));
    uint64_t header = LD_PE_OFFSET + 4U + LD_PE_COFF_HEADER_SIZE + LD_PE_OPTIONAL_HEADER64_SIZE;
    for (uint16_t i = 0; i < count; i++, header += LD_PE_SECTION_HEADER_SIZE) {
        if (strncmp((const char *) view.bytes + header, name, 8U) != 0) continue;
        *rva = read32(view, header + 12U);
        *raw = read32(view, header + 20U);
        return;
    }
    assert(false && "no such section");
}

// the address an adrp at rva puts together with the 12 bits of the instruction after it
static uint32_t page_address(uint32_t adrp, uint32_t rva, uint32_t low) {
    int32_t pages = (int32_t) (((adrp >> 5U & 0x7ffffU) << 2U | (adrp >> 29U & 3U)) << 11U) >> 11;
    return (rva & ~0xfffU) + (uint32_t) pages * 4096U + low;
}

static uint32_t imm12(uint32_t instruction) {
    return instruction >> 10U & 0xfffU;
}

static void test_relocations(char *object, char *import, char *output) {
    build_object(object, 0U, DATA_TARGET);
    build_import(import, LD_COFF_MACHINE_ARM64);
    assert(link_arm64(object, import, output) == LD_OK);

    FILE *file = fopen(output, "rb");
    static uint8_t image[1U << 16U];
    ld_coff_view_t view = {image, fread(image, 1U, sizeof(image), file)};
    assert(fclose(file) == 0 && view.size > 0U && view.size < sizeof(image));
    uint16_t machine;
    assert(ld_coff_read_u16(view, LD_PE_OFFSET + 4U, &machine) && machine == LD_COFF_MACHINE_ARM64);

    uint32_t text_rva, text, data_rva, data, pdata_rva, pdata;
    find_section(view, ".text", &text_rva, &text);
    find_section(view, ".data", &data_rva, &data);
    find_section(view, ".pdata", &pdata_rva, &pdata);
    const uint32_t value = data_rva + DATA_TARGET;

    assert(read32(view, text + AT_BL) == (0x94000000U | (AT_TARGET - AT_BL) / 4U));
    assert(read32(view, text + AT_CBZ) == (0xb4000000U | (AT_TARGET - AT_CBZ) / 4U << 5U));
    assert(read32(view, text + AT_TBZ) == (0x36000000U | (AT_TARGET - AT_TBZ) / 4U << 5U));
    assert(read32(view, text + AT_ADR) == (0x10000000U | (AT_TARGET - AT_ADR) / 4U << 5U));

    uint32_t adrp = read32(view, text + AT_ADRP);
    assert((adrp & 0x9f00001fU) == 0x90000000U);
    assert(page_address(adrp, text_rva + AT_ADRP, imm12(read32(view, text + AT_ADD))) == value);
    assert(imm12(read32(view, text + AT_LDR_X)) * 8U == (value & 0xfffU));
    assert(imm12(read32(view, text + AT_LDRB)) == (value & 0xfffU));
    assert(imm12(read32(view, text + AT_LDR_Q)) * 16U == (value & 0xfffU));
    assert(imm12(read32(view, text + AT_ADD_ADDEND)) == (value & 0xfffU) + 4U);
    assert(imm12(read32(view, text + AT_SECREL_HIGH)) == DATA_TARGET >> 12U);
    assert(imm12(read32(view, text + AT_SECREL_LOW)) == (DATA_TARGET & 0xfffU));
    assert(imm12(read32(view, text + AT_SECREL_LDR)) * 8U == (DATA_TARGET & 0xfffU));

    // the call of an import goes to adrp x16, iat; ldr x16, [x16, :lo12:iat]; br x16
    uint32_t thunk = AT_IMPORT + (read32(view, text + AT_IMPORT) & 0x3ffffffU) * 4U;
    uint32_t load = read32(view, text + thunk + 4U);
    uint32_t iat = read32(view, LD_PE_OFFSET + 4U + LD_PE_COFF_HEADER_SIZE + 112U + LD_PE_DIRECTORY_IAT * 8U);
    assert((read32(view, text + thunk) & 0x9f00001fU) == 0x90000010U);
    assert((load & 0xffc003ffU) == 0xf9400210U);
    assert(page_address(read32(view, text + thunk), text_rva + thunk, imm12(load) * 8U) == iat);
    assert(read32(view, text + thunk + 8U) == 0xd61f0200U);

    uint64_t address, base;
    assert(ld_coff_read_u64(view, data, &address));
    assert(ld_coff_read_u64(view, LD_PE_OFFSET + 4U + LD_PE_COFF_HEADER_SIZE + 24U, &base));
    assert(address == base + text_rva + AT_TARGET);
    assert(read32(view, data + 8U) == text_rva + AT_TARGET);
    assert(read32(view, data + 12U) == DATA_TARGET);
    assert(read32(view, data + 16U) == text_rva + AT_TARGET - (data_rva + 16U) - 4U);

    assert(read32(view, pdata) == text_rva && read32(view, pdata + 4U) == 0x22U);
    assert(read32(view, pdata + 8U) == text_rva + AT_TARGET && read32(view, pdata + 12U) == 0x11U);
}

static void test_rejected(char *object, char *import, char *output) {
    // cbz reaches 1 MiB
    build_object(object, 1U << 20U, DATA_TARGET);
    assert(link_arm64(object, import, output) == LD_RELOCATION_ERROR);
    assert(strstr(message, "BRANCH19") && strstr(message, "out of range or misaligned"));

    // the offset of ldr x is a multiple of 8
    build_object(object, 0U, DATA_TARGET + 4U);
    assert(link_arm64(object, import, output) == LD_RELOCATION_ERROR);
    assert(strstr(message, "PAGEOFFSET_12L") && strstr(message, "out of range or misaligned"));

    build_object(object, 0U, DATA_TARGET);
    build_import(import, LD_COFF_MACHINE_AMD64);
    assert(link_arm64(object, import, output) != LD_OK);
}

int main(void) {
    char directory[] = "/tmp/nax-ld-coff-arm64-XXXXXX";
    assert(mkdtemp(directory));
    char object[512], import[512], output[512];
    snprintf(object, sizeof(object), "%s/arm64.obj", directory);
    snprintf(import, sizeof(import), "%s/kernel32.obj", directory);
    snprintf(output, sizeof(output), "%s/arm64.exe", directory);
    test_relocations(object, import, output);
    test_rejected(object, import, output);
    return 0;
}
