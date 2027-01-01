/* Byte-level tests for Nax's ARM64 COFF adapter and Windows unwind data. */

#include "coff_arm64.h"

#include "src/binary/encoding/arm64/asm.h"
#include "src/build/config.h"
#include "src/register/arch/arm64.h"
#include "src/register/register.h"
#include "src/symbol/symbol.h"
#include "utils/custom_links.h"

#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef COFF_ARM64_TEST_MAIN

typedef struct {
    uint32_t size;
    const uint8_t *data;
    uint16_t relocation_count;
    const uint8_t *relocations;
} test_section_t;

static uint16_t test_u16(const uint8_t *bytes) {
    return (uint16_t) (bytes[0] | bytes[1] << 8U);
}

static uint32_t test_u32(const uint8_t *bytes) {
    return bytes[0] | (uint32_t) bytes[1] << 8U | (uint32_t) bytes[2] << 16U | (uint32_t) bytes[3] << 24U;
}

// a name of up to 8 bytes stands in the record, a longer one in the string table
static const char *test_name(const uint8_t *image, const uint8_t *record, uint32_t string_offset, char *buffer) {
    memcpy(buffer, record, LD_COFF_NAME_SIZE);
    buffer[LD_COFF_NAME_SIZE] = '\0';
    const char *strings = (const char *) image + test_u32(image + 8U) + test_u32(image + 12U) * LD_COFF_SYMBOL_SIZE;
    return string_offset ? strings + string_offset : buffer;
}

static test_section_t test_section(const uint8_t *image, const char *name) {
    for (uint16_t i = 0U; i < test_u16(image + 2U); i++) {
        const uint8_t *header = image + LD_COFF_HEADER_SIZE + i * LD_COFF_SECTION_HEADER_SIZE;
        char buffer[LD_COFF_NAME_SIZE + 1U];
        uint32_t offset = header[0] == '/' ? (uint32_t) atoi((const char *) header + 1U) : 0U;
        if (strcmp(test_name(image, header, offset, buffer), name) != 0) continue;
        return (test_section_t) {
                .size = test_u32(header + 16U),
                .data = image + test_u32(header + 20U),
                .relocations = image + test_u32(header + 24U),
                .relocation_count = test_u16(header + 32U),
        };
    }
    assert(false && "no such section");
}

static void test_relocation(const uint8_t *image, const test_section_t *section, int index, uint32_t offset,
                            uint16_t type, const char *symbol) {
    assert(index < section->relocation_count);
    const uint8_t *relocation = section->relocations + index * LD_COFF_RELOCATION_SIZE;
    const uint8_t *record = image + test_u32(image + 8U) + test_u32(relocation + 4U) * LD_COFF_SYMBOL_SIZE;
    char buffer[LD_COFF_NAME_SIZE + 1U];
    assert(test_u32(relocation) == offset);
    assert(test_u16(relocation + 8U) == type);
    assert(strcmp(test_name(image, record, test_u32(record) ? 0U : test_u32(record + 4U), buffer), symbol) == 0);
}

static arm64_asm_inst_t *frame(arm64_asm_inst_t *instruction, uint32_t unwind, bool epilogue) {
    instruction->unwind = unwind;
    instruction->epilogue = epilogue;
    return instruction;
}

static void push_epilogue(slice_t *code) {
    lir_op_t *op = NEW(lir_op_t);
    slice_push(code, frame(ARM64_INST(R_LDP, ARM64_REG(x19), ARM64_REG(x20), ARM64_INDIRECT(sp, 16, 0, OWORD)),
                           0xc802, true));
    slice_push(code, frame(ARM64_INST(R_ADD, ARM64_REG(sp), ARM64_REG(fp), ARM64_IMM(0)), 0xe1, true));
    slice_push(code, frame(ARM64_INST(R_LDP, ARM64_REG(fp), ARM64_REG(lr), ARM64_INDIRECT(sp, 16, 2, OWORD)),
                           0x81, true));
    slice_push(code, frame(ARM64_INST(R_RET), 0xe4, true));
}

