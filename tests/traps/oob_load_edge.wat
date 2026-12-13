;; expect: out of bounds memory access
;; i32.load of the last 3 bytes of a 1-page memory straddles the end
(module (memory 1) (func (export "_start") (drop (i32.load (i32.const 65533)))))
