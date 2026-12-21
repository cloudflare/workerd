# src/per_isolate/performance/

TypeScript implementations of `Performance.prototype.now` and the
`Performance.prototype.timeOrigin` getter. Parent directory conventions
(primordials discipline, private-brand dispatch, no `instanceof`) apply; see
`src/per_isolate/AGENTS.md`.

## SCOPE

The class itself is the JSG `Performance` (`src/workerd/api/performance.h`),
and so is the lazily created `globalThis.performance` instance. `now.ts`
defines just two of its prototype members, which the JSG class does not
register. They are declared for the Workers types by the `JSG_TS_OVERRIDE` in
`Performance`'s `JSG_RESOURCE_TYPE` block.

The members replaced JSG's, behind an autogate rather than a compat flag, so
they keep the JSG members' shape, apart from the divergences listed below.
Keep it that way, or put a change behind a flag.

## FILE MAP

| File     | Role                                                                    |
| -------- | ----------------------------------------------------------------------- |
| `now.ts` | `now` and the `timeOrigin` getter, `install()`, `nameGetterIfFlagged()` |

`main.ts` calls `install(nativeOps('performance').getPerformancePrototype())`,
and `main-post.ts` calls `nameGetterIfFlagged()`.

## THE C++ CONTRACT

The native half is declared in `src/workerd/api/performance-bootstrap.h`,
implemented in `performance.c++`, and wired into `nativeOps('performance')` in
`src/workerd/api/per-isolate-native-ops.c++`:

- **`performanceNow()`** calls `Performance::now()`. The clock stays
  native for two reasons: it is the IoContext's Spectre-safe time
  (`dateNow()`, which is 0 outside a request), and `now()` reports a
  `markPerfEvent("performance_now")` to the isolate limit enforcer. Calling a
  captured `Date.now` from TS would lose the perf event.
- **`requirePerformance()`** does nothing. It exists for its receiver
  check, for the `timeOrigin` getter, which is the constant 0 and needs
  nothing else native.
- **The receiver is `this`, and V8 checks it.** Both natives are created with a
  `v8::Signature` for Performance's `FunctionTemplate`
  (`jsg::Lock::getTemplateFor<T>()`), which is how JSG binds its own methods.
  `now.ts` calls them with the Performance as `this` through `uncurryThis`, and
  V8 rejects any other receiver before the callback runs, on the slow path and
  the fast path alike. That is the exact check JSG members get: the receiver
  must itself be a Performance wrapper, so `Object.create(performance)` is
  rejected. The error is V8's "Illegal invocation", which
  `patches/v8/0012-*` rewords to match JSG's `kIllegalInvocation`. The
  callbacks then read the C++ object straight out of the wrapper with
  `unwrapFromShimInRangeOrAbort`, as JSG's dispatch does. The tag range it
  needs (`jsg::Lock::getWrappableTagRangeFor<T>()`) is looked up once per
  context and travels as `performanceNow`'s function data. Never pass the
  receiver as an argument instead: that bypasses the signature.
- **One crossing per member, as a fast-API call.** `performanceNow` and
  `requirePerformance` are each the only JS->C++ crossing of their member, and
  both are registered with a `v8::CFunction`, so optimized callers reach them
  without the slow callback. They return primitives and touch the JS heap only
  to throw, which fast calls may do through `liftKj`. Keep anything that
  allocates or runs JS off this path.
- **`getPerformancePrototype()`** returns `Performance.prototype`.
  `globalThis.Performance` exists only under `enable_global_performance_classes`
  or `enable_nodejs_perf_hooks_module`. Reading
  `Object.getPrototypeOf(globalThis.performance)` instead would allocate the
  lazy singleton at context creation.

## SHAPE PARITY

`install()` defines both members as JSG defines a method and a readonly
prototype property: every attribute true, `length` 0, and no setter. `now` is
named `now`. The getter is anonymous, as a JSG getter is, and
`nameGetterIfFlagged()` names it `get timeOrigin` under
`spec_compliant_property_attributes`; it runs in `main-post.ts`, because
`main.ts` must not depend on compat flags. Defining the members on the
prototype reaches every route to them: `globalThis.performance`,
`node:perf_hooks`' `performance` and `Performance`, and the `Performance`
global.

`src/workerd/api/tests/performance-now-test.js` pins the shape.
`performance-now-test.wd-test` runs it at the default compat date, under
`spec_compliant_property_attributes`, and under the perf-hooks flag. The test
reads both flags from `Cloudflare.compatibilityFlags`, so every variant,
`@all-compat-flags` included, checks the shape its own flags produce.
`optimizedCalls` optimizes callers with `%OptimizeFunctionOnNextCall` (the
config sets `--allow-natives-syntax`, and the natives are compiled through an
`unsafeEval` binding). The callers read `p.now()` and `p.timeOrigin`, as user
code does: for a method bound to a signature, TurboFan takes the fast-API path
only when it knows the receiver's map, which the property load supplies. A
caller written as `now.call(receiver)` never reaches the fast path.

## INTENTIONAL DIVERGENCE

From the JSG members these replaced:

- `Function.prototype.toString()` returns the TS source rather than
  `function now() { [native code] }`. `typeScriptIsInstalled` checks this.
- The JSG `timeOrigin` getter was a plain `FunctionTemplate`, so it had a
  `prototype` property and `new` reached its receiver check ("Illegal
  invocation"). The TS getter has no `prototype`, and `new` throws "is not a
  constructor". Both are TypeErrors.
- JSG registered `timeOrigin` and `now` first among `Performance.prototype`'s
  properties. `install()` defines them after the properties JSG registers, so
  they come last in `Object.getOwnPropertyNames()` and `for...in`.

## ANTI-PATTERNS

- **NEVER** read the clock in TS (`Date.now`, a captured primordial). Go
  through `nativeOps('performance').performanceNow()`, so the perf event is
  reported.
- **NEVER** read a compat flag in `install()`. It runs in the main phase,
  whose effects a startup snapshot shares between Workers with different
  flags; flag-dependent shape belongs in `nameGetterIfFlagged()`.
- **NEVER** brand-check in C++ with `TypeHandler::tryUnwrap()`. It searches
  the prototype chain, so it accepts `Object.create(performance)`, and it costs
  a type-map lookup plus a refcounted `Ref` on every call. Use the signature.

`src/workerd/io/bench-timer-clock` measures `performance.now()` in
`clockReadsWithBlockedTimers`. It makes 10k reads on a fresh isolate per
iteration, so it includes the time before TurboFan optimizes the TypeScript
member. Raise `READS` to compare optimized code.
