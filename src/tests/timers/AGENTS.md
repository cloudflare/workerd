# Timers

An informal specification of the globals `setTimeout()`, `clearTimeout()`,
`setInterval()`, `clearInterval()`, `queueMicrotask()`, `setImmediate()` and
`clearImmediate()` as implemented in workerd, kept in lockstep with the test
suite in this directory. **The tests are the normative artifact.** The cells
run the same modules (`timers-modules.capnp`):

| Cell | Implementation | Flags the suite branches on |
| --- | --- | --- |
| `timers-cpp` | `api/global-scope.{h,c++}` | `nodejs_compat_v2`, `dont_substitute_null_on_type_error` (from the date) |
| `timers-opt-in-cpp` | the same, with the dateless WebIDL opt-in | also `spec_compliant_property_attributes` (`--experimental`); `nodejs_compat`, which implies `nodejs_compat_v2` only at the newest date |
| `timers-ts`, `timers-opt-in-ts` | `src/per_isolate/timers.ts`, under the `TS_TIMERS` autogate | as the C++ cell of the same name |

`which-impl.js` reads the flags; a cell's `USING_TS_IMPL` binding says which
implementation it means to run. Every cell sets `no_nodejs_global_timers`,
since at newer dates `nodejs_compat` replaces the globals with node:timers'.
The C++ cells have no `@all-autogates` variant, since enabling every
autogate enables `TS_TIMERS`.

The TypeScript functions check the receiver and convert the arguments, then
schedule through the C++ methods (`nativeOps('timers')` in
`api/per-isolate-native-ops.c++`), so a timer set by either implementation
behaves the same, and both draw ids from the global scope's generator.

## Core semantics

- **Placement:** writable, enumerable, configurable data properties of the
  global scope's prototype, whatever the flags; not own properties of the
  global (`api-surface.js`). `setImmediate()` and `clearImmediate()` are
  there only under `nodejs_compat_v2`.
- **Shape:** ordinary functions with their names, not constructors, with no
  `prototype`. `length` is 0, or 1 under
  `spec_compliant_property_attributes`.
- **Receiver:** `undefined`, `null` or the global; anything else throws
  JSG's illegal-invocation `TypeError`, before any argument is looked at
  (`arguments.js`).
- **Callbacks:** `setTimeout()`, `setInterval()`, `queueMicrotask()` and
  `setImmediate()` require a function; anything else, a string of code
  included, throws a `TypeError` naming parameter 1. The callback is checked
  before the delay is converted.
- **Delays:** converted with ToNumber, once, so a Symbol or a BigInt throws
  `TypeError` and what an object's conversion throws propagates as it is.
  `undefined`, `NaN` and negative delays are 0 (`scheduling.js`).
- **Ids:** `setTimeout()` and `setInterval()` return consecutive positive
  integers from one sequence. `clearTimeout()` and `clearInterval()` require
  an argument, convert it with ToNumber unless it is `null` or `undefined`,
  and ignore an id that is not a positive safe integer; either clears both
  kinds of timer.
- **Calls:** timers call their callback with the global as `this` and the
  arguments after the delay (after the callback, for `setImmediate()`), in
  deadline order, an interval with the same arguments each time;
  `queueMicrotask()` calls it with the global as `this` and no arguments,
  after the current job, in order with promise reactions, and reports what
  it throws as `reportError()` does. Each runs in the async context it was
  scheduled in.
- **`setImmediate()`:** returns the C++ `Immediate`, as node:timers'
  `setImmediate()` does, with `ref()`, `unref()`, `hasRef()` and
  `[Symbol.dispose]()`; each `clearImmediate()` accepts the other's
  (`immediate.js`). `clearImmediate()` requires an argument; `null` and
  `undefined` clear nothing, and anything that is not an Immediate throws a
  `TypeError`, or under `substitute_null_on_type_error`, which dates before
  2022-06-01 have, clears nothing.
- **Errors:** the stack of every error the functions throw starts at the
  caller, the runtime's own included, such as the error for setting a timer
  at the top level and the `QuotaExceededError` for too many active timeouts
  (`errors.js`).
- **Pollution:** no function calls or reads a built-in that user code can
  replace (`pollution.js`). What user code supplies runs as JSG runs it: the
  conversion of a delay or an id, and the callbacks.

## Ledger

Where the TypeScript implementation differs from the C++. Each row is pinned
on both sides with a `usingTsImpl` branch.

| # | Area | C++ | TypeScript | Test |
| --- | --- | --- | --- | --- |
| 1 | `Function.prototype.toString()` | `function setTimeout() { [native code] }` | the function's source | `api-surface.js` |
| 2 | Code run by the conversion of an argument (`valueOf()`, `Symbol.toPrimitive`) | called from the caller's frame | frames of `workerd:per-isolate/timers` in between, which the stack of an error thrown there shows | `errors.js` |
| 3 | Position among the properties of the global scope's prototype, which `for...in` over the global follows | where `global-scope.h` registers them, before `reportError` | after the properties JSG registers | `api-surface.js` |
