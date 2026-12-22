# AbortSignal and AbortController

An informal specification of `AbortSignal` and `AbortController` as
implemented in workerd, kept in lockstep with the test suite in this
directory. **The tests are the normative artifact.** The cells run the same
modules (`abort-modules.capnp`):

| Cell | Implementation | Flags the suite branches on |
| --- | --- | --- |
| `abort-cpp` | `api/basics.h` | none: the date-gated flags are pinned on |
| `abort-cpp-opt-in` | the same | `spec_compliant_property_attributes`, `immutable_api_prototypes`, `experimental` (`--experimental`) |
| `abort-cpp-legacy` | the same | the date-gated flags pinned off |
| `abort-ts`, `abort-ts-opt-in`, `abort-ts-legacy` | `src/per_isolate/abort/`, under the `TS_ABORT_SIGNAL` and `TS_EVENT_TARGET` autogates | as the C++ cell of the same name |

`which-impl.js` reads the flags; a cell's `USING_TS_IMPL` binding says which
implementation it means to run. The C++ cells' `@all-autogates` variant
leaves `TS_ABORT_SIGNAL` off, but not `TS_EVENT_TARGET`, under which the
TypeScript `EventTarget` adopts the C++ signal. The `abort` event and
`onabort` are the `src/tests/events/abort-signal/` suite's, and RPC is
`api/tests/abortsignal-rpc-test`'s, each with a cell for the TypeScript
`AbortSignal`.

## Core semantics

- **Reasons:** `AbortSignal.abort()` and `AbortController.abort()` with no
  reason, or an undefined one, give a new `AbortError` `DOMException`,
  with `retryable` and the `stack` accessor of a native error, whose stack
  starts at the code that aborted; any other reason is kept as given. The first abort's reason stays, and `throwIfAborted()` throws it
  (`abort.js`).
- **The abort steps** run the signal's abort algorithms, such as the one
  that removes a listener added with the signal, then fire a trusted,
  non-cancelable `abort` event. A source marks every dependent signal
  aborted, with its reason, before its own steps, and their steps run
  after its own, in the order they were made. An abort from inside the
  steps changes nothing. The steps end by removing every listener, so an
  abort from a listener of another event leaves out that event's later
  listeners. The runtime reads an `Error` reason's properties
  before the signal counts as aborted; without
  `enhanced_error_serialization` a throwing getter ends the abort, leaving
  the signal not aborted (`abort.js`).
- **Listener exceptions:** reported under
  `spec_compliant_dispatch_exceptions`, with the dispatch carrying on;
  otherwise thrown out of `abort()`, which still leaves the signal aborted
  and without listeners. Either way the dependent signals' steps run: of
  several signals' exceptions, `abort()` throws the first, and the others
  are reported (`abort.js`).
- **AbortSignal.any()** takes an array, not another iterable or a Proxy,
  whose elements it reads in order and checks as it reads them. The result
  aborts with the first source's reason, at once if a source has aborted.
  `any([])` never aborts, and only its sources abort a dependent signal
  (`any.js`).
- **AbortSignal.timeout()** converts its argument with ToNumber, and aborts
  with a `TimeoutError` `DOMException` once the delay has passed, or as
  soon as a timer can for a delay that is not a positive number
  (`timeout.js`).
- **Serialization** outside RPC throws a `DataCloneError` whose message
  depends on `enable_abortsignal_rpc`. An object that inherits from a
  signal is an ordinary object to the serializer (`serialization.js`).
- **util.inspect()** shows `aborted`, `reason` and `onabort`, in the order
  of the signal's own properties when they are its own (`inspect.js`).
- **Inheriting objects:** where a signal is an argument (`addEventListener()`'s
  `signal`, `AbortSignal.any()`, `scheduler.wait()` and every other native
  method), an object that inherits from a signal stands for it; a Proxy of
  a signal does not. Reading `aborted` or `reason` through it reaches the
  signal only where they are own properties of the signal
  (`inheritance.js`).
- **Garbage collection:** what can abort a signal keeps it alive, so a
  signal that JavaScript dropped still aborts, and still cancels the
  `fetch()` it was given: a `timeout()` signal's timer holds it, and a
  dependent signal's sources hold it (`gc.js`).
- **Pollution:** the abort algorithms, the links between dependent signals
  and their sources, `AbortSignal.any()`'s argument and the abort steps run
  no accessor and no `constructor` that user code puts on
  `Array.prototype` (`pollution.js`).
- **Shape:** the members' order, attributes, names and lengths are JSG's.
  Without `workers_api_getters_setters_on_prototype`, `reason` and
  `aborted` are own properties of each signal, in that order, and `signal`
  one of each controller. `AbortSignal` cannot be constructed, nor
  `AbortController` called. The members brand-check their receiver. The
  classes are properties of the global scope's prototype, and also own
  properties of the global under `spec_compliant_property_attributes`
  (`api-surface.js`).

## Divergence ledger (C++ vs TypeScript)

| Area | C++ | TypeScript | Pinned in |
| --- | --- | --- | --- |
| `Object.getPrototypeOf(AbortSignal)` | `Function.prototype`, or `EventTarget` under `TS_EVENT_TARGET` | `EventTarget` (event-target ledger row 2) | `inheritance` |
| A signal's own `reason` and `aborted`, without `workers_api_getters_setters_on_prototype` | read-only native data properties | read-only accessors, whose getter can be taken from the descriptor and called with another receiver | `ownProperties` |
| A top-level signal that has aborted or has an abort algorithm, in a startup snapshot | the zygote refuses it | the snapshot carries it | `api/tests/startup-snapshot-wrappables-test`, `startup-snapshot-listeners-test` |

## Module map

| Module | Coverage |
| --- | --- |
| `api-surface.js` | the members, own properties, constructors, brand checks, inheritance, toString tag, globals |
| `abort.js` | reasons, the abort steps and their order, reentrancy, throwing reasons, listener exceptions |
| `any.js` | `AbortSignal.any()` |
| `timeout.js` | `AbortSignal.timeout()` |
| `serialization.js` | `structuredClone()` of a signal and a controller |
| `inspect.js` | `util.inspect()` |
| `inheritance.js` | objects that inherit from a signal |
| `gc.js` | what keeps a signal alive |
| `pollution.js` | a polluted `Array.prototype` |
