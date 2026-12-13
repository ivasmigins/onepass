;; expect: integer overflow
(module (func $f (param f32) (result i64) (i64.trunc_f32_u (local.get 0)))
  (func (export "_start") (drop (call $f (f32.const 1.9e19)))))
