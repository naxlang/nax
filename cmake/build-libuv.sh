#!/bin/sh
# Builds lib/linux_*/libuv.a and lib/windows_arm64/libuv.a from a release of libuv, with zig 0.14 as the C compiler:
#   cmake/build-libuv.sh linux_amd64 linux_arm64
# Each function is in a section of its own, so a program carries only the ones it uses.
set -eu

root=$(cd "$(dirname "$0")/.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# the sources of CMakeLists.txt for every system, for Linux and for Windows
common_sources="fs-poll idna inet random strscpy strtok thread-common threadpool timer uv-common uv-data-getter-setters
version"
linux_sources="unix/async unix/core unix/dl unix/fs unix/getaddrinfo unix/getnameinfo unix/loop-watcher unix/loop unix/pipe
unix/poll unix/process unix/random-devurandom unix/signal unix/stream unix/tcp unix/thread unix/tty unix/udp unix/proctitle
unix/linux unix/procfs-exepath unix/random-getrandom unix/random-sysctl-linux"
windows_sources="win/async win/core win/detect-wakeup win/dl win/error win/fs win/fs-event win/getaddrinfo win/getnameinfo
win/handle win/loop-watcher win/pipe win/thread win/poll win/process win/process-stdio win/signal win/snprintf win/stream
win/tcp win/tty win/udp win/util win/winapi win/winsock"

for name in "$@"; do
    case $name in
        linux_amd64) target=x86_64-linux-musl ;;
        linux_arm64) target=aarch64-linux-musl ;;
        linux_riscv64) target=riscv64-linux-musl ;;
        windows_arm64) target=aarch64-windows-gnu ;;
        *) echo "unknown target $name" >&2; exit 1 ;;
    esac
    case $name in
        linux_*)
            version=1.49.2 # as in include/uv/version.h
            sha256=8c10706bd2cf129045c42b94799a92df9aaa75d05f07e99cf083507239bae5a8
            sources="$common_sources $linux_sources"
            defines="-D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -D_LARGEFILE_SOURCE"
            ;;
        windows_*)
            version=1.52.1 # as in lib/windows_amd64/libuv.a
            sha256=66d511b9e6e334c0e62279eb234fbfb2b3110b1479c09b95b44c7afca8cff9e7
            sources="$common_sources $windows_sources"
            defines="-DWIN32_LEAN_AND_MEAN -D_CRT_DECLARE_NONSTDC_NAMES=0"
            ;;
    esac
    if [ ! -d "$work/libuv-v$version" ]; then
        curl -fsSL -o "$work/libuv.tar.gz" "https://dist.libuv.org/dist/v$version/libuv-v$version.tar.gz"
        echo "$sha256  $work/libuv.tar.gz" | shasum -a 256 -c - > /dev/null
        tar -xzf "$work/libuv.tar.gz" -C "$work"
    fi
    cd "$work/libuv-v$version"
    mkdir "$work/$name"
    for source in $sources; do
        zig cc -target $target -std=gnu11 -O2 -g0 -fno-sanitize=undefined -fno-strict-aliasing -fvisibility=hidden \
            -ffunction-sections -fdata-sections $defines \
            -Iinclude -Isrc -c "src/$source.c" -o "$work/$name/$(basename "$source").o"
    done
    rm -f "$root/lib/$name/libuv.a"
    zig ar rcs "$root/lib/$name/libuv.a" "$work/$name"/*.o
done
