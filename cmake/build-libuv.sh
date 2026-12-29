#!/bin/sh
# Builds lib/linux_*/libuv.a from a release of libuv, with zig 0.14 as the C compiler:
#   cmake/build-libuv.sh linux_amd64 linux_arm64
# Each function is in a section of its own, so a program carries only the ones it uses.
set -eu

version=1.49.2 # as in include/uv/version.h
sha256=8c10706bd2cf129045c42b94799a92df9aaa75d05f07e99cf083507239bae5a8

root=$(cd "$(dirname "$0")/.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

curl -fsSL -o "$work/libuv.tar.gz" "https://dist.libuv.org/dist/v$version/libuv-v$version.tar.gz"
echo "$sha256  $work/libuv.tar.gz" | shasum -a 256 -c - > /dev/null
tar -xzf "$work/libuv.tar.gz" -C "$work"
cd "$work/libuv-v$version"

# the sources of CMakeLists.txt for Linux
sources="fs-poll idna inet random strscpy strtok thread-common threadpool timer uv-common uv-data-getter-setters version
unix/async unix/core unix/dl unix/fs unix/getaddrinfo unix/getnameinfo unix/loop-watcher unix/loop unix/pipe unix/poll
unix/process unix/random-devurandom unix/signal unix/stream unix/tcp unix/thread unix/tty unix/udp unix/proctitle
unix/linux unix/procfs-exepath unix/random-getrandom unix/random-sysctl-linux"

for name in "$@"; do
    case $name in
        linux_amd64) target=x86_64-linux-musl ;;
        linux_arm64) target=aarch64-linux-musl ;;
        linux_riscv64) target=riscv64-linux-musl ;;
        *) echo "unknown target $name" >&2; exit 1 ;;
    esac
    mkdir "$work/$name"
    for source in $sources; do
        zig cc -target $target -std=gnu11 -O2 -g0 -fno-sanitize=undefined -fno-strict-aliasing -fvisibility=hidden \
            -ffunction-sections -fdata-sections -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -D_LARGEFILE_SOURCE \
            -Iinclude -Isrc -c "src/$source.c" -o "$work/$name/$(basename "$source").o"
    done
    rm -f "$root/lib/$name/libuv.a"
    zig ar rcs "$root/lib/$name/libuv.a" "$work/$name"/*.o
done
