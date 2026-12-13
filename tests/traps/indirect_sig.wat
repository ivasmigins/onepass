;; expect: indirect call type mismatch
(module (type $t (func (result i32))) (table 1 funcref) (func $a (param i32))
  (elem (i32.const 0) $a)
  (func (export "_start") (drop (call_indirect (type $t) (i32.const 0)))))
