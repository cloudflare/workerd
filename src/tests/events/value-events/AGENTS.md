# The value events

An informal specification of the classes of the events the runtime fires
with values of their own, as implemented in workerd, kept in lockstep with
the test suite in this directory. **The tests are the normative artifact.**
Event's own members are the event suite's (`../event/`). The suite covers:

- `MessageEvent`, the 'message' event a WebSocket, a MessagePort and an
  EventSource fire.
- `OpenEvent`, the 'open' event an EventSource fires.
- `CloseEvent`, the 'close' event a WebSocket fires.
- `ErrorEvent`, the 'error' event the runtime fires for `reportError()`.
- `PromiseRejectionEvent`, the 'unhandledrejection' and 'rejectionhandled'
  events the global scope fires.

The cells run the same modules (`value-events-modules.capnp`):

| Cell | Implementation | Flags the suite branches on |
| --- | --- | --- |
| `value-events-cpp` | `api/events.h` | none: the date-gated flags are pinned on |
| `value-events-cpp-opt-in` | the same | `pedantic_wpt`, `spec_compliant_property_attributes`, `immutable_api_prototypes` (`--experimental`) |
| `value-events-cpp-legacy` | the same | the date-gated flags pinned off; a second service adds `pedantic_wpt` |
| `value-events-ts`, `value-events-ts-opt-in`, `value-events-ts-legacy` | `src/per_isolate/events/`, under the `TS_EVENT_TARGET` autogate | as the C++ cell of the same name |

`which-impl.js` reads the flags; a cell's `USING_TS_IMPL` binding says which
implementation it means to run. The C++ cells' `@all-autogates` variant
leaves `TS_EVENT_TARGET` off.

Unlike the event suite's, each class's module holds under every cell,
branching on the date-gated flags it depends on, so the legacy cells run the
same modules as the others. Each service binds itself as `subrequest`, and
`server.js` is its `fetch()` handler, so that an EventSource can connect to
it and fire an `OpenEvent` and a `MessageEvent`. The runtime's `CloseEvent`
comes from one end of a `WebSocketPair` closing, its `ErrorEvent` from
`reportError()`, and its `PromiseRejectionEvent`s from a promise that is
rejected and handled later. Every cell has `expose_global_message_channel`,
for the MessagePorts a `MessageEvent` takes and fires.

## Core semantics

- **MessageEvent** is a global, as `CloseEvent` is, with the same length.
  `new MessageEvent(type, init)` takes the type as `Event` does and JSG's
  dictionary `Initializer` as `CloseEvent` takes its own. The members are
  read once each, in the order `bubbles`, `cancelable`, `composed`, `data`,
  `origin`, `lastEventId`, `source`, `ports`, each converted before the
  next is read: `data` kept as it is, `origin` as a USVString,
  `lastEventId` with ToString (a lone surrogate is row 3), `source` as a
  MessagePort, with undefined and null as null and anything else a
  TypeError under `dont_substitute_null_on_type_error` and null without
  it, and `ports` as an array, not a proxy of one, whose elements, read by
  index, must each be a MessagePort. The defaults are null, "", "", null
  and no ports. `data`, `origin`, `lastEventId` and `source` are
  read-only, enumerable, configurable own data properties of each event
  under every flag, and `ports` an own property too (row 4) whose every
  read gives a new, unfrozen array of the ports; in the order `ports`,
  `source`, `lastEventId`, `origin`, `data`, before Event's own
  properties. The runtime's events are trusted, of type `message`, and
  neither bubble, are cancelable nor are composed, with no ports: a
  WebSocket's has the message as `data` (a binary one a Blob under
  `websocket_standard_binary_type`, an ArrayBuffer without it), a null
  origin, no lastEventId and no source; a MessagePort's has a copy of the
  message, a null origin, no lastEventId, and the receiving port as its
  source; an EventSource's has the message's data, origin and
  lastEventId, and no source. An event is not serializable
  (`message-event.js`).

- **OpenEvent** is not a global: user code reaches the class only through
  an event's prototype. It cannot be constructed, with or without `new` or
  through a subclass: each throws TypeError "Illegal constructor". Its name
  is `OpenEvent` and its length 0 under every flag. Its prototype inherits
  from `Event.prototype` and has nothing but `constructor`,
  `Symbol.toStringTag` (under `set_tostring_tag`), the internal-class
  marker and the inspect hook. An event is trusted, of type `open`, and
  neither bubbles, is cancelable nor is composed; it has the own properties
  Event's flags call for, from the time a listener sees it, and is not
  serializable (`open-event.js`).
- **CloseEvent** is a global, on the global scope's prototype, and an own
  property of the global too under `spec_compliant_property_attributes`,
  which also makes its length 1 rather than 0. `new CloseEvent(type,
  init)` takes the type as `Event` does (a lone surrogate is row 3) and
  JSG's dictionary `Initializer`: undefined and null are empty, any other
  object is read, a function or an array included, and anything else is a
  TypeError. The members are read once each, in the order `bubbles`,
  `cancelable`, `composed`, `code`, `reason`, `wasClean`, each converted
  before the next is read: `code` as a C++ int (ToNumber; NaN and the
  infinities 0; truncated; a TypeError outside the int32 range), `reason`
  as a USVString (a lone surrogate becomes U+FFFD) and `wasClean` with
  ToBoolean. The defaults are 0, "" and false. `code`, `reason` and
  `wasClean` are read-only, enumerable, configurable own data properties
  of each event under every flag, in the order `wasClean`, `reason`,
  `code`, before Event's own properties; the prototype has no member of
  its own. The runtime's event is trusted, of type `close`, and neither
  bubbles, is cancelable nor is composed. An event is not serializable
  (`close-event.js`).
