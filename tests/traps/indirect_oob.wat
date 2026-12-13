;; expect: undefined element
(module (type $t (func)) (table 4 funcref)
  (func (export "_start") (call_indirect (type $t) (i32.const 4))))
