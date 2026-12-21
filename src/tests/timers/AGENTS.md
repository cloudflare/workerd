# Timers

An informal specification of the globals `setTimeout()`, `clearTimeout()`,
`setInterval()`, `clearInterval()`, `queueMicrotask()`, `setImmediate()` and
`clearImmediate()` as implemented in workerd (`src/per_isolate/timers.ts`),
kept in lockstep with the test suite in this directory. **The tests are the
normative artifact.** The cells run the same modules
(`timers-modules.capnp`):

| Cell | Flags the suite branches on |
| --- | --- |
| `timers` | `nodejs_compat_v2` |
| `timers-opt-in` | also `spec_compliant_property_attributes` (`--experimental`); `nodejs_compat`, which implies `nodejs_compat_v2` only at the newest date |

`flags.js` reads the flags. Every cell sets `no_nodejs_global_timers`, since
at newer dates `nodejs_compat` replaces the globals with node:timers'.

The functions check the receiver and convert the arguments, then schedule
through the global scope's C++ methods (`nativeOps('timers')` in
`api/per-isolate-native-ops.c++`), which also back node:timers'
`setImmediate()` and `clearImmediate()`.

## Core semantics

- **Placement:** writable, enumerable, configurable data properties of the
  global scope's prototype, whatever the flags; not own properties of the
  global (`api-surface.js`). `setImmediate()` and `clearImmediate()` are
  there only under `nodejs_compat_v2`. They follow the properties JSG
  registers there, so `for...in` over the global visits them after those.
- **Shape:** ordinary functions with their names, not constructors, with no
  `prototype`. `length` is 0, or 1 under
  `spec_compliant_property_attributes`. `Function.prototype.toString()`
  gives their source.
- **Receiver:** `undefined`, `null` or the global; anything else throws
  JSG's illegal-invocation `TypeError`, before any argument is looked at
  (`arguments.js`).
- **Callbacks:** `setTimeout()`, `setInterval()`, `queueMicrotask()` and
  `setImmediate()` require a function; anything else, a string of code
  included, throws a `TypeError` naming parameter 1. The callback is checked
  before the delay is converted.
- **Delays:** converted with ToNumber, once, so a Symbol or a BigInt throws
  `TypeError` and what an object's conversion throws propagates as it is.
  Code the conversion runs (`valueOf()`, `Symbol.toPrimitive`) has frames of
  `workerd:per-isolate/timers` between it and the caller, which the stack of
  an error thrown there shows (`errors.js`). `undefined`, `NaN` and negative
  delays are 0 (`scheduling.js`).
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
  (`immediate.js`). `clearImmediate()` requires an argument; like Node.js,
  anything that is not an Immediate, `null` and `undefined` included, clears
  nothing.
- **Errors:** the stack of every error the functions throw starts at the
  caller, the runtime's own included, such as the error for setting a timer
  at the top level and the `QuotaExceededError` for too many active timeouts
  (`errors.js`).
- **Pollution:** no function calls or reads a built-in that user code can
  replace (`pollution.js`). What user code supplies runs as JSG runs it: the
  conversion of a delay or an id, and the callbacks.

