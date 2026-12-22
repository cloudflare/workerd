# src/per_isolate/events/

EventTarget plumbing for the bootstrap, the TypeScript EventTarget, Event
and CustomEvent, and the TypeScript classes of the events the runtime fires
with values of their own (MessageEvent, OpenEvent, CloseEvent, ErrorEvent,
PromiseRejectionEvent). Parent directory conventions (primordials
discipline, private-brand dispatch, no `instanceof`) apply; see
`src/per_isolate/AGENTS.md`.

## FILE MAP

| File | Role |
| ---- | ---- |
| `event-target-internals.ts` | The seam every bootstrap EventTarget subclass goes through to reach the EventTarget it extends: the base class, listener-count hooks, `on<type>` handler attributes, dispatch with an explicit exception policy, and trusted event creation. The contract is in the file header. It has two arms, over the TypeScript EventTarget under the `TS_EVENT_TARGET` autogate and over the C++ one otherwise. |
| `event.ts` | The TypeScript Event and CustomEvent, and the dispatch steps EventTarget performs on an event (`eventInternals`). |
| `message-event.ts` | The TypeScript MessageEvent, and the factory of the 'message' events a WebSocket, an EventSource and a MessagePort fire. |
| `open-event.ts` | The TypeScript OpenEvent, which is not a global, and the factory of the 'open' event an EventSource fires. |
| `close-event.ts` | The TypeScript CloseEvent, and the factory of the 'close' event a WebSocket fires. |
| `promise-rejection-event.ts` | The TypeScript PromiseRejectionEvent, which cannot be constructed, and the factory of the 'unhandledrejection' and 'rejectionhandled' events the global scope fires. |
| `error-event.ts` | The TypeScript ErrorEvent, and the factory of the 'error' event the runtime fires for `reportError()`, an uncaught exception, a WebSocket and an EventSource. |
| `event-target.ts` | The TypeScript EventTarget. |
| `flags.ts` | The compatibility flags the three classes follow, read once, after the snapshot. |
| `install.ts` | Puts the classes in place of the C++ ones under the `TS_EVENT_TARGET` autogate, and re-parents the runtime's C++ targets and events onto them: `main-post.ts` calls `installEvents()`, then `applyCompatFlags()`, once it has installed the C++ classes from `GlobalNestedTypes`. |
| `cpp_exports.ts` | The frozen table of functions the runtime calls under the `TS_EVENT_TARGET` autogate to fire events at its targets, ask about their listeners and set their `on<type>` attributes. `installEvents()` loads it. |

`../abort/abort-internals.ts` gives `event-target.ts` the AbortSignal
operations the `signal` option needs, for either AbortSignal. Under the
`TS_ABORT_SIGNAL` autogate, `../abort/abort-signal.ts` extends
`event-target.ts` directly rather than through the seam: it exists only with
the TypeScript EventTarget, and removes every listener of a signal that
aborts. `install.ts` installs it with the other classes.

## KEY RULES

- A bootstrap EventTarget subclass extends `EventTarget` from
  `events/event-target-internals` and reaches EventTarget internals only
  through that module, never through `nativeOps('events')`, the
  `EventTarget` primordial or `event-target.ts` directly, so that it is the
  same under both arms of the module.
- Listener-count hooks run synchronously inside `addEventListener()`,
  `removeEventListener()` and dispatch: they must neither run user code nor
  throw.
- Events the runtime fires are dispatched through the module's
  `dispatchEvent()`, with the policy from `effectiveExceptionPolicy()`, as
  C++ subclasses use `dispatchEventImpl()`. The public `dispatchEvent()` is
  for user-constructed events.
- A subclass that replaces a C++ class gets a parity suite under
  `src/tests/events/<api>/`, run against both implementations; see
  `src/tests/events/AGENTS.md`.
- The TypeScript classes behave as the C++ classes do under every flag,
  down to JSG's messages and property layout (the parity suites
  `src/tests/events/event/`, `src/tests/events/event-target/` and
  `src/tests/events/value-events/` pin each difference).
- Under the gate the runtime's own targets, and the events whose classes
  extend `ExtendableEvent` (`FetchEvent`, ...), are still C++ objects, but
  they have no C++ members of EventTarget's or Event's: the C++
  `EventTarget` and `Event` register none, and `installEvents()` makes the
  classes that extend them inherit from the TypeScript ones instead
  (`reparentNativeClasses()`). It throws if a class's parent is not the one
  it expects. The global scope's chain ends at `EventTarget.prototype`, so
  the global's methods are EventTarget's, and an undefined or null receiver
  stands for the global.
- The members and `cpp_exports.ts` take the runtime's targets and events as
  they are. The global scope's state lives in `event-target.ts`;
  `cpp_exports.ts` takes `undefined` for it. A C++ target or event is
  adopted the first time either touches it: its state goes on its wrapper
  under the V8-private key a TypeScript one uses
  (`workerd:eventTargetState`, `workerd:eventState`), a C++ event's flags
  are copied once, and from then on the TypeScript state is the one that
  counts. An adopted C++ target hears of a change in the number of
  listeners of a type it observes (`getObservedListenerTypes()` in
  `api/basics.h`) through `nativeOps('events').nativeListenerCountChanged()`.
  The C++ global scope hears of its promise rejection listeners through
  `rejectionListenerCountChanged()`, since counting them for each rejection
  must not call into JavaScript.
  C++ reaches the TypeScript state only through `api/js-event-target.h`,
  which answers a question about a target with no state without calling
  JavaScript.
- `main-post.ts` loads `event.ts` and `event-target.ts`, through
  `install.ts`. Neither reads compatibility flags as it loads: they read
  them through `flags.ts`, and `applyCompatFlags()` adjusts the prototypes
  in place.
- The modules build their own lists, such as a dispatch's callbacks, in
  `internalArray()`s (`../internal-array.ts`), so that no accessor or
  `constructor` that user code puts on `Array.prototype` runs
  (`src/tests/events/event-target/pollution.js`).
