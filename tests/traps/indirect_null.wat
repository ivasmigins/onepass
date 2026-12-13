;; expect: uninitialized element
(module (type $t (func)) (table 4 funcref) (func $a)
  (elem (i32.const 0) $a)
  (func (export "_start") (call_indirect (type $t) (i32.const 2))))
