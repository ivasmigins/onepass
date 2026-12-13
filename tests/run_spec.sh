#!/bin/sh
# Convert the pinned spec testsuite with wast2json and run it on both engines.
set -e
SPEC=third_party/spec-tests
OUT=build/spec
[ -d "$SPEC" ] || { echo "missing $SPEC (run scripts/fetch_deps.sh)"; exit 1; }
for f in "$SPEC"/*.wast; do
  b=$(basename "$f" .wast)
  mkdir -p "$OUT/$b"
  if [ ! -f "$OUT/$b/$b.json" ]; then
    (cd "$OUT/$b" && wast2json --disable-multi-value --disable-reference-types \
        --disable-bulk-memory --disable-simd "../../../$f" -o "$b.json" >/dev/null)
  fi
done
build/spectest "$@" "$OUT"/*/*.json
