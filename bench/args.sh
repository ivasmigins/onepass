# per-benchmark command-line arguments (CoreMark: seeds + fixed iteration count)
bench_args() {
  case $1 in
    coremark) echo "0x0 0x0 0x66 20000";;
    *) echo "";;
  esac
}
