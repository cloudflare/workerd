# jsrpc-client

An informal specification of what a JS RPC caller sees, kept in lockstep
with the test suite in this directory. **The tests are the normative
artifact.** They pin today's C++ client (`JsRpcStub`, `JsRpcPromise`,
`JsRpcProperty` and `callImpl()` in `api/worker-rpc.c++`, and the
`Fetcher` and Durable Object stubs that hand out `JsRpcProperty`s) exactly,
odd behaviour included, so that another implementation (the planned Rust
port of the client call engine) can be checked against them. Nothing here
is a design goal: where the behaviour looks wrong it is listed under
"Pinned oddities", not fixed.

What a server lets a caller reach (which names, which `this`, reserved
names, the refusal messages) is `src/tests/jsrpc-dispatch`'s subject; this
suite uses it only where the caller's side changes the outcome.

The cells run the same modules (`jsrpc-client-modules.capnp`):

| Cell                               | Implementation       | `rpc_dispose_cancels_call` | `rpc_params_dup_stubs` |
| ---------------------------------- | -------------------- | -------------------------- | ---------------------- |
| `jsrpc-client-cpp`                 | `api/worker-rpc.c++` | by date: off, then on      | by date: off, then on  |
| `jsrpc-client-cancel-transfer-cpp` | the same             | on                         | off                    |
| `jsrpc-client-nocancel-dup-cpp`    | the same             | off                        | on                     |

`wd_test()` runs each cell at the oldest date (`@`), the newest date with
every flag (`@all-compat-flags`) and with every autogate (`@all-autogates`),
so the three cells give every combination of the two flags, and the date
also switches `set_tostring_tag`, `enhanced_error_serialization` and
`unhandled_rejection_after_microtask_checkpoint`, which the tests branch on
too. `which-impl.js` reads the flags. A cell's
`CLIENT_IMPL` binding says which client it means to run. Nothing branches
on it, and user code cannot tell the implementations apart, so the cell's
autogate list is the only guarantee that it runs the one it names.

## Adding an implementation cell

1. Copy the three cells to `jsrpc-client-<impl>.wd-test`,
   `jsrpc-client-cancel-transfer-<impl>.wd-test` and
   `jsrpc-client-nocancel-dup-<impl>.wd-test`. Rename the services, the
   `ENTRY` bindings' service names and the `uniqueKey`s, set `CLIENT_IMPL`,
   and add the autogate that selects the implementation under
   `autogates = [...]`.
2. Add a `wd_test()` for each to `BUILD.bazel`. Give the existing C++ cells
   `all_autogates_variant_excludes = ["<gate>"]`, without the
   `workerd-autogate-` prefix, so their `@all-autogates` variants keep
   running C++.
3. Add rows to the table above. Don't change a test to make the new cell
   pass. If a difference is intended, add a row to a ledger of differences
   here and branch on `clientImpl` only for that row.

## How the tests observe the callee

The Worker binds to itself (`ENTRY`, a `WorkerEntrypoint`, and `ACTOR`, a
Durable Object namespace), so every call goes through a real JS RPC
session, and the callees run in the tests' isolate, each in its own
request. They record what they ran in `fixtures.js`'s `seen`, plain data the
tests read after a call has returned. What happens in the caller's request
is reported through a `Probe`, a caller-side `RpcTarget` handed to the
callee: the callee calls `start()` when it runs and waits on
`waitForRelease()` until the test releases it, and a callee-side `Counter`
given a Probe holds a stub to it until the Counter is disposed, so the
Counter's disposal shows as the Probe's. Each time a Probe is wrapped in a
capability (passed over RPC, or `new RpcStub(probe)`), that wrapper calls
its `Symbol.dispose` when the last stub to it goes, so `localDisposed`
settles when the first wrapper is released; `localDisposedTimes(n)` waits
for `n`. Tests await those promises; none waits on time. The `local*`
members of `Probe` are only called on the object itself.

`main.js` wraps every test in `isolated()` (`helpers.js`), so no test leaks
work into the next. It clears `seen` before the test; after it, it awaits
every promise the test started without awaiting (`awaitAtEnd()`, which
`syncOutcomeOf()` uses for a returned promise, and which marks a call that
is only pipelined on handled), then fails the test if it left an unhandled
rejection. A listener installed when `helpers.js` loads records every
unhandled rejection in the isolate, callees' included. A test that holds a
callee (`hold()`, `holdThenCall()`) releases it in a `finally`; a canceled
`hold()` records nothing once released, so a Durable Object, whose request
outlives the canceled call, doesn't write to a later test's `seen`.

