;; expect: out of bounds memory access
;; access just inside the grown region succeeds, just past it traps
(module (memory 1 4)
  (func (export "_start")
    (if (i32.ne (memory.grow (i32.const 1)) (i32.const 1)) (then unreachable))
    (i32.store (i32.const 131068) (i32.const 1))
    (i32.store (i32.const 131069) (i32.const 1))))
