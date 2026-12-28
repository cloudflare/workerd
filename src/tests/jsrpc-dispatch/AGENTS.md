# jsrpc-dispatch

An informal specification of how the JS RPC server side (the "receptionist")
decides what a remote caller may reach, kept in lockstep with the test suite
in this directory. **The tests are the normative artifact.** They pin today's
C++ dispatch (`JsRpcTargetBase`, `EntrypointJsRpcTarget` and
`TransientJsRpcTarget` in `api/worker-rpc.c++`) exactly, odd behaviour
included, so that another implementation (the planned Rust port of server
dispatch) can be checked against them. Nothing here is a design goal: where
the behaviour looks wrong it is listed under "Pinned oddities", not fixed.

The cells run the same modules (`jsrpc-dispatch-modules.capnp`):

| Cell                              | Implementation       | Flags the suite branches on                                                                     |
| --------------------------------- | -------------------- | ----------------------------------------------------------------------------------------------- |
| `jsrpc-dispatch-cpp`              | `api/worker-rpc.c++` | those the variant's date gives: `set_tostring_tag`                                              |
| `jsrpc-dispatch-experimental-cpp` | the same             | also `experimental` (for `getRpcMethodForTestOnly()`) and `js_rpc`, which need `--experimental` |

`wd_test()` runs each cell at the oldest date (`@`), the newest date with
every flag (`@all-compat-flags`) and with every autogate (`@all-autogates`).
So an autogate that replaces `WorkerEntrypoint`, `DurableObject` or
`RpcTarget`, with a TypeScript class say, runs this suite too: the
replacement must dispatch exactly as the C++ classes do.

`which-impl.js` reads the flags. A cell's `DISPATCH_IMPL` binding says which
dispatch it means to run. Nothing branches on it, and user code cannot tell
the implementations apart, so the cell's autogate list is the only guarantee
that it runs the one it names.

## Adding an implementation cell

1. Copy `jsrpc-dispatch-cpp.wd-test` (and the experimental cell) to
   `jsrpc-dispatch-<impl>.wd-test`. Rename the service and the
   `uniqueKey`s, set `DISPATCH_IMPL`, and add the autogate that selects the
   implementation under `autogates = [...]`.
2. Add a `wd_test()` for it to `BUILD.bazel` with `shard_count = 4` and
   `supports_sharding = True`. Give the existing C++ cells
   `all_autogates_variant_excludes = ["<gate>"]`, without the
   `workerd-autogate-` prefix, so their `@all-autogates` variants keep
   running C++.
3. Add a row to the table above. Don't change a test to make the new cell
   pass. If the difference is intended, record it in a ledger of
   differences in this file and branch on `dispatchImpl` only for that
   row.

## How the tests drive the server

The Worker binds to itself (`ENTRY`, `FACTORY`, `FUNCTIONAL`, `ACTOR`,
`LEGACY`), so each call goes through a real JS RPC session, and the server
side runs in the tests' isolate. The fixtures record what ran, with its
`this` and arguments, in `fixtures.js`'s `seen`.

The client's stubs only send names their wildcard property answers: string
names, not array indices, that are not found on the stub or its prototype
chain. `helpers.js`'s `raw()` empties the prototype chain for one lookup, so
a test can send `fetch`, `dup`, `constructor`, `toString`, `__proto__` and
the like. `checkTable()` sends every name through it. A row is
`[path, op, expected, args]`: `get` awaits the property (a `getProperty`
call), `call` calls it. The target function gives a fresh stub for each row,
which `checkTable()` disposes after the row. Each module tests one area and
lists all of a table's mismatches in one failure.

## The rules

### The request

- A call names a path of strings and either calls it with arguments or
  reads it (`await stub.a.b`). The client sends a single name as
  `methodName` and longer paths as `methodPath`; the server would treat a
  one-element `methodPath` the same, but no client sends one. Calling a
  callable stub itself sends an empty path, which calls the target.
- Symbols and array-index names (`'0'`, up to `'4294967294'`) cannot be
  sent through a stub's properties; only `getRpcMethodForTestOnly()` on a
  service binding or Durable Object stub, under `experimental`, sends them,
  as the first name (`names.js`). The client also refuses `then` as the
  first name of a stub or binding, so that it is not a thenable, but sends
  it further down.

### The target, and which properties are reachable

Each step looks the name up on the current object by one of two rules:

- **Own properties only** (a plain object, a function): the name must be an
  own property, of any value, `undefined` included. Accessors run, with the
  object as `this`. Inherited properties, from `Object.prototype` or
  `Function.prototype`, are refused. An own property shadowing one of
  `Object.prototype`'s (`hasOwnProperty`, an own data property named
  `__proto__`) is reachable (`plain-objects.js`, `functions.js`).
