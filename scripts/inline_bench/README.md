# inline benchmarks

Sources for the numbers in `docs/inline_design.md`: builder chains of 3 / 8 / 40 steps, a rect intersection, a small
leaf fn with constant args, in `.x` (and the leaf in `.n`).

`run.sh [nax]` builds every source twice (`NAX_INLINE=0 NAX_AGG_OPT=0` baseline, then the defaults) and prints the
static size of the interesting fn (`ic.sh`: instructions, `bl`, loads and stores, macOS arm64) and, for the `hot_*`
sources, the run time. Benchmarks run on the benchmark machine only.

Switches: `NAX_INLINE=0` (`--no-inline`), `NAX_INLINE_N=0` (no inlining into `.n`), `NAX_AGG_OPT=0` (no SROA / copy
elimination), `NAX_INLINE_LOG=1` (`--inline-log`: every decision), `NAX_DEBUG_LIR=<symbol>` (dump the lir passes).
