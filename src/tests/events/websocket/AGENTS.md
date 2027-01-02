# WebSocket as an event target

The events the runtime fires at a C++ `WebSocket` (`api/web-socket.h`), and
its event handler attributes, run with each `EventTarget` implementation.
Under `TS_EVENT_TARGET` the TypeScript `EventTarget` adopts the socket: its
listeners and attributes are state of its wrapper, and the runtime fires
its events through the events bridge (`api/js-event-target.h`). The tests
use both ends of a `WebSocketPair`, and close both ends, since an accepted
socket left open keeps the test's request from finishing. **The tests are
the normative artifact.**

| Cell | Implementation |
| --- | --- |
| `websocket-cpp` | the C++ `EventTarget` |
| `websocket-ts` | the TypeScript `EventTarget`, under the `TS_EVENT_TARGET` autogate |

Both pin the date-gated flags on; the C++ cell's `@all-autogates` variant
leaves `TS_EVENT_TARGET` off. The flags' unflagged sides are the
event-target suite's legacy cells'.

## Semantics

- **Messages** reach the listeners in registration order, with `onmessage`
  in its place: a `MessageEvent` whose target is the socket
  (`listeners.js`). Closing one end fires a `CloseEvent` at the other
  (`close.js`).
- **The attributes** `onopen`, `onmessage`, `onclose` and `onerror` are
  accessors of `WebSocket.prototype`: null until assigned, then the object
  assigned; anything else clears them (`handler-attributes.js`).
- **An own on\<type\> property** shadows the attribute. Until the attribute
  is assigned, dispatch reads that property, as it reads any target's, and
  calls the function it holds with the global as `this`; once the
  attribute manages the type, dispatch reads no property
  (`on-property.js`).
- **node:events:** `listenerCount()` and `getEventListeners()` see no
  listener; `setMaxListeners()` applies (`node-helpers.js`).
- **Garbage collection:** a socket that JavaScript no longer references
  still delivers its events to its listeners (`gc.js`).

## Divergence ledger (C++ vs TypeScript)

| Area | C++ | TypeScript | Pinned in |
| --- | --- | --- | --- |
| `Object.getPrototypeOf(WebSocket)` | `Function.prototype` | `EventTarget` (event-target ledger row 2) | `inheritance` |

## Module map

| Module | Coverage |
| --- | --- |
| `api-surface.js` | inheritance, the listener methods, the attributes' accessors |
| `listeners.js` | message events |
| `handler-attributes.js` | the attributes' values |
| `on-property.js` | an own `on<type>` property, and the attribute managing its type |
| `close.js` | close events |
| `node-helpers.js` | the `node:events` helpers |
| `gc.js` | a socket JavaScript dropped |
