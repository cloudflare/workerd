# EventTarget

An informal specification of `EventTarget` as implemented in workerd, kept
in lockstep with the test suite in this directory. **The tests are the
normative artifact.** An event's own state outside dispatch is the event
suite's. The cells run the same modules (`event-target-modules.capnp`):

| Cell | Implementation | Flags the suite branches on |
| --- | --- | --- |
| `event-target-cpp` | `api/basics.h` | none: the date-gated flags are pinned on |
| `event-target-cpp-opt-in` | the same | `pedantic_wpt`, `spec_compliant_property_attributes`, `immutable_api_prototypes` (`--experimental`) |
| `event-target-cpp-legacy` | the same | the date-gated flags pinned off |
| `event-target-ts`, `event-target-ts-opt-in`, `event-target-ts-legacy` | `src/per_isolate/events/event-target.ts`, under the `TS_EVENT_TARGET` autogate | as the C++ cell of the same name |

`which-impl.js` reads the flags; a cell's `USING_TS_IMPL` binding says which
implementation it means to run. The C++ cells' `@all-autogates` variant
leaves `TS_EVENT_TARGET` off. A target has no parent, so a dispatch's path
is the target alone, and both of the DOM standard's passes (capture
listeners, then the rest) run at it.

## Core semantics

- **Arguments:** a missing type or listener is a TypeError, but an
  undefined or null listener does nothing. The type is converted with
  ToString. A function listener is called with the target as `this`; an
  object listener must have a callable `handleEvent`, read once as it is
  added and called with the object as `this`; a primitive is a TypeError.
  `removeEventListener()` takes any object. The arguments are converted in
  order, before anything else happens (`listeners.js`).
- **Options:** an object's members are read with [[Get]] in the order
  `capture`, `passive`, `once`, `signal` (only `capture` by
  `removeEventListener()`), and converted with ToBoolean; anything else is
  `capture`. A listener is identified by (type, listener, capture), and a
  duplicate is ignored with its options. Capture listeners run first.
  `preventDefault()` and returning true do nothing in a passive listener.
  A `once` listener is removed before it is called (`options.js`).
- **Dispatch:** any event, the runtime's included, and only an event;
  otherwise a TypeError. The result is false once `preventDefault()` is called, even
  for an event that is not cancelable, and a listener returning true does
  as `preventDefault()` does. The canceled flag is unset as dispatch
  starts. The stop propagation flag is never consulted or unset; the stop
  immediate propagation flag is never unset, so such an event reaches no
  listener again. An event being dispatched throws `InvalidStateError`.
  Both passes' listeners are gathered as dispatch starts, so one added
  during it waits, but one removed during it does not run, unless it is
  added again. `target`, `srcElement` and `currentTarget` (null under
  `pedantic_wpt`) stay the target once dispatch ends (`dispatch.js`).
- **on\<type\>:** dispatch reads the target's `on<type>` property, own or
  inherited, once, between gathering the two passes, and calls a function
  it finds there with the global as `this`, between the passes. The
  getter's exception ends the dispatch (`on-property.js`).
- **Exceptions:** under `spec_compliant_dispatch_exceptions`, each is
  reported through the global scope's `reportError()`, firing the global
  `error` event, and the dispatch carries on (`exceptions.js`).
- **signal:** must be an `AbortSignal`, whose state is read natively. An
  aborted one adds nothing. Aborting removes the listener it was added
  with, through an abort algorithm, before the signal's `abort` listeners
  run; a synthetic `abort` event removes nothing (`signal.js`).
- **Shape:** the methods are enumerable, writable, configurable, and not
  constructible; their lengths are 0, or 2, 2 and 1 under
  `spec_compliant_property_attributes`. `prototype` is writable unless
  `immutable_api_prototypes`. Every method brand-checks its receiver
  before its arguments, accepting the runtime's targets (`AbortSignal`,
  `WebSocket`, ...), which inherit from `EventTarget.prototype`. The class
  is a property of `WorkerGlobalScope`'s
  prototype, and also of the global scope's prototype and the global under
  `spec_compliant_property_attributes` (`api-surface.js`).
- **Pollution:** only the user's options and listener objects, and an
  `on<type>` property, are read from `Object.prototype`, no patchable
  built-in is used, and no accessor or `constructor` on `Array.prototype`
  runs (`pollution.js`).
