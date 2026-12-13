;; expect: integer overflow
(module (func $f (param i32 i32) (result i32) (i32.div_s (local.get 0) (local.get 1)))
  (func (export "_start") (drop (call $f (i32.const 0x80000000) (i32.const -1)))))
