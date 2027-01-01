#include "coff_arm64.h"

#include "coff_adapter.h"
#include "src/binary/arch/arm64.h"

#define COFF_ARM64_UNWIND_END 0xe4U
#define COFF_ARM64_UNWIND_NOP 0xe3U
#define COFF_ARM64_MAX_UNWIND_CODES 64U

/* The unwind codes of a function, one for each instruction of its prologue and of its epilogue. */
typedef struct {
    uint32_t prologue[COFF_ARM64_MAX_UNWIND_CODES];
    uint32_t prologue_count;
    uint32_t epilogue[COFF_ARM64_MAX_UNWIND_CODES];
    uint32_t epilogue_count;
    slice_t *epilogue_offsets; // uint64_t, where the epilogues start in the function, all of the same codes
    bool in_epilogue;
} coff_arm64_unwind_t;

static void coff_arm64_note_unwind(coff_arm64_unwind_t *unwind,
                                   const arm64_asm_inst_t *operation,
                                   uint64_t offset) {
    if (!operation->epilogue) {
        assert(unwind->prologue_count < COFF_ARM64_MAX_UNWIND_CODES);
        unwind->prologue[unwind->prologue_count++] = operation->unwind;
        return;
    }

    if (!unwind->in_epilogue)
        slice_push(unwind->epilogue_offsets, (void *) (uintptr_t) offset);
    unwind->in_epilogue = operation->unwind != COFF_ARM64_UNWIND_END;
    if (unwind->epilogue_offsets->count > 1) return;
    assert(unwind->epilogue_count < COFF_ARM64_MAX_UNWIND_CODES);
    unwind->epilogue[unwind->epilogue_count++] = operation->unwind;
}

/* A code is one, two or four bytes, the first byte tells how many follow. */
static size_t coff_arm64_put_code(uint8_t *bytes, size_t size, uint32_t code) {
    if (code > UINT16_MAX) {
        bytes[size++] = (uint8_t) (code >> 24U);
        bytes[size++] = (uint8_t) (code >> 16U);
    }
    if (code > UINT8_MAX) bytes[size++] = (uint8_t) (code >> 8U);
    bytes[size++] = (uint8_t) code;
    return size;
}

/*
 * The .xdata record of a function, https://learn.microsoft.com/cpp/build/arm64-exception-handling#xdata-records:
 * a header, where each epilogue starts, the codes of the prologue from its last instruction to its first and the
 * codes of an epilogue
 */
static coff_writer_status_t coff_arm64_emit_unwind(
        coff_adapter_t *context, const closure_t *closure,
        const coff_arm64_unwind_t *unwind, uint64_t function_size) {
    // the record holds the length in 18 bits, in units of 4 bytes
    if (function_size >= 1U << 20U) {
        return coff_adapter_fail(context, COFF_WRITER_UNSUPPORTED,
                                 "function '%s' is longer than 1 MiB",
                                 closure->linkident);
    }

    uint8_t codes[2U * COFF_ARM64_MAX_UNWIND_CODES * 4U + 4U];
    size_t size = 0U;
    for (uint32_t i = unwind->prologue_count; i > 0U; i--)
        size = coff_arm64_put_code(codes, size, unwind->prologue[i - 1U]);
    codes[size++] = COFF_ARM64_UNWIND_END;
    const uint32_t epilogue_index = (uint32_t) size;
    for (uint32_t i = 0U; i < unwind->epilogue_count; i++)
        size = coff_arm64_put_code(codes, size, unwind->epilogue[i]);
    while (size % 4U != 0U) codes[size++] = COFF_ARM64_UNWIND_NOP;

    const uint32_t epilogue_count = (uint32_t) unwind->epilogue_offsets->count;
    const uint32_t code_words = (uint32_t) size / 4U;
    const bool extended = epilogue_count > 31U || code_words > 31U;
    const size_t word_count = (extended ? 2U : 1U) + epilogue_count;
    uint8_t *record = mallocz(word_count * 4U + size);
    uint32_t *words = (uint32_t *) record;
    words[0] = (uint32_t) (function_size / 4U);
    if (extended) {
        words[1] = epilogue_count | code_words << 16U;
    } else {
        words[0] |= epilogue_count << 22U | code_words << 27U;
    }
    for (uint32_t i = 0U; i < epilogue_count; i++) {
        uint64_t offset = (uint64_t) (uintptr_t) unwind->epilogue_offsets->take[i];
        words[word_count - epilogue_count + i] = (uint32_t) (offset / 4U) | epilogue_index << 22U;
    }
    memcpy(record + word_count * 4U, codes, size);
    return coff_adapter_emit_unwind(context, closure->linkident, record, word_count * 4U + size);
}

