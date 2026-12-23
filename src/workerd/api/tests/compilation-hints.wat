;; A module whose compilation-priority section lists `hinted` (function 0) and not `lazy`
;; (function 1). Each entry is a function index, a byte offset of 0, a hint length of 1, and a
;; compilation priority of 0.
(module
  (func (export "hinted") (result i32) i32.const 1)
  (func (export "lazy") (result i32) i32.const 2)
  (@custom "metadata.code.compilation_priority" (before code) "\01\00\00\01\00")
)
