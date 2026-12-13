;; expect: ok
;; saturating conversion of NaN gives 0 instead of trapping
(module (func (export "_start") (if (i32.trunc_sat_f64_s (f64.div (f64.const 0) (f64.const 0))) (then unreachable))))
