#!/bin/sh
# Disassemble onepass output for one exported function:
#   scripts/disasm.sh file.wasm export_name [--opt=...] [--guard]
# The raw words are wrapped in .inst directives, assembled with clang and
# disassembled with otool (same toolchain as the encoder golden tests).
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
W=$1; NAME=$2; shift 2
T=$(mktemp -d)
"${ONEPASS:-$ROOT/build/onepass}" compile --dump "$T/code.bin" "$@" "$W" 2>"$T/syms" >/dev/null
start=$(awk -v n="$NAME" '$1==n {print $2}' "$T/syms")
[ -n "$start" ] || { echo "no export $NAME" >&2; exit 1; }
# ends at the next exported function (or the end of the buffer)
end=$(awk -v s="$start" '$2>s {print $2}' "$T/syms" | sort -n | head -1)
[ -n "$end" ] || end=$(wc -c < "$T/code.bin")
{ echo ".text"; dd if="$T/code.bin" bs=1 skip="$start" count=$((end - start)) 2>/dev/null | \
  od -An -v -tx4 | tr -s ' ' '\n' | grep . | sed 's/^/.inst 0x/'; } > "$T/f.s"
clang -c -arch arm64 "$T/f.s" -o "$T/f.o"
otool -tv "$T/f.o" | tail -n +3 | sed 's/^[0-9a-f]*\t//'
