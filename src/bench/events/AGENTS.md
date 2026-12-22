# src/bench/events/

Comparative benchmarks of the two EventTarget and Event implementations:
the C++ one (`src/workerd/api/basics.h`) and the TypeScript one
(`src/per_isolate/events/`, under the `TS_EVENT_TARGET` autogate). Both
cells run the same modules, so their reports compare case by case.
Correctness and parity are `src/tests/events/`'s job; this suite only
measures. It follows `src/bench/streams/AGENTS.md` (one module list in
`events-modules.capnp`, explicit re-exports in `main.js`, configs without
a compatibility date, a TS cell that adds only the autogate, and a C++
cell whose `@all-autogates` variant leaves it out), except that it is one
directory rather than one per area.

## Groups

| Module | Group | Measures |
| --- | --- | --- |
| `construction.js` | `construction` | `new Event()`, `CustomEvent` and `MessageEvent`, and the first read of a new event's `type` |
| | `attributes` | Reading `type` from an `Event` and a `MessageEvent`, `preventDefault()` |
| `dispatch.js` | `dispatch` | `dispatchEvent()` with 0, 1, 10 and 256 listeners, and with a new event each time |
| | `listeners` | Adding and removing 16 and 256 listeners, `once`, `{ signal }` |
| `runtime.js` | `runtimeDispatch` | `AbortController.abort()`: the runtime's C++ dispatch to a signal whose wrapper was never made, to one without listeners, and to listeners and `onabort` |
| `websocket.js` | `websocket` | Messages between the ends of a `WebSocketPair` in one isolate |
| `service-worker-fetch.js` | `serviceWorkerFetch` | A request through a service binding to a service-worker syntax Worker (`service-worker.js`), whose `fetch` event the runtime dispatches at the global scope |

The `startup:` groups, which every bench reports, include what the
TypeScript implementation adds to making each context.

## Comparing the cells

Under `TS_EVENT_TARGET`, Event, CustomEvent and EventTarget are TypeScript,
while the runtime's own events (MessageEvent, FetchEvent, ...) and targets
(WebSocket, AbortSignal, Performance) stay C++ objects that the TypeScript
code adopts the first time it touches one: the cases on them include that
cost, and the `first read` cases measure it for events. An
AbortSignal whose wrapper was never made is never adopted, and the
runtime's dispatch to it calls no JavaScript in either cell
(`abort(), signal never read`).

## Writing cases

Cases follow `src/bench/streams/AGENTS.md`: the same code in both cells,
checked work, and counts (`x16`, `x256`) that keep them off the
measurement floor. Listeners have block bodies: a listener that returns a
value makes the runtime log a warning on every call, which would be most
of what a case measures.

## Running

```
just wd-bench //src/bench/events:events-cpp@
just wd-bench //src/bench/events:events-ts@
just wd-bench //src/bench/events:events-ts@ '*:dispatch/*'
```

Run them in workerd's own workspace. A workspace that builds the
bootstrap's compile caches under other V8 flags than workerd's makes
workerd reject them and compile the bootstrap from source, which inflates
the `startup:` groups, the TypeScript cell's the most.

`bazel test --test_tag_filters= //src/bench/events/...` runs the `@smoke`
variants.
