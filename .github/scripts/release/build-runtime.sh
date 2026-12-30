#!/usr/bin/env bash
set -euo pipefail

# Builds lib/<target>/libruntime.a, which a program for that target is linked with.
target="${1:?usage: build-runtime.sh <target>}"

compiler=()
if [[ "${target}" == linux-riscv64 ]]; then
    # Ubuntu has no musl compiler for riscv64; zig brings its own musl. It writes
    # debug information unless -g0 says not to.
    compiler=(
        "-DCMAKE_C_COMPILER=zig;cc;-target;riscv64-linux-musl;-g0"
        "-DCMAKE_ASM_COMPILER=zig;cc;-target;riscv64-linux-musl;-g0"
        "-DCMAKE_AR=${PWD}/cmake/zig-ar.sh"
        "-DCMAKE_RANLIB=${PWD}/cmake/zig-ranlib.sh"
    )
fi

build_dir="build-runtime-${target}-release"
cmake -S runtime -B "${build_dir}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="${PWD}/cmake/${target}-toolchain.cmake" \
    ${compiler[@]+"${compiler[@]}"}
cmake --build "${build_dir}" --target runtime --parallel "$(getconf _NPROCESSORS_ONLN)"

test -s "lib/${target/-/_}/libruntime.a"
