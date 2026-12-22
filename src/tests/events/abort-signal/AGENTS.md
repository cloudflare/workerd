# AbortSignal as an event target

The `abort` event and the `onabort` attribute of `AbortSignal`, run with
each `EventTarget` implementation, and with each `AbortSignal`
implementation. Under `TS_EVENT_TARGET` the TypeScript `EventTarget` adopts
the C++ signal (`api/basics.h`): its listeners are state of its wrapper,
and the abort steps fire and remove them through the events bridge
(`api/js-event-target.h`). Under `TS_ABORT_SIGNAL` too, the signal is the
TypeScript one (`src/per_isolate/abort/`), which extends the TypeScript
`EventTarget`; `src/tests/abort/` is its own suite. **The tests are the
normative artifact.**

| Cell | Implementation |
| --- | --- |
| `abort-signal-cpp` | the C++ `EventTarget` |
| `abort-signal-ts` | the TypeScript `EventTarget`, under the `TS_EVENT_TARGET` autogate |
| `abort-signal-ts-abort` | the TypeScript `EventTarget` and `AbortSignal`, under the `TS_EVENT_TARGET` and `TS_ABORT_SIGNAL` autogates |

All pin the date-gated flags on; the C++ cell's `@all-autogates` variant
leaves `TS_EVENT_TARGET` off. The flags' unflagged sides are the
event-target suite's legacy cells', which also pin that a listener
exception propagating out of `AbortController.abort()` leaves the signal
with no listeners (`legacyAbortListenerExceptionPropagates`).

## Semantics

- **The abort steps** mark the signal aborted, then fire a non-cancelable
  `abort` Event at it, once, to the listeners in registration order with
  `onabort` in its place, then remove every listener. A listener added
  afterwards is called by a later dispatch. An `abort` that user code
  dispatches aborts nothing. `AbortSignal.timeout()` fires the same way
  (`listeners.js`).
- **onabort:** any object activates it at the place of its first
  activation, kept across reassignment; anything else clears it, and a
  later activation goes at the end. The getter returns the object
  assigned, and keeps it once the abort steps have removed its listener.
  Only a callable is called, and its exception is reported like a
  listener's (`onabort.js`).
- **AbortSignal.any():** the source's listeners run, then the dependent
  signal's, with the source's reason (`dependent.js`).
- **node:events and node:util:** `addAbortListener()`, `once()` with a
  signal and `util.aborted()` work; `listenerCount()` and
  `getEventListeners()` see no listener; `setMaxListeners()` applies
  (`node-helpers.js`).

## Divergence ledger (C++ vs TypeScript)

| Area | C++ | TypeScript | Pinned in |
| --- | --- | --- | --- |
| `Object.getPrototypeOf(AbortSignal)` | `Function.prototype` | `EventTarget` (event-target ledger row 2) | `inheritance` |

## Module map

| Module | Coverage |
| --- | --- |
| `api-surface.js` | inheritance, the listener methods, the toString tag |
| `listeners.js` | the abort steps' event, removal, user dispatch, `timeout()` |
| `onabort.js` | the `onabort` attribute |
| `dependent.js` | `AbortSignal.any()` |
| `node-helpers.js` | the `node:events` and `node:util` helpers |