- **Garbage collection:** a target keeps its listeners alive and nothing
  else does: not a long-lived signal, and not a registration that has
  ended (`gc.js`).
- **The global's** methods act on the global when called bare or with a
  nullish receiver. The runtime's targets take the global `Event`, and a
  target takes the runtime's events. Targets are not serializable
  (`interop.js`).

## Divergence ledger (C++ vs TypeScript)

| # | Area | C++ | TypeScript | Pinned in |
| --- | --- | --- | --- | --- |
| 1 | the global and `EventTarget.prototype` | the global has methods of its own, on a C++ `EventTarget` prototype of its own; `EventTarget.prototype`'s reject the global, and an undefined or null receiver: TypeError | the global inherits from `EventTarget.prototype` (`globalThis instanceof EventTarget`), whose methods are the global's: they accept the global, and an undefined or null receiver, a detached method's included, stands for the global, as WebIDL has it; `node:events` accepts the global | `brandChecks`, `runtimeTargets`, `theGlobal`, `nodeEventsHelpers`; global-scope's `prototypeChain`, `globalAsAnEmitter` |
| 2 | the runtime's targets' interface objects (`AbortSignal`, `WebSocket`, ...) | inherit from `Function.prototype` | inherit from `EventTarget` (Web IDL) | `runtimeTargets`; abort-signal's and websocket's `inheritance` |
| 3 | the stack of an error made in a listener | the listener's frames, then its dispatcher's | the same, with the bootstrap's frames (`workerd:per-isolate/events/...`) between them: the TypeScript dispatch is JavaScript, whose frames a stack shows. Accepted for now, as for the other bootstrap modules; a TODO at `invokeListener()` (`events/event-target.ts`) is to revisit hiding them | `listenerStacks` |

The event suite's ledger has the differences in the events themselves.

Not pinned: the warnings logged to the console, for a listener's result
other than a boolean or undefined, once per target, and the global's, in a
module worker, for a listener added for an event the worker's exports
receive instead (`fetch`, `scheduled`, ...).

## Compatibility flags

| Flag | Main cells | Unflagged side |
| --- | --- | --- |
| `workers_api_getters_setters_on_prototype` (2022-01-31) | on | the legacy cells: `srcElement` reads the current target, so it is null once dispatch ends (`legacy-dispatch-attributes.js`) |
| `dont_substitute_null_on_type_error` (2022-06-01) | on | the legacy cells: a primitive listener stands for null (`legacy-listener-conversion.js`) |
| `set_tostring_tag` (2024-09-26) | on | the legacy cells: no `Symbol.toStringTag` (`legacy-to-string-tag.js`) |
| `set_event_target_this` (2025-08-01) | on | the legacy cells: a function listener's `this` is the global (`legacy-listener-this.js`) |
| `spec_compliant_dispatch_exceptions` (2026-09-15) | on | the legacy cells: the first exception ends the dispatch and propagates, out of `AbortController.abort()` too, whose signal is left with no listeners (`legacy-listener-exceptions.js`) |
| `enable_weak_ref` (2025-05-05) | on, for `gc.js` | none on this surface |
| `pedantic_wpt` (dateless) | the opt-in cells | the main cells |
| `spec_compliant_property_attributes` (experimental) | the opt-in cells | the main cells |
| `immutable_api_prototypes` (dateless) | the opt-in cells | the main cells |

## Module map

| Module | Coverage |
| --- | --- |
| `api-surface.js` | members, names and lengths, the interface object, marks, the constructor, brand checks, globals; row 1 |
| `listeners.js` | argument conversion, `handleEvent`, receivers, duplicates, order, removal |
| `options.js` | read order, capture, passive, once |
| `dispatch.js` | `dispatchEvent()`'s argument and result, attributes during and after dispatch, the canceled and stop flags, the list changing during dispatch |
| `on-property.js` | the `on<type>` property |
| `exceptions.js` | listener exceptions reported; row 3 |
| `signal.js` | the `signal` option |
| `subclassing.js` | subclasses |
| `pollution.js` | a polluted `Object.prototype` and `Array.prototype`, patched built-ins |
| `gc.js` | what keeps listeners and targets alive |
| `interop.js` | the global, the runtime's targets and events, `node:events`, structured clone, inspection; rows 1, 2 |
| `legacy-*.js` | the legacy cells (see the flags table) |
