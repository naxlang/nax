set(CMAKE_SYSTEM_PROCESSOR arm64)
set(NAX_WINDOWS_ZIG_TARGET aarch64-windows-gnu)
set(RUST_TARGET aarch64-pc-windows-gnullvm)
include("${CMAKE_CURRENT_LIST_DIR}/windows-toolchain.cmake")
