# src/bench/abort/

Comparative benchmarks of the two AbortSignal and AbortController
implementations: the C++ one (`src/workerd/api/basics.h`) and the TypeScript
one (`src/per_isolate/abort/`, under the `TS_ABORT_SIGNAL` autogate, which
takes effect with `TS_EVENT_TARGET`). Every cell runs the same modules, so
their reports compare case by case. Correctness and parity are
`src/tests/abort/`'s job; this suite only measures. It follows
`src/bench/streams/AGENTS.md` (one module list in `abort-modules.capnp`,
explicit re-exports in `main.js`, configs without a compatibility date, and
C++ cells whose `@all-autogates` variants leave out the gates they don't
have), with the differences below.

## Cells

| Config | AbortSignal | EventTarget |
| --- | --- | --- |
| `abort-cpp.wd-bench` | C++ | C++ |
| `abort-ts-event-target.wd-bench` | C++ | TypeScript (`TS_EVENT_TARGET`) |
| `abort-ts.wd-bench` | TypeScript (`TS_ABORT_SIGNAL`) | TypeScript |

The budget compares `abort-ts` with `abort-cpp`. `abort-ts-event-target`
is the state `TS_ABORT_SIGNAL` is turned on from, since `TS_EVENT_TARGET`
rolls out first.

Every config pins `enable_abortsignal_rpc`, which the `rpc` group needs and
whose date is later than the newest date the build supports, on the
benchmarked Worker and on `target.js`, the Worker that the `subrequest` and
`rpc` groups call.

## Groups

| Module | Group | Measures |
| --- | --- | --- |
| `controller.js` | `controller` | `new AbortController()`, with its signal read and aborted, and `AbortSignal.abort()` |
| | `signalState` | Reading `aborted` and calling `throwIfAborted()` on a live signal, reading `reason` on an aborted one |
| `any.js` | `any` | `AbortSignal.any()` of 1, 4 and 16 sources, then one of them aborting, and of 4 that don't |
| `timeout.js` | `timeout` | `AbortSignal.timeout(0)`, until each signal's abort |
| `subrequest.js` | `subrequest` | `fetch()` through a service binding, with and without a signal |
| `rpc.js` | `rpc` | A JS RPC call without a signal, with a live one and with an aborted one, and one that reads `aborted` 256 times on the signal it receives |

Aborting a signal that has listeners or an `onabort` handler is
`src/bench/events/`'s `runtimeDispatch` group.

## Running

```
just wd-bench //src/bench/abort:abort-cpp@
just wd-bench //src/bench/abort:abort-ts-event-target@
just wd-bench //src/bench/abort:abort-ts@
just wd-bench //src/bench/abort:abort-ts@ '*:rpc/*'
```

Run them in workerd's own workspace, as `src/bench/events/AGENTS.md`
explains.

`bazel test --test_tag_filters= //src/bench/abort/...` runs the `@smoke`
variants.