// what the code of a function with epilogue_count epilogues becomes
static uint8_t *encode(closure_t *closure, int epilogue_count) {
    lir_op_t *op = NEW(lir_op_t);
    slice_t *code = slice_new();
    slice_push(code, ARM64_INST(R_LABEL, ARM64_SYM("entry", false, 0, 0)));
    slice_push(code, frame(ARM64_INST(R_STP, ARM64_REG(fp), ARM64_REG(lr), ARM64_INDIRECT(sp, -16, 1, OWORD)),
                           0x81, false));
    slice_push(code, frame(ARM64_INST(R_ADD, ARM64_REG(fp), ARM64_REG(sp), ARM64_IMM(0)), 0xe1, false));
    slice_push(code, frame(ARM64_INST(R_MOV, ARM64_REG(x9), ARM64_IMM(0)), 0xe3, false));
    slice_push(code, frame(ARM64_INST(R_SUB, ARM64_REG(sp), ARM64_REG(sp), ARM64_IMM(1024)), 0xc040, false));
    slice_push(code, frame(ARM64_INST(R_STP, ARM64_REG(x19), ARM64_REG(x20), ARM64_INDIRECT(sp, 16, 0, OWORD)),
                           0xc802, false));
    slice_push(code, ARM64_INST(R_ADRP, ARM64_REG(x0), ARM64_SYM("data", false, 0, 0)));
    slice_push(code, ARM64_INST(R_ADD, ARM64_REG(x0), ARM64_REG(x0), ARM64_SYM("data", false, 0, ASM_ARM64_RELOC_LO12)));
    slice_push(code, ARM64_INST(R_LDR, ARM64_REG(x1), ARM64_INDIRECT_SYM(x0, "data", ASM_ARM64_RELOC_LO12, QWORD)));
    slice_push(code, ARM64_INST(R_CBZ, ARM64_REG(x1), ARM64_SYM("end", true, 0, 0)));
    slice_push(code, ARM64_INST(R_BL, ARM64_SYM("other", false, 0, 0)));
    slice_push(code, ARM64_INST(R_LABEL, ARM64_SYM("end", true, 0, 0)));
    for (int i = 0; i < epilogue_count; i++) push_epilogue(code);

    *closure = (closure_t) {.linkident = "entry", .asm_operations = code};
    module_t module = {.source_path = "arm64.n", .asm_global_symbols = slice_new(), .closures = slice_new()};
    slice_push(module.closures, closure);
    coff_object_t *object = coff_object_create_arm64(module.source_path);
    char error[256];
    assert(coff_encode_arm64_module(object, &module, error, sizeof(error)) == COFF_WRITER_OK);
    uint8_t *image = NULL;
    size_t size = 0U;
    assert(coff_object_serialize(object, &image, &size) == COFF_WRITER_OK);
    coff_object_destroy(object);
    return image;
}

static void test_module(void) {
    closure_t closure;
    uint8_t *image = encode(&closure, 2);
    assert(test_u16(image) == LD_COFF_MACHINE_ARM64);

    test_section_t text = test_section(image, ".text");
    assert(closure.text_count == 72 && text.size == 72U);
    assert(test_u32(text.data + 20U) == 0x90000000U); // the immediates are left to the linker
    assert(test_u32(text.data + 24U) == 0x91000000U);
    assert(test_u32(text.data + 28U) == 0xf9400001U);
    assert(test_u32(text.data + 32U) == 0xb4000001U);
    assert(test_u32(text.data + 36U) == 0x94000000U);
    assert(text.relocation_count == 5U);
    test_relocation(image, &text, 0, 20U, LD_COFF_REL_ARM64_PAGEBASE_REL21, "data");
    test_relocation(image, &text, 1, 24U, LD_COFF_REL_ARM64_PAGEOFFSET_12A, "data");
    test_relocation(image, &text, 2, 28U, LD_COFF_REL_ARM64_PAGEOFFSET_12L, "data");
    test_relocation(image, &text, 3, 32U, LD_COFF_REL_ARM64_BRANCH19, "end");
    test_relocation(image, &text, 4, 36U, LD_COFF_REL_ARM64_BRANCH26, "other");

    test_section_t pdata = test_section(image, ".pdata$entry");
    assert(pdata.size == 8U && pdata.relocation_count == 2U);
    test_relocation(image, &pdata, 0, 0U, LD_COFF_REL_ARM64_ADDR32NB, "entry");
    test_relocation(image, &pdata, 1, 4U, LD_COFF_REL_ARM64_ADDR32NB, "__nax_unwind_info$entry");

    // 18 instructions, 2 epilogues at instructions 10 and 14 with the codes from byte 8 on, 4 words of codes
    static const uint8_t expected[] = {
            0x12, 0x00, 0x80, 0x20, //
            0x0a, 0x00, 0x00, 0x02, //
            0x0e, 0x00, 0x00, 0x02, //
            0xc8, 0x02, 0xc0, 0x40, // save_regp x19, 16; alloc_m 1024
            0xe3, 0xe1, 0x81, 0xe4, // nop; set_fp; save_fplr_x 16; end
            0xc8, 0x02, 0xe1, 0x81, // save_regp x19, 16; set_fp; save_fplr_x 16
            0xe4, 0xe3, 0xe3, 0xe3, // end
    };
    test_section_t xdata = test_section(image, ".xdata$entry");
    assert(xdata.size == sizeof(expected) && memcmp(xdata.data, expected, sizeof(expected)) == 0);
    free(image);
}

// more epilogues than the 5 bits of the first word hold take a second word
static void test_extended_unwind(void) {
    closure_t closure;
    uint8_t *image = encode(&closure, 40);
    test_section_t xdata = test_section(image, ".xdata$entry");
    assert(xdata.size == (2U + 40U + 4U) * 4U);
    assert(test_u32(xdata.data) == closure.text_count / 4);
    assert(test_u32(xdata.data + 4U) == (40U | 4U << 16U));
    assert(test_u32(xdata.data + 8U + 39U * 4U) == (10U + 39U * 4U | 8U << 22U));
    free(image);
}

int main(void) {
    BUILD_ARCH = ARCH_ARM64;
    BUILD_OS = OS_WINDOWS;
    reg_init();
    symbol_init();
    test_module();
    test_extended_unwind();
    return 0;
}

#endif
