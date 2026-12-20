#!/bin/sh
# Static size and run time of the inline benchmarks, inlining off and on. Run it on the benchmark machine (macmini).
#   scripts/inline_bench/run.sh [path/to/nax]
# NAX_INLINE=0 NAX_AGG_OPT=0 is the baseline, the default is everything on.
dir=$(cd "$(dirname "$0")" && pwd)
nax=${1:-$dir/../../build/nax}
nax=$(cd "$(dirname "$nax")" && pwd)/$(basename "$nax")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

run() { # file symbol
    f=$1
    sym=$2
    name=${f%.*}_${f##*.}
    for mode in base inline; do
        mkdir -p "$work/$name.$mode"
        cp "$dir/$f" "$work/$name.$mode/"
        # the binary is named after the entry file's dir, `main` for a single file
        if [ $mode = base ]; then
            (cd "$work/$name.$mode" && env NAX_INLINE=0 NAX_AGG_OPT=0 "$nax" build "$f" >/dev/null 2>&1)
        else
            (cd "$work/$name.$mode" && "$nax" build "$f" >/dev/null 2>&1)
        fi
        bin="$work/$name.$mode/main"
        [ -x "$bin" ] || { echo "$name $mode: build failed"; continue; }
        size=$(stat -f %z "$bin" 2>/dev/null || stat -c %s "$bin")
        if [ -n "$sym" ]; then
            static=$("$dir/ic.sh" "$bin" "$sym")
        else
            static=""
        fi
        if [ -n "$TIMED" ]; then
            start=$(perl -MTime::HiRes=time -e 'printf "%.3f", time')
            out=$("$bin")
            end=$(perl -MTime::HiRes=time -e 'printf "%.3f", time')
            echo "$name $mode: ${static} size=$size time=$(perl -e "printf '%.2f', $end - $start")s out=$out"
        else
            echo "$name $mode: ${static} size=$size"
        fi
    done
}

run chain3.x main.build
run chain8.x main.build
run chain40.x main.build
TIMED=1 run hot_chain.x main.build
TIMED=1 run hot_rect.x main.main
TIMED=1 run hot_leaf.x main.main
TIMED=1 run hot_leaf.n main.main
