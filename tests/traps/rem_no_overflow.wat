;; expect: ok
;; INT_MIN rem -1 is 0, not a trap
(module (func $f (param i64 i64) (result i64) (i64.rem_s (local.get 0) (local.get 1)))
  (func (export "_start") (if (i64.ne (call $f (i64.const 0x8000000000000000) (i64.const -1)) (i64.const 0)) (then unreachable))))
