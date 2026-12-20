#!/bin/sh
# usage: ic.sh <binary> <symbol> [dump]
# Static size of one fn of a built program: instructions, calls (bl) and loads/stores. macOS arm64 only (otool).
bin=$1
sym=$2
otool -tV "$bin" | awk -v s="_$sym:" -v dump="$3" '
  $0==s {f=1; next}
  f && /^_[^ ]*:$/ {exit}
  f { n++; if ($0 ~ /\tbl\t/) bl++; if ($0 ~ /\t(ldr|str|ldp|stp)/) ls++; if (dump) print }
  END { printf "%s insns=%d bl=%d ldst=%d\n", s, n, bl, ls }'
