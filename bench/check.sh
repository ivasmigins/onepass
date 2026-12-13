#!/bin/sh
# Differential check: every engine must reproduce the native program's output
# (stdout + stderr, timing lines filtered). Native is built with
# -ffp-contract=off so floating-point results are bit-identical to wasm.
ROOT=$(cd "$(dirname "$0")/.." && pwd)
B=$ROOT/build/bench
. "$ROOT/bench/args.sh"
filt() { grep -v -E "Total ticks|Total time|Iterations/Sec|CoreMark 1.0|Compiler (version|flags)|Memory location|data on heap|put data memory" ; }
fail=0
for w0 in "$B"/*.wasm; do
  n=$(basename "$w0" .wasm)
  a=$(bench_args "$n")
  w=$w0; nat="$B/$n.native"
  if [ -f "$B/check/$n.wasm" ]; then w="$B/check/$n.wasm"; nat="$B/check/$n.native"; fi
  exp=$("$nat" $a 2>&1 | filt | md5)
  for e in "$@"; do
    case $e in
      jit)       got=$("$ROOT/build/onepass" run --jit "$w" $a 2>&1 | filt | md5);;
      jit-guard) got=$("$ROOT/build/onepass" run --jit --guard "$w" $a 2>&1 | filt | md5);;
      interp)    got=$("$ROOT/build/onepass" run --interp "$w" $a 2>&1 | filt | md5);;
      wasmtime)  got=$(wasmtime run "$w" $a 2>&1 | filt | md5);;
      wasm3)     got=$(wasm3 "$w" $a 2>&1 | filt | md5);;
    esac
    if [ "$got" = "$exp" ]; then s=ok; else s=MISMATCH; fail=1; fi
    printf "%-20s %-10s %s\n" "$n" "$e" "$s"
  done
done
exit $fail