- **Prototype properties only** (a class instance): an own property is
  refused, so class fields, properties set in the constructor and the
  base classes' `env` and `ctx` are unreachable. Otherwise the name is read
  as `instance[name]`, running a getter with the instance as `this`, then
  read again on `Object.prototype` (`Object.prototype[name]`, running an
  accessor there with `Object.prototype` as `this`). If the two values are
  the same value (V8's `==` on handles, so identity for objects), the name is
  refused. So `undefined` is refused: a missing name, a getter returning
  undefined (after running it), a setter without a getter, a prototype
  property holding undefined. Static members and private `#names` are not
  properties of the instance (`class-members.js`, `pollution.js`).

The top-level target decides the starting rule:

| Target                                                                   | Rule                    | Reserved names |
| ------------------------------------------------------------------------ | ----------------------- | -------------- |
| A `WorkerEntrypoint` or `DurableObject` subclass                         | prototype               | entrypoint     |
| A Durable Object class extending nothing, under `js_rpc`                 | prototype               | entrypoint     |
| A functional entrypoint (an exported plain object)                       | own                     | entrypoint     |
| An `RpcTarget` instance (or Proxy whose prototype chain has `RpcTarget`) | prototype               | transient      |
| A plain object in `new RpcStub()`, or a plain result pipelined on        | own                     | transient      |
| A function                                                               | own                     | transient      |
| A service binding returned by a call, pipelined on                       | prototype               | transient      |
| The result of a call that is neither (a primitive, a Map), pipelined on  | own, of an empty object | transient      |

A Proxy is classified by its `getPrototypeOf` trap, not by the object it
wraps: one claiming `Object.prototype` gets the own rule, one claiming
`RpcTarget.prototype` the prototype rule (`proxyFakingItsPrototype`).

- **Entrypoint reserved names:** `fetch`, `connect`, `alarm`,
  `webSocketMessage`, `webSocketClose`, `webSocketError`, `dup`,
  `constructor`. **Transient:** `dup`, `constructor`. A reserved name is
  refused whether or not the object defines it, before anything is read.
  The set is the session target's, and applies to every step of the path.
- A Durable Object class that extends nothing, without `js_rpc`, refuses
  every call and read before the name is looked at, reserved names
  included, though after the class is constructed; `fetch()` still works
  (`legacy.js`).

### Paths

- Each name but the last must give an object that is a plain object (its
  prototype is `Object.prototype`; for a Proxy, as its `getPrototypeOf`
  trap says), an `RpcTarget` instance (for a Proxy, `RpcTarget.prototype`
  on the chain its trap gives), a stub, a service binding, an `RpcProperty`
  reached through a stub or a binding earlier on the path, or a function.
  The next step uses that kind's rule. A primitive, an array, a Map, an
  object with a null prototype, a class instance not extending `RpcTarget`
  (or a class prototype, see `__proto__` below), or any other
  `RpcProperty` (one held by a plain object, or one a pipelined service
  binding gives, see oddity 10) stops the path, refused naming that step
  (`nested-paths.js`).
- Through a stub or a service binding, a name its wildcard property answers
  is forwarded, and the rest of the path is looked up by the remote
  dispatch. A name the stub or binding itself defines (a binding's
  `fetch()`, say) is a prototype property, and is called locally on it.
- The method is called with `this` set to the object the last name was read
  on: the instance for a class method or a getter's function, the holding
  object for a nested method, the function for a function's property, the
  Proxy for a Proxy target, the returned object itself (not a copy) for a
  pipelined plain result (`invocation.js`).

### Invocation and results

- `call` requires the value to be callable, else "is not a function". Any
  `RpcProperty` is callable, also one a path could not pass through, and
  calling it forwards the call.
- Arguments arrive deserialized, exactly as many as the caller sent,
  `undefined` included.
- A functional entrypoint's methods get the caller's one argument, then
  `env` and `ctx`, also those that declare fewer parameters. The function's
  `length` is checked first: 0 to 3 is accepted, 4 to 255 is refused with
  `Cannot call handler function`, and anything else as unreasonable. Then
  the caller must have sent exactly one argument (`functionalEntrypoint`,
  `functionalArguments`).
- `get` resolves to the value; a returned function or `RpcTarget` becomes a
  stub, and a value the serializer refuses fails the call.

### What the caller gets for a refusal

A `TypeError` of the caller's realm, with `remote: true` and no
`retryable` (`errors.js`), whose message is one of:

- `The RPC receiver does not implement the method "<name>".` naming the
  step that was refused, not the whole path;
- `'<name>' is a reserved method and cannot be called over RPC.`;
- `"<a.b.c>" is not a function.`, naming the whole path joined with `.`,
  or `"(this)" is not a function.` for an empty path, when the stub called
  itself does not wrap a function;
- `The receiving Durable Object does not support RPC, ...` (see above);
- for a functional entrypoint, one of these, the first two naming the whole
  path:
  - `Attempted to call RPC function "<a.b>" with the wrong number of arguments. ...`
  - `Cannot call handler function "<a.b>" over RPC because ...`
  - `RPC function has unreasonable length attribute: <n>`

An error a getter or method throws reaches the caller with its own type.

### User code the lookup runs

Pinned by `invocation.js`, `proxies.js` and `pollution.js`:

- Before the lookup, an entrypoint session constructs its class: a
  `WorkerEntrypoint` subclass for every call, a Durable Object class once
  per object. The constructor runs even when the call is then refused
  (`userCodeAtTargetCreation`).
- A getter runs once per lookup, also when its value is then refused; a
  setter never runs.
- An accessor on `Object.prototype` runs twice for a class instance
  (receiver the instance, then `Object.prototype`) and never for a plain
  object.
- A Proxy target's traps run as `getOwnPropertyDescriptor name`, then, if
  that passes the rule's own-property check (own for a plain object, not
  own for a class instance), `get name`.
