#!/bin/sh
# Download everything third-party into the git-ignored third_party/ directory.
# Nothing is installed system-wide. Competing engines come from Homebrew
# (brew install wabt wasmtime wasm3) and node must be on PATH.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$ROOT/third_party" && cd "$ROOT/third_party"

# wasi-sdk 35 (clang 23) for building the benchmarks
if [ ! -x wasi-sdk/bin/clang ]; then
  curl -sL -o wasi-sdk.tar.gz https://github.com/WebAssembly/wasi-sdk/releases/download/wasi-sdk-35/wasi-sdk-35.0-arm64-macos.tar.gz
  mkdir -p wasi-sdk && tar xzf wasi-sdk.tar.gz -C wasi-sdk --strip-components=1 && rm wasi-sdk.tar.gz
  xattr -dr com.apple.quarantine wasi-sdk 2>/dev/null || true
fi

# Official spec tests, pinned to a commit before multi-value/reference types landed
SPEC=e308ca2ae04d5083414782e842a81f931138cf2e
if [ ! -d spec-tests ]; then
  mkdir -p spec-tests
  curl -sL https://github.com/WebAssembly/spec/archive/$SPEC.tar.gz | tar xz -C spec-tests --strip-components=3 spec-$SPEC/test/core
fi

# CoreMark (Apache-2.0 + EEMBC terms; see third_party/coremark/LICENSE.md)
if [ ! -d coremark ]; then
  git clone -q https://github.com/eembc/coremark.git coremark
  git -C coremark checkout -q 96a71e474305e2ba177bcc5427a46f5429582bc8
fi

# PolyBench/C 4.2.1-beta (OSU license, see its LICENSE.txt)
if [ ! -d polybench-c-4.2.1-beta ]; then
  curl -sL -o pb.tar.gz https://downloads.sourceforge.net/project/polybench/polybench-c-4.2.1-beta.tar.gz
  tar xzf pb.tar.gz && rm pb.tar.gz
fi

# SQLite 3.55.0 amalgamation (public domain)
if [ ! -f sqlite/sqlite3.c ]; then
  curl -sL -o sqlite.zip https://sqlite.org/2026/sqlite-amalgamation-3550000.zip
  unzip -q -o sqlite.zip && rm -rf sqlite && mv sqlite-amalgamation-3550000 sqlite && rm sqlite.zip
fi
echo "third_party ready"
