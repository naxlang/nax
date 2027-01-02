#include "coff_adapter.h"

#include "coff_amd64.h"
#include "coff_arm64.h"
#include "src/macro/expand.h"

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

coff_writer_status_t coff_adapter_fail(coff_adapter_t *context,
                                       coff_writer_status_t status,
                                       const char *format, ...) {
    if (context && context->error && context->error_capacity != 0U) {
        va_list arguments;
        va_start(arguments, format);
        vsnprintf(context->error, context->error_capacity, format, arguments);
        va_end(arguments);
    }
    return status;
}

coff_writer_status_t coff_adapter_status(coff_adapter_t *context,
                                         coff_writer_status_t status) {
    if (status == COFF_WRITER_OK || !context || !context->error ||
        context->error_capacity == 0U)
        return status;
    const char *message = coff_object_last_error(context->object);
    if (message && *message)
        snprintf(context->error, context->error_capacity, "%s", message);
    else
        snprintf(context->error, context->error_capacity, "%s",
                 coff_writer_status_string(status));
    return status;
}

coff_writer_status_t coff_adapter_init(coff_adapter_t *context,
                                       coff_object_t *object, module_t *module,
                                       char *error, size_t error_capacity) {
    if (error && error_capacity != 0U) error[0] = '\0';
    *context = (coff_adapter_t) {
            .object = object,
            .module = module,
            .text = coff_object_text(object),
            .data = coff_object_data(object),
            .error = error,
            .error_capacity = error_capacity,
    };
    if (!object || !module || !context->text || !context->data) {
        return coff_adapter_fail(
                context, COFF_WRITER_INVALID_ARGUMENT,
                "COFF adapter requires an object with .text and .data");
    }
    context->label_offsets = table_new();
    context->raw_fixups = slice_new();
    return COFF_WRITER_OK;
}

coff_writer_status_t coff_adapter_emit_globals(
        coff_adapter_t *context, bool (*skip)(const char *name)) {
    const uint16_t addr64 = coff_data_relocation_type(context->object, COFF_DATA_ADDR64);
    for (int i = 0; i < context->module->asm_global_symbols->count; i++) {
        const asm_global_symbol_t *symbol =
                context->module->asm_global_symbols->take[i];
        if (skip && skip(symbol->name)) continue;
        uint32_t offset = 0U;
        uint32_t alignment = symbol->alignment ? symbol->alignment : 1U;
        bool zero = asm_global_symbol_is_zero(symbol);
        coff_section_t *section = zero ? coff_object_bss(context->object) : context->data;
        coff_writer_status_t status = coff_section_append(
                section, zero ? NULL : symbol->value, symbol->size, alignment, &offset);
        if (status != COFF_WRITER_OK)
            return coff_adapter_status(context, status);
        status = coff_object_define_symbol(
                context->object, symbol->name, section, offset, 0U,
                LD_COFF_STORAGE_CLASS_EXTERNAL, NULL);
        if (status != COFF_WRITER_OK)
            return coff_adapter_status(context, status);

        // the addresses in the symbol, such as a vtable's. a fn defined later in the module turns the
        // reference into its definition
        for (int j = 0; symbol->relocs && j < symbol->relocs->count; j++) {
            const asm_global_reloc_t *reloc = symbol->relocs->take[j];
            uint32_t symbol_index = 0U;
            status = coff_object_get_or_add_symbol_reference(
                    context->object, reloc->name, true,
                    reloc->is_fn ? COFF_SYMBOL_TYPE_FUNCTION : 0U,
                    &symbol_index);
            if (status != COFF_WRITER_OK)
                return coff_adapter_status(context, status);
            status = coff_section_add_relocation_with_addend(
                    context->data, offset + (uint32_t) reloc->offset,
                    symbol_index, addr64, reloc->addend);
            if (status != COFF_WRITER_OK)
                return coff_adapter_status(context, status);
        }
    }
    return COFF_WRITER_OK;
}

coff_writer_status_t coff_adapter_define_label(coff_adapter_t *context,
                                               char *name, bool is_local) {
    uint64_t *offset = NEW(uint64_t);
    *offset = coff_section_size(context->text);
    table_set(context->label_offsets, name, offset);
    coff_writer_status_t status = coff_object_define_symbol(
            context->object, name, context->text, (uint32_t) *offset,
            COFF_SYMBOL_TYPE_FUNCTION,
            is_local ? LD_COFF_STORAGE_CLASS_STATIC
                     : LD_COFF_STORAGE_CLASS_EXTERNAL,
            NULL);
    return coff_adapter_status(context, status);
}

typedef struct {
    lir_op_t *op;
    uint32_t offset;
    uint64_t count;
} coff_raw_fixup_t;

coff_writer_status_t coff_adapter_emit_raw(coff_adapter_t *context,
                                           lir_op_t *op,
                                           uint64_t *closure_size) {
    uint64_t count = 0;
    uint8_t *bytes = macro_encode(op, 0, &count);
    uint32_t offset = 0U;
    coff_writer_status_t status = coff_section_append(context->text, bytes, count, 1U, &offset);
    if (status != COFF_WRITER_OK) return coff_adapter_status(context, status);
    *closure_size += count;

    if (lir_op_raw_label(op)) {
        coff_raw_fixup_t *fixup = NEW(coff_raw_fixup_t);
        fixup->op = op;
        fixup->offset = offset;
        fixup->count = count;
        slice_push(context->raw_fixups, fixup);
    }
    return COFF_WRITER_OK;
}