static uint16_t coff_arm64_relocation_type(const arm64_asm_inst_t *operation,
                                           arm64_asm_operand_t *operand) {
    switch (operation->raw_opcode) {
        case R_B:
        case R_BL:
            return LD_COFF_REL_ARM64_BRANCH26;
        case R_ADRP:
            return LD_COFF_REL_ARM64_PAGEBASE_REL21;
        case R_ADD:
            assert(arm64_get_reloc_type(operand) == ASM_ARM64_RELOC_LO12);
            return LD_COFF_REL_ARM64_PAGEOFFSET_12A;
        default:
            break;
    }
    if (arm64_is_branch_op((arm64_asm_inst_t *) operation)) return LD_COFF_REL_ARM64_BRANCH19;
    assert(arm64_get_reloc_type(operand) == ASM_ARM64_RELOC_LO12);
    return LD_COFF_REL_ARM64_PAGEOFFSET_12L;
}

static coff_writer_status_t coff_arm64_emit_instruction(
        coff_adapter_t *context, closure_t *closure,
        arm64_asm_inst_t *operation, uint64_t *closure_size) {
    arm64_asm_operand_t *operand = arm64_extract_symbol_operand(operation);
    char *symbol = operand ? arm64_get_symbol_name(operand) : NULL;
    bool branch = arm64_is_call_op(operation) || arm64_is_branch_op(operation);
    uint32_t symbol_index = COFF_SYMBOL_INDEX_NONE;
    uint16_t relocation = 0U;
    coff_writer_status_t status;
    if (symbol) {
        bool is_local = operand->type == ARM64_ASM_OPERAND_SYMBOL && operand->symbol.is_local;
        status = coff_object_get_or_add_symbol_reference(
                context->object, symbol, !is_local,
                branch ? COFF_SYMBOL_TYPE_FUNCTION : 0U, &symbol_index);
        if (status != COFF_WRITER_OK) return coff_adapter_status(context, status);
        relocation = coff_arm64_relocation_type(operation, operand);
        if (branch) arm64_rewrite_rel_symbol(operation, operand, 0);
    }

    uint8_t encoded_size = 0U;
    uint32_t instruction = arm64_asm_inst_encoding(operation, &encoded_size);
    uint8_t bytes[4] = {(uint8_t) instruction, (uint8_t) (instruction >> 8U),
                        (uint8_t) (instruction >> 16U), (uint8_t) (instruction >> 24U)};
    uint32_t offset = 0U;
    status = coff_section_append(context->text, bytes, encoded_size, 1U, &offset);
    if (status != COFF_WRITER_OK) return coff_adapter_status(context, status);
    *closure_size += encoded_size;

    if (arm64_is_call_op(operation) && is_panic_site(symbol))
        closure_call_site(closure, *closure_size, operation->line, operation->column);
    if (!symbol) return COFF_WRITER_OK;
    return coff_adapter_status(context, coff_section_add_relocation(
                                                context->text, offset, symbol_index, relocation));
}

static coff_writer_status_t coff_arm64_emit_closure(coff_adapter_t *context,
                                                    closure_t *closure) {
    coff_arm64_unwind_t unwind = {.epilogue_offsets = slice_new()};
    uint64_t size = 0U;
    for (int i = 0; i < closure->asm_operations->count; i++) {
        arm64_asm_inst_t *operation = closure->asm_operations->take[i];
        if (operation->unwind) coff_arm64_note_unwind(&unwind, operation, size);

        coff_writer_status_t status;
        if (operation->raw_opcode == R_RAW) {
            status = coff_adapter_emit_raw(context, operation->raw, &size);
        } else if (operation->raw_opcode == R_LABEL) {
            arm64_asm_operand_symbol_t *symbol = &operation->operands[0]->symbol;
            status = coff_adapter_define_label(context, symbol->name, symbol->is_local);
        } else {
            status = coff_arm64_emit_instruction(context, closure, operation, &size);
        }
        if (status != COFF_WRITER_OK) return status;
    }

    // the code of an inst may be of any length, the next fn starts at a multiple of 4 again
    const uint64_t padding = -size % 4U;
    coff_writer_status_t status = coff_section_append_zeros(context->text, padding, 1U, NULL);
    if (status != COFF_WRITER_OK) return coff_adapter_status(context, status);
    closure->text_count = size + padding;
    if (unwind.prologue_count == 0U) return COFF_WRITER_OK;
    return coff_arm64_emit_unwind(context, closure, &unwind, closure->text_count);
}

coff_writer_status_t coff_encode_arm64_module(
        coff_object_t *object, module_t *module, char *error,
        size_t error_capacity) {
    coff_adapter_t context;
    coff_writer_status_t status = coff_adapter_init(&context, object, module, error, error_capacity);
    if (status != COFF_WRITER_OK) return status;
    status = coff_adapter_emit_globals(&context, NULL);
    for (int i = 0; status == COFF_WRITER_OK && i < module->closures->count; i++)
        status = coff_arm64_emit_closure(&context, module->closures->take[i]);
    if (status == COFF_WRITER_OK) status = coff_adapter_patch_raw(&context);
    return status;
}
