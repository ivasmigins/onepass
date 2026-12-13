#!/bin/sh
# Trap tests: each tests/traps/*.wat states its expected outcome in a
# ";; expect:" line (a trap message, "ok", or "exit N"). Every file runs under
# the interpreter, the JIT with explicit bounds checks, and the JIT with guard pages.
ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT=$ROOT/build/traps
mkdir -p "$OUT"
pass=0; fail=0
for f in "$ROOT"/tests/traps/*.wat; do
  n=$(basename "$f" .wat)
  exp=$(sed -n 's/^;; expect: //p' "$f" | head -1)
  wat2wasm "$f" -o "$OUT/$n.wasm" || { echo "FAIL $n (wat2wasm)"; fail=$((fail+1)); continue; }
  for mode in "--interp" "--jit" "--jit --guard"; do
    err=$("$ROOT/build/onepass" run $mode "$OUT/$n.wasm" 2>&1 >/dev/null); rc=$?
    case $exp in
      ok)     [ $rc -eq 0 ] && ok=1 || ok=0;;
      exit*)  [ $rc -eq "${exp#exit }" ] && ok=1 || ok=0;;
      *)      [ "$err" = "onepass: trap: $exp" ] && [ $rc -gt 128 ] && ok=1 || ok=0;;
    esac
    if [ $ok = 1 ]; then pass=$((pass+1)); else fail=$((fail+1)); echo "FAIL $n [$mode] expected '$exp', got rc=$rc '$err'"; fi
  done
done
echo "trap tests: $pass passed, $fail failed"
[ $fail -eq 0 ]
