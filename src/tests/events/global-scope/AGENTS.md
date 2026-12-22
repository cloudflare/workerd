# The global scope as an event target

Listeners of the global scope (`api/global-scope.h`), through the global
methods, and the events the runtime fires at it, run with each
`EventTarget` implementation. Under `TS_EVENT_TARGET` the global's
listeners are state of the per-isolate bootstrap (`events/event-target.ts`),
which the runtime reaches through the events bridge
(`api/js-event-target.h`). Every test removes the listeners it adds, since
the global outlives it. **The tests are the normative artifact.**

| Cell | Implementation |
| --- | --- |
| `global-scope-cpp` | the C++ `EventTarget` |
| `global-scope-ts` | the TypeScript `EventTarget`, under the `TS_EVENT_TARGET` autogate |

Both pin the date-gated flags on; the C++ cell's `@all-autogates` variant
leaves `TS_EVENT_TARGET` off. The flags' unflagged sides are the
event-target suite's legacy cells'. The event-target suite's `interop.js`
has the global's methods and receivers (its ledger row 1).

## Semantics

- **Listeners:** a function listener's `this` and the event's target are
  the global; `once` and `signal` work; removal works through any
  reference to the methods (`listeners.js`).
- **on\<type\>:** dispatch reads the global's `on<type>` property and calls
  a function it finds with the global as `this` (`on-property.js`).
- **Exceptions** of a global listener are reported as an `error` event at
  the global, and the dispatch carries on (`exceptions.js`).
- **The runtime's events:** `reportError()` fires a non-cancelable
  `ErrorEvent`, and an unhandled rejection a `PromiseRejectionEvent`, at
  the global's listeners (`runtime-events.js`).

## Divergence ledger (C++ vs TypeScript)

| Area | C++ | TypeScript | Pinned in |
| --- | --- | --- | --- |
| `WorkerGlobalScope.prototype`'s prototype | a C++ `EventTarget` prototype of its own: the global is no `EventTarget` | `EventTarget.prototype` (event-target ledger row 1) | `prototypeChain` |
| `node:events`' `listenerCount()` and `getEventListeners()` on the global | throw `ERR_INVALID_ARG_TYPE`: the global is no `EventTarget` | accept it, and see no listener | `globalAsAnEmitter` |

## Module map

| Module | Coverage |
| --- | --- |
| `api-surface.js` | the prototype chain |
| `listeners.js` | listeners, `once` and `signal` on the global |
| `on-property.js` | the global's `on<type>` property |
| `exceptions.js` | a listener's exception, reported to the global |
| `runtime-events.js` | `reportError()`, unhandled rejections |
| `node-helpers.js` | the `node:events` helpers on the global |
