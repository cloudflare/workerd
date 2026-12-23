;; Like compilation-hints.wat, but its compilation-priority section lists function 1 before
;; function 0. Entries must be in ascending order, so V8 drops the section.
(module
  (func (export "hinted") (result i32) i32.const 1)
  (func (export "lazy") (result i32) i32.const 2)
  (@custom "metadata.code.compilation_priority" (before code) "\02\01\00\01\00\00\00\01\00")
)
