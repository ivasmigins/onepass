#!/bin/sh
# Encoder golden test: our words vs clang's assembler, compared via otool -tv.
set -e
OUT=${1:-build/a64test}
mkdir -p "$OUT"
build/test_a64 "$OUT"
clang -c "$OUT/ref.s" -o "$OUT/ref.o"
clang -c "$OUT/ours.s" -o "$OUT/ours.o"
otool -tv "$OUT/ref.o"  | tail -n +3 > "$OUT/ref.txt"
otool -tv "$OUT/ours.o" | tail -n +3 > "$OUT/ours.txt"
total=$(grep -c "^0" "$OUT/ref.txt")
if diff "$OUT/ref.txt" "$OUT/ours.txt" > "$OUT/diff.txt"; then
  echo "a64 encoder: $total/$total instructions match clang -c + otool -tv"
else
  bad=$(grep -c '^<' "$OUT/diff.txt" || true)
  echo "a64 encoder: $bad/$total MISMATCHES"; cat "$OUT/diff.txt"; exit 1
fi
