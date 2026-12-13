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

for k in sha256 nbody fannkuch mandelbrot spectral binarytrees quicksort; do
  $WCC "$ROOT/bench/src/$k.c" -lm -o "$OUT/$k.wasm"
  $NCC "$ROOT/bench/src/$k.c" -lm -o "$OUT/$k.native"
done

# CoreMark (posix port; fixed iteration count so every engine does the same work)
CMSRC="$CM/core_list_join.c $CM/core_main.c $CM/core_matrix.c $CM/core_state.c $CM/core_util.c $CM/posix/core_portme.c"
CMF="-I$CM -I$CM/posix -DPERFORMANCE_RUN=1 -DITERATIONS=30000 -DUSE_CLOCK=0"
$WCC $CMF -DFLAGS_STR='"-O2 wasi-sdk"' $CMSRC -o "$OUT/coremark.wasm"
$NCC $CMF -DFLAGS_STR='"-O2 native"' $CMSRC -o "$OUT/coremark.native"

# PolyBench/C 4.2.1 kernels (LARGE dataset unless noted), arrays dumped for checking
pb() { name=$1; dir=$2; ds=$3
  F="-I$PB/utilities -I$PB/$dir -D$ds -DPOLYBENCH_DUMP_ARRAYS"
  $WCC $F -D_WASI_EMULATED_PROCESS_CLOCKS "$PB/utilities/polybench.c" "$PB/$dir/$name.c" -lm -lwasi-emulated-process-clocks -o "$OUT/pb-$name.wasm"
  $NCC $F "$PB/utilities/polybench.c" "$PB/$dir/$name.c" -lm -o "$OUT/pb-$name.native"
}
pb gemm linear-algebra/blas/gemm MEDIUM_DATASET
pb jacobi-2d stencils/jacobi-2d LARGE_DATASET
pb lu linear-algebra/solvers/lu MEDIUM_DATASET
pb floyd-warshall medley/floyd-warshall MEDIUM_DATASET
pb seidel-2d stencils/seidel-2d MEDIUM_DATASET
ls -la "$OUT"/*.wasm | awk '{print $5, $9}'