`helpers.js` describes each outcome as a short string, so a table lists
its expected outcomes and a failure lists every mismatch, with the actual
values. `outcomeOf()` awaits (so an `RpcProperty` sends a read), calling
`then()` itself so that an `RpcPromise` that rejects as it is made is
handled at once; `syncOutcomeOf()` doesn't await, and marks a returned
promise handled.

## The rules

### The client objects

- Calling a method returns an `RpcPromise`; reading a name on a stub, a
  service binding, a Durable Object stub, an `RpcPromise` or an
  `RpcProperty` returns a new `RpcProperty` each time. A returned
  `RpcTarget` or function arrives as an `RpcStub`.
- `RpcStub`, `RpcPromise` and `RpcProperty` are callable: `typeof` is
  `function`, but they are not `instanceof Function` (`shapes.js`). A
  service binding (`Fetcher`) and a Durable Object stub are objects and not
  callable.
- The prototypes' own members are: `RpcStub`: `constructor`, `dup`,
  `Symbol.dispose`; `RpcPromise`: `constructor`, `then`, `catch`,
  `finally`, `Symbol.dispose`; `RpcProperty`: `constructor`, `then`,
  `catch`, `finally` (no `Symbol.dispose`); plus `Symbol.toStringTag` under
  `set_tostring_tag`. `new RpcPromise()` and `new RpcProperty()` throw
  `Illegal constructor`; `new RpcStub(object)` makes a local stub.
- A name not found on the object or its prototype chain is answered with an
  `RpcProperty`: only string names that are not array indices, and never
  `then` on a stub or a binding, so neither is a thenable. So `call`,
  `apply`, `bind`, `length`, `name`, `toJSON`, and on a stub `catch` and
  `finally`, are RPC names; `constructor`, `toString`, `valueOf`,
  `hasOwnProperty` and `__proto__` are Object.prototype's or the
  prototype's. `Object.keys()` is empty, `'x' in` is true for any such
  name, `Object.hasOwn()` false (`ownNames`, `reflection`).
- Assigning a name creates an own property that shadows the remote name;
  deleting it restores the `RpcProperty` (`identityAndWrites`).
- `String()`, template literals and `JSON.stringify()` send nothing
  (`conversions`).

### Calls and paths

- `stub.a.b.c(args)` sends one call naming the path; `await stub.a.b`
  sends one property read. Calls on a pending promise are pipelined to its
  result: `stub.f().g()`, `stub.f().a.g()`, `await stub.f().a`. Calling a
  promise or a stub (`stub.f()()`) calls the result itself, an empty path
  (`calls.js`).
- A property torn off its stub still calls its path; `Reflect.apply` and
  `new` call it too. Arguments arrive exactly as passed.
- A path holds at most 65 names below a stub, a binding or a promise.
  Reading the 66th throws `TypeError: RPC pipelined property path is too
  deep (max 64).` synchronously, as does `'x' in` the 65th. A promise
  starts a new count (`pathDepth`).

### Thenables

- `then()`, `catch()` and `finally()` return a native `Promise`, and throw
  synchronously unless each handler passed is a function (an omitted second
  argument to `then` is allowed), naming the C++ class: `Failed to execute
  'then' on 'JsRpcPromise': parameter 1 is not of type 'Function'.`
  (`thenArguments`).
- An `RpcPromise` sends its call once; every await gives the same value,
  the same object for an object. An `RpcProperty` sends a new read on each
  `then()`, `catch()` or `finally()`, so each await gives a new value
  (`awaitingTwice`).
- Awaiting a settled `RpcPromise` takes 3 microtasks (a native promise 1);
  its `then()` result settles after 1; handlers run in registration order,
  interleaved with native promises' (`microtasks`).
- Awaiting a stub, a binding or a Durable Object stub gives the object
  itself (`adoption`).

### Pipelining by state (`pipeliningByState`)

- Pending: the call goes to the callee's result. On a primitive or a Map it
  goes to an empty object: `does not implement the method "x"`.
- Settled to a stub: the call goes to the stub. Settled to an object: to a
  one-off stub around the object the caller holds, so reads give copies.
  Settled to a primitive: `TypeError: Can't pipeline on RPC that did not
  return an object.`
