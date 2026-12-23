;; Like compilation-hints.wat, but its compilation-priority section also lists function 9, which
;; the module doesn't have. V8 skips that entry and applies the others.
(module
  (func (export "hinted") (result i32) i32.const 1)
  (func (export "lazy") (result i32) i32.const 2)
  (@custom "metadata.code.compilation_priority" (before code) "\02\00\00\01\00\09\00\01\00")
)
