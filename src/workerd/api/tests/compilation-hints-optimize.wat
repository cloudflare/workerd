;; Like compilation-hints.wat, but the entry for `hinted` has a hint length of 2 and also gives an
;; optimization priority of 0. V8 compiles `hinted` with Liftoff and doesn't queue TurboFan for it.
(module
  (func (export "hinted") (result i32) i32.const 1)
  (func (export "lazy") (result i32) i32.const 2)
  (@custom "metadata.code.compilation_priority" (before code) "\01\00\00\02\00\00")
)
