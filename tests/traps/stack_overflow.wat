;; expect: call stack exhausted
(module (func $r (call $r)) (func (export "_start") (call $r)))