- **ErrorEvent** is a global, as `CloseEvent` is, with the same length.
  `new ErrorEvent(type, init)` takes the type as `Event` does and JSG's
  dictionary `ErrorEventInit` as `CloseEvent` takes its `Initializer`. The
  members are read once each, in the order `bubbles`, `cancelable`,
  `composed`, `message`, `filename`, `lineno`, `colno`, `error`, each
  converted before the next is read: `message` and `filename` with
  ToString (a lone surrogate is row 3), `lineno` and `colno` as C++ ints,
  and `error` kept as it is. The defaults are "", "", 0, 0 and undefined.
  The attributes are enumerable, configurable accessors of the prototype
  under every flag, in the order `filename`, `message`, `lineno`, `colno`,
  `error`, before `constructor`, with no setter; the getters are plain
  functions, named `get <attribute>` under
  `spec_compliant_property_attributes` and with an empty name otherwise,
  and throw JSG's Illegal invocation TypeError on anything an
  `ErrorEvent` constructor did not make, an `Event` made with `ErrorEvent`
  as its new target included. An event has only Event's own properties.
  `reportError(value)` fires a trusted `error` event at the global scope,
  neither bubbling, cancelable nor composed, whose `message` is V8's
  message for the value ("Uncaught ..."), whose `filename`, `lineno` and
  `colno` are where it was reported, and whose `error` is the value. An
  event is not serializable (`error-event.js`).
- **PromiseRejectionEvent** is a global, as `CloseEvent` is, but its
  length is 0 under every flag, and it cannot be constructed, as
  `OpenEvent` cannot. Its prototype has no member of its own. `reason` and
  `promise` are read-only, enumerable, configurable own data properties of
  each event under every flag, in that order, before Event's own
  properties. The global scope fires a trusted `unhandledrejection` event
  for a promise rejected with no handler, and a `rejectionhandled` event
  when one is added later; neither bubbles, is cancelable nor is composed.
  `promise` is the promise, and `reason` the value it was rejected with,
  whatever it is, for `unhandledrejection`, and undefined for
  `rejectionhandled`. An event is not serializable
  (`promise-rejection-event.js`).

Not pinned: what the runtime's next event inherits from after user code
assigns a class's `prototype`. For a C++ class, that depends on how many
objects V8 has already made from the class's template, which it caches:
early on, it is the assigned object; later, the original prototype. The
TypeScript classes, `Event` as well as the value event classes, make the
runtime's events from the original prototype, which they capture as the
bootstrap loads. Only an event that user code constructs inherits from
the assigned object, as `new` gives it.

## Divergence ledger (C++ vs TypeScript)

| # | Area | C++ | TypeScript | Pinned in |
| --- | --- | --- | --- | --- |
| 1 | the interface objects | inherit from `Function.prototype`, so have none of `Event`'s constants | inherit from `Event` (Web IDL), as the event suite's ledger row 3 says | `messageEventInterfaceObject`, `openEventInterfaceObject`, `closeEventInterfaceObject`, `errorEventInterfaceObject`, `promiseRejectionEventInterfaceObject` |
| 2 | `Function.prototype.toString()` of a constructor | `function OpenEvent() { [native code] }` | the function's source | `messageEventSourceText`, `openEventSourceText`, `closeEventSourceText`, `errorEventSourceText`, `promiseRejectionEventSourceText` |
| 3 | a lone surrogate in the type, as the event suite's ledger row 4 says, in `ErrorEvent`'s `message` or `filename`, or in `MessageEvent`'s `lastEventId` | becomes three U+FFFD: the C++ classes take a `kj::String`, through UTF-8 | kept, as Web IDL's `DOMString` does | `closeEventTypeAndArguments`, `errorEventTypeAndArguments`, `errorEventStringConversion`, `messageEventTypeAndArguments`, `messageEventLastEventIdConversion` |
| 4 | `MessageEvent`'s `ports`, a new array on every read | a native data property: its descriptor is `dataec`, and assigning it in strict mode throws "Cannot assign to read only property 'ports' ..." | an accessor without a setter, since no data property defined in JavaScript gives a new value on each read: its descriptor is `accessorec`, and assigning it in strict mode throws "Cannot set property ports of ... which has only a getter" | `messageEventPortsIsANewArrayOnEveryRead` |

## Compatibility flags

| Flag | Main cells | Unflagged side |
| --- | --- | --- |
| `workers_api_getters_setters_on_prototype` (2022-01-31) | on | the legacy cells: an event has each of Event's attributes as an own property |
| `set_tostring_tag` (2024-09-26) | on | the legacy cells: no `Symbol.toStringTag` |
| `pedantic_wpt` (dateless) | the opt-in cells, and the legacy cells' second service | the main cells |
| `spec_compliant_property_attributes` (experimental) | the opt-in cells | the main cells |
| `immutable_api_prototypes` (dateless) | the opt-in cells | the main cells |
| `dont_substitute_null_on_type_error` (2022-06-01) | the `@all-compat-flags` variants | the main cells: a `MessageEvent`'s `source` of the wrong type is null |
| `websocket_standard_binary_type` (2026-03-17) | the `@all-compat-flags` variants | the main cells: a WebSocket's binary message is an ArrayBuffer |

## Module map

| Module | Coverage |
| --- | --- |
| `message-event.js` | `MessageEvent`; rows 1, 2, 3, 4 |
| `open-event.js` | `OpenEvent`; rows 1, 2 |
| `close-event.js` | `CloseEvent`; rows 1, 2, 3 |
| `error-event.js` | `ErrorEvent`; rows 1, 2, 3 |
| `promise-rejection-event.js` | `PromiseRejectionEvent`; rows 1, 2 |
| `server.js` | the event stream an EventSource connects to |
