#!/bin/sh
# Build every benchmark twice: wasm32-wasip1 (wasi-sdk, -O2, MVP + sign-ext +
# sat-trunc) and native AArch64 (Apple clang -O2) for the native baseline.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SDK=$ROOT/third_party/wasi-sdk
CM=$ROOT/third_party/coremark
PB=$ROOT/third_party/polybench-c-4.2.1-beta
OUT=$ROOT/build/bench
mkdir -p "$OUT"
WCC="$SDK/bin/clang --target=wasm32-wasip1 -O2 -mcpu=mvp -msign-ext -mnontrapping-fptoint -Wl,-z,stack-size=1048576 -Wl,--strip-all"
NCC="clang -O2 -ffp-contract=off"
# second native baseline without auto-vectorization (wasm MVP has no SIMD)
NNV="$NCC -fno-vectorize -fno-slp-vectorize"
mkdir -p "$OUT/novec"

for k in sha256 nbody fannkuch mandelbrot spectral binarytrees quicksort; do
  $WCC "$ROOT/bench/src/$k.c" -lm -o "$OUT/$k.wasm"
  $NCC "$ROOT/bench/src/$k.c" -lm -o "$OUT/$k.native"
  $NNV "$ROOT/bench/src/$k.c" -lm -o "$OUT/novec/$k.native"
done

# CoreMark (posix port; fixed iteration count so every engine does the same work)
CMSRC="$CM/core_list_join.c $CM/core_main.c $CM/core_matrix.c $CM/core_state.c $CM/core_util.c $CM/posix/core_portme.c"
CMF="-I$CM -I$CM/posix -DPERFORMANCE_RUN=1 -DITERATIONS=30000 -DUSE_CLOCK=0"
$WCC $CMF -DFLAGS_STR='"-O2 wasi-sdk"' $CMSRC -o "$OUT/coremark.wasm"
$NCC $CMF -DFLAGS_STR='"-O2 native"' $CMSRC -o "$OUT/coremark.native"
$NNV $CMF -DFLAGS_STR='"-O2 native"' $CMSRC -o "$OUT/novec/coremark.native"

# PolyBench/C 4.2.1 kernels (sizes chosen for ~0.3-1 s native runtime)
# timing builds print nothing; check/ builds dump all arrays for the differential check
mkdir -p "$OUT/check"
pb() { name=$1; dir=$2; ds=$3
  F="-I$PB/utilities -I$PB/$dir $ds"
  W="-D_WASI_EMULATED_PROCESS_CLOCKS $PB/utilities/polybench.c $PB/$dir/$name.c -lm -lwasi-emulated-process-clocks"
  N="$PB/utilities/polybench.c $PB/$dir/$name.c -lm"
  $WCC $F $W -o "$OUT/pb-$name.wasm"
  $NCC $F $N -o "$OUT/pb-$name.native"
  $NNV $F $N -o "$OUT/novec/pb-$name.native"
  $WCC $F -DPOLYBENCH_DUMP_ARRAYS $W -o "$OUT/check/pb-$name.wasm"
  $NCC $F -DPOLYBENCH_DUMP_ARRAYS $N -o "$OUT/check/pb-$name.native"
}
pb gemm linear-algebra/blas/gemm "-DLARGE_DATASET"
pb jacobi-2d stencils/jacobi-2d "-DN=1000 -DTSTEPS=300"
pb lu linear-algebra/solvers/lu "-DN=1000"
pb floyd-warshall medley/floyd-warshall "-DN=1000"
pb seidel-2d stencils/seidel-2d "-DN=1000 -DTSTEPS=100"
ls -la "$OUT"/*.wasm | awk '{print $5, $9}'

# SQLite 3.55 amalgamation: a large real-world module (compile throughput, TTFI, run time)
SQ=$ROOT/third_party/sqlite
if [ -f "$SQ/sqlite3.c" ]; then
  SQF="-I$SQ -DSQLITE_TEMP_STORE=3 -DSQLITE_OMIT_WAL -DSQLITE_MAX_MMAP_SIZE=0 -DSQLITE_OMIT_SHARED_CACHE -DSQLITE_DEFAULT_MEMSTATUS=0 -DSQLITE_OMIT_DEPRECATED"
  [ -f "$OUT/sqlite.wasm" ] && [ "$OUT/sqlite.wasm" -nt "$SQ/sqlite3.c" ] && [ "$OUT/sqlite.wasm" -nt "$ROOT/bench/src/sqlite_bench.c" ] || \
    $WCC $SQF -D_WASI_EMULATED_GETPID "$SQ/sqlite3.c" "$ROOT/bench/src/sqlite_bench.c" -lwasi-emulated-getpid -o "$OUT/sqlite.wasm"
  [ -f "$OUT/sqlite.native" ] && [ "$OUT/sqlite.native" -nt "$ROOT/bench/src/sqlite_bench.c" ] || \
    $NCC $SQF "$SQ/sqlite3.c" "$ROOT/bench/src/sqlite_bench.c" -o "$OUT/sqlite.native"
  [ -f "$OUT/novec/sqlite.native" ] && [ "$OUT/novec/sqlite.native" -nt "$ROOT/bench/src/sqlite_bench.c" ] || \
    $NNV $SQF "$SQ/sqlite3.c" "$ROOT/bench/src/sqlite_bench.c" -o "$OUT/novec/sqlite.native"
fi

# Startup baseline (kept out of $OUT so check.sh/run.py don't treat it as a workload)
mkdir -p "$OUT/aux"
$WCC "$ROOT/bench/src/empty.c" -o "$OUT/aux/empty.wasm"
$NCC "$ROOT/bench/src/empty.c" -o "$OUT/aux/empty.native"
mkdir -p "$OUT/aux/novec"
$NNV "$ROOT/bench/src/empty.c" -o "$OUT/aux/novec/empty.native"