- A Proxy on the path also runs `getPrototypeOf` twice to classify it.

## Pinned oddities

Behaviour these tests pin that looks unintended. None is known to be
exploitable; each is a place where a port must copy the behaviour or decide,
visibly, to change it.

1. **A method read as a property loses its `this`.** `await stub.method`
   gives a stub of the bare function, and calling that stub sends an empty
   path, so the method runs with `this` set to the function, not the
   instance (`methodReadAsAProperty`).
2. **(bug?) The entrypoint's reserved names apply through the whole path.**
   `env.SVC.target.fetch()` is refused when `target` is an `RpcTarget`
   reached through a `WorkerEntrypoint`, though the same object as a stub
   allows `fetch`, `alarm` and the rest (`nestedPathsFromEntrypoint`).
   Reserved names belong to the session target, not to the object.
3. **A functional entrypoint inserts `env` and `ctx` into nested calls**,
   and applies its one-argument rule to them: `env.SVC.nested.fn(x)` calls
   `fn(x, env, ctx)` (`functionalArguments`).
4. **`__proto__` is reachable on a class instance.** Its value, the class
   prototype, differs from `Object.prototype.__proto__` (null), so a read
   reaches the serializer, which refuses it naming the base class, and a
   call says "is not a function". Paths cannot pass through it
   (`protoName`, `protoNameValue`).
5. **(bug?) The `Object.prototype` check compares values of the same
   name.** A prototype member holding `Object.prototype.hasOwnProperty`
   under another name is callable. A getter on `Object.prototype` returning
   a new function each time passes the check, so a Worker that adds one
   makes the name callable on every class instance, and it runs twice per
   lookup (`objectPrototypePollution`).
6. **`undefined` is refused only on class instances.** A getter returning
   `undefined` on a class instance runs and then is reported as not
   implemented; on a plain object an own `undefined` property is returned.
7. **A function's own `name`, `length` and `prototype` are reachable**, as
   any own property is (`functionStub`).
8. **Pipelining on a primitive or a Map result goes to an empty plain
   object**, so `constructor` and `dup` are reported reserved, not missing
   (`pipelinedNonPipelinable`).
9. **(bug?) A service binding on the path runs its own methods.** Through
   an `RpcTarget` session, `stub.nested.binding.fetch(url)` calls the
   binding's own `fetch()` in the server's Worker, because the binding's
   methods are prototype properties: the server sends an HTTP request to
   the bound service, instead of forwarding an RPC call named `fetch`.
   A service binding returned by a call and pipelined on does the same
   (`nestedPathsFromRpcTarget`, `pipelinedServiceBinding`). An entrypoint
   session reserves `fetch` and `connect`, but an `RpcTarget` session
   reserves only `dup` and `constructor`, so the binding's other methods
   (`connect()`, `queue()`, `scheduled()`) are presumably reachable the same
   way; only `fetch()` is tested.
10. **A pipelined service binding forwards one name, not a path.**
    `factory.binding().method()` reaches the bound entrypoint, but
    `factory.binding().nested.fn()` is refused naming `nested`: a path may
    pass through an `RpcProperty` only after stepping through a stub or a
    binding, and the binding here is the session target, not a step
    (`pipelinedServiceBinding`).

## Not covered here

- What a caller cannot express from JavaScript: an empty path to an
  entrypoint, an index name below the first step, a symbol. A Cap'n Proto
  client in a C++ test can send these.
- The retry claim's second, side-effect-free lookup
  (`findMethodWithoutUserCode()`, which must agree with `tryGetProperty()`
  for `retryable()` methods): `api/jsrpc-call-plan-test.c++`.
- Wrapper modules (`wrapperModule`), which only internal Durable Objects
  use.
- Serialization, streams, disposal, cancellation, tracing and output gates,
  which `api/tests/js-rpc-*` and the `jsrpc-*` C++ tests cover.
- Client-side flags: `rpc` (stubs on service bindings) and
  `fetcher_no_get_put_delete` (whether `get`, `put` and `delete` are
  `Fetcher` methods, and so never sent) change what a caller sends, not
  how the server dispatches it. The only flag dispatch reads is `js_rpc`.
