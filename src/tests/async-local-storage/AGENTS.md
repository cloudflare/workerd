# AsyncLocalStorage and AsyncResource

The behaviour of node:async_hooks' `AsyncLocalStorage` and `AsyncResource` as
implemented in workerd, kept in lockstep with the test suite in this
directory. **The tests are the normative artifact.** The cells run the same
modules (`als-modules.capnp`):

| Cell | Implementation | Flags the suite branches on |
| --- | --- | --- |
| `als-cpp` | `api/node/async-hooks.{h,c++}` | `set_tostring_tag` (from the date) |
| `als-opt-in-cpp` | the same | also `spec_compliant_property_attributes` and `immutable_api_prototypes` (`--experimental`) |
| `als-ts`, `als-opt-in-ts` | `src/node/internal/async_local_storage.ts`, under the `TS_ASYNC_LOCAL_STORAGE` autogate | as the C++ cell of the same name |

`which-impl.js` reads the flags; a cell's `USING_TS_IMPL` binding says which
implementation it means to run, and `api-surface.js` checks that it does. The
C++ cells have no `@all-autogates` variant, since enabling every autogate
enables `TS_ASYNC_LOCAL_STORAGE`.

Both implementations keep the stores in the same `jsg::AsyncContextFrame`,
which promise reactions, timers, I/O continuations and tracing capture and
restore. The TypeScript classes only switch which frame is current, through
node-internal:async_hooks' `AsyncContextKey`, `CapturedAsyncContext` and
`AsyncContextOps`, and restore the prior frame in a `finally`.

## Core semantics

- **Shape** (`api-surface.js`): what JSG gives a resource type. Methods and
  the `name` getter are enumerable, configurable and in declaration order,
  then `constructor`, the `Symbol.toStringTag` under `set_tostring_tag`, the
  `cloudflare:internal-class` marker and util.inspect()'s hook. Lengths are 0,
  or the number of required arguments under
  `spec_compliant_property_attributes`; the constructors' are always 0.
  Instances have no own properties and can't be structured-cloned.
- **Arguments** (`arguments.js`): JSG's receiver check, conversion order and
  messages. Calling a constructor without `new` throws; `run()` and
  `enterWith()` with no argument throw for the missing value before the
  callback is looked at; `triggerAsyncId` in the AsyncResource options throws.
- **Semantics** (`semantics.js`): `run()` and `exit()` call the callback with
  the global as `this` and restore the prior store when it returns or throws.
  `exit()` stores `undefined`, which hides the default value. `enterWith()`
  switches the current frame without restoring it; `disable()` returns the
  instance and makes `getStore()`, `run()`, `exit()` and `enterWith()` no-ops.
  Bound functions and snapshots run in the frame current when they were made.
- **Propagation** (`propagation.js`): through `await`, promise reactions,
  `queueMicrotask()`, timers, `fetch()`, EventTarget, diagnostics_channel and
  EventEmitterAsyncResource. Thenables' `then()` sees no store.
- **Requests** (`requests.js`): under
  `bind_asynclocalstorage_snapshot_to_request`, a function captured in one
  request throws when called in another.
- **GC** (`gc.js`) and **termination** (`termination.js`): a store is
  collected with its last frame, and a Durable Object aborted inside `run()`
  leaves no store behind for the next request.

## Ledger

Where the TypeScript implementation differs from the C++. Each row is pinned
on both sides with a `usingTsImpl` branch, or by an implementation-aware
assertion where named.

| # | Area | C++ | TypeScript | Test |
| --- | --- | --- | --- | --- |
| 1 | `Function.prototype.toString()` | `function AsyncLocalStorage() { [native code] }` | the function's source | `api-surface.js` |
| 2 | The stack of an error thrown by a method | starts at the caller | starts in `node-internal:async_local_storage` | `arguments.js` |
| 3 | Nesting `run()`, `exit()`, bound functions and `runInAsyncScope()` | each level enters V8 again from C++; a `RangeError` before 1000 levels | limited by the JavaScript stack alone | `depth.js` |
| 4 | Startup snapshot of an instance with a `defaultValue`, or of a function `AsyncLocalStorage.bind()` returns outside any store | the zygote rejects the snapshot | carried by the snapshot | `api/tests/startup-snapshot-node-test.js`, `startup-snapshot-functions-test.js` (each case reports which class it got) |

Bound inside `run()`, a function holds a frame, and the zygote rejects it
under both (`startup-snapshot-functions-test.js`).