- Rejected, pending or settled: the call's error. Disposed: `Error: RPC
  promise used after being disposed.`

### Disposal (`disposal.js`, `cancellation.js`)

- A disposed stub still answers names; every call or read through it, or
  through a property read before the disposal, rejects with `Error: RPC
  stub used after being disposed.` Disposing again does nothing.
- `dup()` gives an independent stub; the target is disposed when the last
  stub to it is. An `RpcTarget`'s `Symbol.dispose` runs once per wrapper:
  each time it is passed over RPC, or wrapped by `new RpcStub()`
  (`stubToItsOrigin`).
- A call's result that is an object other than a stub (a plain object, an
  array, a Map, a property read's object) gets an own, non-enumerable,
  writable, configurable `Symbol.dispose` that disposes the stubs in it and,
  if the callee's object had a disposer, runs it. A `dup()` made before
  survives it. A stub result keeps its own.
- Disposing a settled promise disposes its result; awaiting it still gives
  the result. Disposing a pending promise: without
  `rpc_dispose_cancels_call`, the call completes and its result is disposed
  as it arrives; with the flag, the promise rejects with `AbortError: The
  RPC call was canceled because its promise was disposed.`, handlers
  registered earlier see that, and the callee releases the stubs it was
  passed at once. A call the callee already made through one of them is not
  canceled, and keeps its target alive until it returns, so the suite's
  callee waits on a separate gate. `using` behaves as an explicit dispose.
  A call pipelined on the promise before the dispose is not canceled with
  it: it completes, and only pipelining after the dispose fails
  (`disposeAfterPipelining`).
- `using` on an `RpcProperty` or a binding throws `TypeError:
  Symbol(Symbol.dispose) is not a function`.

### Stubs passed as arguments (`params.js`)

- With `rpc_params_dup_stubs` the caller keeps its stub. Without it the
  caller's stub is disposed as soon as the arguments are serialized, while
  the call is pending, for a stub nested in an object too; the callee's copy
  works until the call returns, and the target is disposed once, when that
  copy is released (`stubArgumentWhilePending`). This is intended:
  `transferredParamIsDisposedWhileCallIsPending` in
  `api/tests/js-rpc-params-transfer-ownership-test.js` tests it too.
- A stub passed twice in one call, for example once nested in an object
  and once directly, arrives as one stub in both places, with or without
  `rpc_params_dup_stubs`, so disposing one alias disposes the other.
- An `RpcTarget` passed directly is unaffected; the callee's stub to it is
  released when the call returns.
- A stub passed back to the Worker it points into arrives as an `RpcStub`,
  not the original object; a caller's own target returned to it comes back
  as an `RpcStub` (`targets.js`).

### Errors (`errors.js`)

- A callee's throw rejects with an error of the caller's realm, with
  `remote: true` as an own property. Without
  `enhanced_error_serialization`, only the type and message survive, a
  subclass's name is folded into the message (`Error: MyError: ...`), and a
  value that is not an Error becomes `Error(String(value))`. With it, own
  properties and a subclass's name survive and a thrown plain object
  arrives as a plain object, with `remote: true` added; primitives are
  still converted.
- Arguments that fail to serialize (a symbol, a WeakMap, a throwing getter,
  an `RpcPromise`, an `RpcProperty`) never throw: the call returns an
  `RpcPromise` that rejects with the error, as does any call pipelined on
  it.
- A callee using, in a later request, a stub it kept from an earlier one
  gets `Cannot perform I/O on behalf of a different request ... (I/O type:
  Client)`. Disposing it from that request works, and releases the target.

### Unhandled rejections (`unhandledRejections`)

- A call that rejects with nobody awaiting it is reported as an unhandled
  rejection, and so is a call that is only pipelined on; a handler
  registered later reports nothing more. So is a call that rejects without
  being sent (arguments that fail to serialize, a disposed stub).
- An `RpcPromise` that rejects as it is made, awaited at once, is reported
  too, unless `unhandled_rejection_after_microtask_checkpoint` is on:
  `await` calls `then()` a microtask later.
- Disposing a pending call that the disposal cancels marks it handled
  (`usingPendingCall`).

## Pinned oddities

Behaviour these tests pin that looks unintended. Each is a place where a
port must copy the behaviour or decide, visibly, to change it. Those marked
**(bug?)** deserve an owner's look; their rows carry a `TODO(bug?)`
comment in the tests.

1. **(bug?) `dup()` on a disposed stub is an internal error.** It hits
   `KJ_FAIL_ASSERT("JsRpcStub has none of capnpClient, rpcChannel, nor
   channelNumber?")`, logged as an error, and throws `Error: internal
   error; reference = ...` (`disposedStub`).
2. **(bug?) A failed call still transfers the stubs serialized before the
   failure.** Without `rpc_params_dup_stubs`, `env.ENTRY.echo(stub,
   Symbol())` rejects without sending anything, yet disposes `stub`, where a
   failed pipelined call transfers nothing
   (`stubArgumentFailedSerialization`). Only ownership is affected.
3. **Pipelining on a primitive result fails differently by timing:** "does
   not implement the method" while pending, "Can't pipeline on RPC that did
   not return an object." once settled (`pipeliningByState`).
4. **Calling a result that is not a function says `"(this)" is not a
   function.`**, naming no path (`callShapes`).
5. **`then()`, `catch()` and `finally()` reject non-function handlers
   synchronously**, unlike a native promise's, so `p.then(undefined, f)`
   and `p.finally()` throw (`thenArguments`).
6. **`catch()` and `finally()` on an `RpcProperty` send a property read**,
   as `then()` does, and each call sends another (`awaitingTwice`).
7. **`call`, `apply` and `bind` are RPC names**: `stub.f.call(null, x)`
   calls the remote `f.call`, which the server refuses (`callShapes`).
8. **An `RpcProperty`, a service binding and a Durable Object stub have no
   `Symbol.dispose`**, so `using` throws on them (`usingDeclarations`).
9. **The JSG names leak:** `Symbol.toStringTag`, `Object.prototype.toString`
   and the argument errors say `JsRpcStub`, `JsRpcPromise`,
   `JsRpcProperty`, not the exported names (`reflection`, `prototypes`).
10. **The depth limit counts from a promise**, so pipelining through calls
    has no limit, and `'x' in` a 65-deep property throws (`pathDepth`).
11. **A thrown plain object gains `remote: true`** under
    `enhanced_error_serialization` (`thrownValues`).
12. **Assigning to a stub or a binding shadows the remote name** with an own
    property (`identityAndWrites`).
13. **A call only pipelined on is an unhandled rejection** when it fails,
    though the pipelined call reports the same error
    (`unhandledRejections`).
14. **Awaiting an `RpcPromise` that rejects as it is made is an unhandled
    rejection** without `unhandled_rejection_after_microtask_checkpoint`
    (`unhandledRejections`).

## Covered elsewhere

- Server-side dispatch, reserved names, refusal messages, `this` and
  arguments as the callee sees them: `src/tests/jsrpc-dispatch`.
- Basic calls through bindings and Durable Objects, pipelining through
  proxies, leaked-stub disposal and callee context teardown, sharing
  promises and properties across requests, serializing an `RpcPromise` or
  `RpcProperty` as a return value, `durableObjectId` on errors, E-order,
  the original depth-limit test, streams: `api/tests/js-rpc-test.js`.
- Cancellation in depth (tail outcomes, a callee without the flag,
  callbacks held by the callee), and disposal that re-enters the call it
  cancels (`loopbackCalleeDisposesOwnCallPromise`,
  `streamPullDisposesOwnCall`, `disposeDuringErrorConversion`,
  `disposeDuringResultSerialization`, `loopbackDisposalBeforeFailure`,
  `loopbackDisposalReleasesArguments`):
  `api/tests/js-rpc-dispose-cancels-test.js`. A client cell in another
  language must pass those too.
- `dup()` methods on an `RpcTarget` and proxies under
  `rpc_params_dup_stubs`, failed pipelined calls not transferring:
  `api/tests/js-rpc-params-ownership-test.js`,
  `api/tests/js-rpc-params-transfer-ownership-test.js`.
- Pipelining on a rejected call (mutated rejection, GC and throwing
  accessors while the rejection is converted):
  `api/tests/js-rpc-rejected-pipeline-test.js`.
- Error stacks and own properties across flags: `api/tests/rpc-error-*`.
- GC of undisposed stubs and their warnings: `api/tests/rpc-stub-gc-*`.
- The call plan, replay and Durable Object retries, attempt observation:
  `api/jsrpc-call-plan-test.c++`, `api/jsrpc-call-retry-test.c++`,
  `api/jsrpc-call-observation-test.c++`.
- Tracing of calls and pipelined calls: `api/tests/jsrpc-*-trace-test.js`.

## Not covered

- The 32 MiB limit on serialized arguments, output gates, and `waitUntil()`.
- Stubs in `env` restored from a channel number (Dynamic Workers), and
  stubs stored irrevocably.
