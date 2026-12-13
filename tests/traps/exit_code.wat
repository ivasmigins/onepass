;; expect: exit 7
(module (import "wasi_snapshot_preview1" "proc_exit" (func $exit (param i32)))
  (memory 1) (export "memory" (memory 0))
  (func (export "_start") (call $exit (i32.const 7)) unreachable))
