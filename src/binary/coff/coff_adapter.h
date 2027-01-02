#ifndef NAX_BINARY_COFF_ADAPTER_H
#define NAX_BINARY_COFF_ADAPTER_H

/*
 * What the instruction-to-COFF adapters of AMD64 and ARM64 share: globals,
 * labels, raw instructions and the placing of unwind records.
 *
 * Sources:
 *   llvm/lib/MC/WinCOFFObjectWriter.cpp
 *   llvm/lib/MC/MCWin64EH.cpp
 * Upstream commit: c58ba1cf51d2886994da7e667a05c1bfe4f4396b
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
 */

#include "coff_writer.h"

#include "src/lir.h"

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    coff_object_t *object;
    module_t *module;
    coff_section_t *text;
    coff_section_t *data;
    table_t *label_offsets; // label -> uint64_t*, its offset in .text
    slice_t *raw_fixups;
    struct coff_amd64_unwind_plan *unwind_plans; // of AMD64, ARM64 reads the codes of the instructions
    size_t unwind_plan_count;
    char *error;
    size_t error_capacity;
} coff_adapter_t;

/* Sets the error text and returns status. */
coff_writer_status_t coff_adapter_fail(coff_adapter_t *context,
                                       coff_writer_status_t status,
                                       const char *format, ...);

/* Returns status, and when it is a failure takes its text from the object. */
coff_writer_status_t coff_adapter_status(coff_adapter_t *context,
                                         coff_writer_status_t status);

coff_writer_status_t coff_adapter_init(coff_adapter_t *context,
                                       coff_object_t *object, module_t *module,
                                       char *error, size_t error_capacity);

/* Appends the global data of the module, but the globals that skip names. */
coff_writer_status_t coff_adapter_emit_globals(
        coff_adapter_t *context, bool (*skip)(const char *name));

/* Defines a label at the end of .text. */
coff_writer_status_t coff_adapter_define_label(coff_adapter_t *context,
                                               char *name, bool is_local);

/*
 * The machine code of an inst. One that takes a label is first run with label
 * offset 0, which fixes its length, and patched once every label is placed.
 */
coff_writer_status_t coff_adapter_emit_raw(coff_adapter_t *context,
                                           lir_op_t *op,
                                           uint64_t *closure_size);
coff_writer_status_t coff_adapter_patch_raw(coff_adapter_t *context);

/*
 * Places the unwind info of the function that ends at the end of .text in
 * .xdata$<function> and its RUNTIME_FUNCTION in .pdata$<function>, xdata as an
 * associative COMDAT child of the pdata COMDAT.
 */
coff_writer_status_t coff_adapter_emit_unwind(
        coff_adapter_t *context, const char *function_name,
        const uint8_t *unwind_info, size_t unwind_info_size);

/*
 * Creates a standard object for the target, encodes module, writes
 * output_path, and on success stores a copied output path in
 * module->object_file.
 */
coff_writer_status_t coff_assembler_module(module_t *module,
                                           const char *output_path,
                                           char *error,
                                           size_t error_capacity);

#ifdef __cplusplus
}
#endif

#endif
