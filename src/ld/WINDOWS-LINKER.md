# Nax Windows linker

Nax's Windows backend is a native, pure-C COFF/PE linker. It is a third
backend next to the existing ELF and Mach-O linkers; it does not link against
LLVM, LLD, the Windows SDK, or a host linker.

## Target contract

The supported targets are `windows_amd64` and `windows_arm64`. They emit a
deterministic PE32+ console executable with these fixed defaults:

- machine: AMD64 or ARM64
- image base: `0x140000000`
- section alignment: `0x1000`
- file alignment: `0x200`
- entry symbol: `mainCRTStartup`
- subsystem: Windows CUI
- timestamp: zero
- stack reserve/commit: 8 MiB / 64 KiB
- heap reserve/commit: 1 MiB / 4 KiB
- ASLR, high-entropy VA, NX, large-address-aware, and terminal-server-aware
  flags enabled

`nax build --target windows_amd64 main.n`, or `windows_arm64`, uses the built-in linker by
default and writes `main.exe` unless `-o` is provided. The final-user build
path must not execute Clang, LLD, `link.exe`, MinGW `ld`, Zig, or `ar`.

## Ordinary-link scope

The backend accepts COFF objects of the machine it links for, BigObj objects, GNU/BSD/MS archives,
short import objects, and the controlled Nax Windows sysroot. It implements
lazy archive extraction, strong/weak/common/import symbols, COMDAT and
associative COMDAT selection, `$` subsection ordering, AMD64 and ARM64 relocations,
imports/IAT/thunks, TLS, `.pdata`/`.xdata`, base relocations, DWARF section
retention, resources from a COFF object, and deterministic map output.

The icon, the version and the manifest of a program are resources: compile the
`.rc` file to a COFF object (`windres app.rc app.obj`, or
`zig rc /:output-format coff /:target x64 app.rc app.obj`) and link it with
`--ldflags "app.obj"`. There can be one such object. A `.res` file is not read.

LLVM bitcode and COFF objects containing LTCG data are rejected with a
diagnostic instructing the producer to rebuild with `-fno-lto`.

The first release deliberately does not implement LTO/LTCG, PDB or CodeView
type merging, incremental linking, DLL/export generation, `.res` files,
delay imports, CFG/load-config rewriting, Authenticode, ICF, PGO,
ARM64EC, 32-bit targets, or range extension thunks: an ARM64 branch that does
not reach its target is an error.

## LLD provenance boundary

The implementation uses the following source tree only as an algorithm and
differential-testing reference:

```text
llvm-project commit c58ba1cf51d2886994da7e667a05c1bfe4f4396b
```

The selectively translated semantic areas are:

- `lld/COFF/COFFLinkerContext.*`
- `lld/COFF/InputFiles.*`
- `lld/COFF/Symbols.*` and `lld/COFF/SymbolTable.*`
- `lld/COFF/Chunks.*`
- `lld/COFF/MarkLive.*` for COMDAT/associative liveness only
- `lld/COFF/MinGW.*` for sysroot-required GNU compatibility
- `lld/COFF/Writer.*`
- `lld/COFF/MapFile.*`

`LTO.*`, PDB/CodeView/MSF code, the full driver/options layer, ICF and
call-graph sorting, DLL export and `.res` paths, and targets other than AMD64
and ARM64 are not translated. LLVM containers and class hierarchies are replaced with Nax's
C containers, arenas, tagged unions, and explicit dispatch. Input parsing is
performed through checked little-endian readers rather than casting untrusted
buffers.

Files derived from LLVM semantics identify the original upstream file and
commit and carry:

```text
SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
```

LLVM and Zig source trees under `temps/` are development references and are
not installed or shipped as part of Nax.

## Sysroot contract

`lib/windows_amd64` and `lib/windows_arm64` are versioned, prebuilt sysroots.
Release production may use the locked Zig/Clang toolchain, but ordinary Nax
builds only read the resulting `.obj`, `.a`, and `.lib` files. Every sysroot
object is built for `x86_64-w64-windows-gnu` or `aarch64-w64-windows-gnu` with
LTO and sanitizers disabled and with unwind tables enabled.

A sysroot directory contains only the linker inputs required by the ordinary
build: CRT/startup objects, static archives, and Windows/UCRT import libraries.
The build does not require a generated capability manifest or a source-lock
metadata file.

Third-party runtimes are linked statically. A Nax executable may import
Windows system DLLs and UCRT API-set DLLs, but it must not depend on Nax,
libuv, mbedTLS, `libwinpthread-1.dll`, `libgcc_s*.dll`, or `libstdc++*.dll`.