coff_writer_status_t coff_adapter_patch_raw(coff_adapter_t *context) {
    for (int i = 0; i < context->raw_fixups->count; i++) {
        coff_raw_fixup_t *fixup = context->raw_fixups->take[i];
        uint64_t *label_offset = table_get(context->label_offsets, lir_op_raw_label(fixup->op));
        assert(label_offset);
        uint8_t *bytes = macro_encode(fixup->op, (int64_t) *label_offset - (int64_t) fixup->offset, &fixup->count);
        coff_writer_status_t status = coff_section_write(context->text, fixup->offset, bytes, fixup->count);
        if (status != COFF_WRITER_OK) return coff_adapter_status(context, status);
    }
    return COFF_WRITER_OK;
}

coff_writer_status_t coff_adapter_emit_unwind(
        coff_adapter_t *context, const char *function_name,
        const uint8_t *unwind_info, size_t unwind_info_size) {
    coff_object_t *object = context->object;
    char *xdata_symbol = dsprintf("__nax_unwind_info$%s", function_name);
    char *pdata_leader = dsprintf("__nax_pdata$%s", function_name);
    const uint32_t characteristics =
            LD_COFF_SCN_CNT_INITIALIZED_DATA | LD_COFF_SCN_MEM_READ;
    coff_section_t *pdata = NULL;
    coff_section_t *xdata = NULL;
    coff_writer_status_t status = coff_object_add_section(
            object, dsprintf(".pdata$%s", function_name), characteristics, 4U, &pdata);
    if (status != COFF_WRITER_OK) goto failure;
    status = coff_object_add_section(
            object, dsprintf(".xdata$%s", function_name), characteristics, 4U, &xdata);
    if (status != COFF_WRITER_OK) goto failure;
    status = coff_section_append(xdata, unwind_info, unwind_info_size, 4U, NULL);
    if (status != COFF_WRITER_OK) goto failure;

    /* begin, end (AMD64 only, the unwind info of ARM64 has the length), unwind info */
    uint32_t symbols[3];
    size_t count = 0U;
    status = coff_object_get_or_add_symbol_reference(
            object, function_name, true, COFF_SYMBOL_TYPE_FUNCTION, &symbols[count++]);
    if (status != COFF_WRITER_OK) goto failure;
    if (coff_object_machine(object) == LD_COFF_MACHINE_AMD64) {
        status = coff_object_define_symbol(
                object, dsprintf("__nax_unwind_end$%s", function_name), context->text,
                coff_section_size(context->text), COFF_SYMBOL_TYPE_FUNCTION,
                LD_COFF_STORAGE_CLASS_STATIC, &symbols[count++]);
        if (status != COFF_WRITER_OK) goto failure;
    }
    status = coff_object_add_defined_symbol(
            object, xdata_symbol, xdata, 0U, 0U, LD_COFF_STORAGE_CLASS_STATIC, &symbols[count++]);
    if (status != COFF_WRITER_OK) goto failure;
    status = coff_section_append_zeros(pdata, count * 4U, 4U, NULL);
    if (status != COFF_WRITER_OK) goto failure;
    for (size_t i = 0U; i < count; i++) {
        status = coff_section_add_relocation(
                pdata, (uint32_t) i * 4U, symbols[i],
                coff_data_relocation_type(object, COFF_DATA_ADDR32NB));
        if (status != COFF_WRITER_OK) goto failure;
    }

    status = coff_object_mark_comdat(object, pdata, LD_COFF_COMDAT_ANY, NULL,
                                     pdata_leader, 0U, NULL, NULL);
    if (status != COFF_WRITER_OK) goto failure;
    status = coff_object_mark_comdat(object, xdata, LD_COFF_COMDAT_ASSOCIATIVE,
                                     pdata, NULL, 0U, NULL, NULL);
failure:
    return coff_adapter_status(context, status);
}

coff_writer_status_t coff_assembler_module(module_t *module,
                                           const char *output_path,
                                           char *error,
                                           size_t error_capacity) {
    if (error && error_capacity != 0U) error[0] = '\0';
    if (!module || !output_path || !*output_path) {
        if (error && error_capacity != 0U)
            snprintf(error, error_capacity,
                     "COFF module or output path is invalid");
        return COFF_WRITER_INVALID_ARGUMENT;
    }
    const bool arm64 = BUILD_ARCH == ARCH_ARM64;
    coff_object_t *object = arm64 ? coff_object_create_arm64(module->source_path)
                                  : coff_object_create_amd64(module->source_path);
    if (!object) {
        if (error && error_capacity != 0U)
            snprintf(error, error_capacity,
                     "out of memory creating COFF object");
        return COFF_WRITER_OUT_OF_MEMORY;
    }
    coff_writer_status_t status =
            arm64 ? coff_encode_arm64_module(object, module, error, error_capacity)
                  : coff_encode_amd64_module_ex(object, module, error, error_capacity);
    if (status == COFF_WRITER_OK) {
        status = coff_object_write_file(object, output_path);
        if (status != COFF_WRITER_OK && error && error_capacity != 0U)
            snprintf(error, error_capacity, "%s",
                     coff_object_last_error(object));
    }
    if (status == COFF_WRITER_OK) {
        const size_t length = strlen(output_path);
        char *copy = malloc(length + 1U);
        if (!copy) {
            status = COFF_WRITER_OUT_OF_MEMORY;
            if (error && error_capacity != 0U)
                snprintf(error, error_capacity,
                         "out of memory recording COFF object path");
        } else {
            memcpy(copy, output_path, length + 1U);
            module->object_file = copy;
        }
    }
    coff_object_destroy(object);
    return status;
}
