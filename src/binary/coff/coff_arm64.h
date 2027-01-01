#ifndef NAX_BINARY_COFF_ARM64_H
#define NAX_BINARY_COFF_ARM64_H

/*
 * Nax ARM64 instruction-to-COFF adapter.
 *
 * Sources:
 *   llvm/lib/Target/AArch64/MCTargetDesc/AArch64WinCOFFObjectWriter.cpp
 *   llvm/lib/MC/MCWin64EH.cpp, ARM64EmitUnwindInfo
 * Upstream commit: c58ba1cf51d2886994da7e667a05c1bfe4f4396b
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
 */

#include "coff_writer.h"

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct module_t module_t;

/*
 * Encodes one Nax module into an existing ARM64 COFF object. A branch uses
 * BRANCH26 or BRANCH19, an address PAGEBASE_REL21 with PAGEOFFSET_12A or _12L.
 *
 * A function whose prologue instructions carry unwind codes gets an .xdata
 * record in `.xdata$<function>` and a two-field RUNTIME_FUNCTION in
 * `.pdata$<function>`. One without is a leaf to Windows: its return address is
 * in lr and it does not move sp.
 *
 * This is a one-shot lowering operation: as with the existing ELF/Mach-O ARM64
 * paths, symbolic operands are rewritten in place for machine encoding.
 */
coff_writer_status_t coff_encode_arm64_module(
        coff_object_t *object, module_t *module, char *error,
        size_t error_capacity);

#ifdef __cplusplus
}
#endif

#endif
