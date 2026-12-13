;; expect: out of bounds memory access
;; effective address = 0xffffffff + 0xffffffff (33-bit), far past any guard region
(module (memory 1) (func (export "_start") (i64.store offset=0xffffffff (i32.const -1) (i64.const 7))))
