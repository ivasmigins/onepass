;; expect: ok
;; last fully in-bounds 4-byte load must NOT trap
(module (memory 1) (func (export "_start") (drop (i32.load (i32.const 65532)))))
