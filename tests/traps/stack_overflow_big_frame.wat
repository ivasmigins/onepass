;; expect: call stack exhausted
;; mutual recursion with many live locals and an argument (larger frames)
(module
  (func $a (param i64) (result i64) (local i64 i64 i64 i64 i64 i64 i64 i64 f64 f64 f64 f64)
    (i64.add (call $b (i64.add (local.get 0) (i64.const 1))) (local.get 1)))
  (func $b (param i64) (result i64) (local f64 f64 f64 f64 f64 f64 f64 f64)
    (call $a (local.get 0)))
  (func (export "_start") (drop (call $a (i64.const 0)))))
