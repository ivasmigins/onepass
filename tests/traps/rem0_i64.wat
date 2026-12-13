;; expect: integer divide by zero
(module (func $f (param i64) (result i64) (i64.rem_u (i64.const 5) (local.get 0)))
  (func (export "_start") (drop (call $f (i64.const 0)))))
