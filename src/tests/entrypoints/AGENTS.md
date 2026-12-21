# entrypoints

An informal specification of `WorkerEntrypoint`, `DurableObject` and
`WorkflowEntrypoint`, the base classes that `cloudflare:workers` exports, as
implemented in workerd, kept in lockstep with the test suite in this
directory. **The tests are the normative artifact.** The cells run the same
modules (`entrypoints-modules.capnp`):

| Cell                                      | Implementation                                                            | Flags the suite branches on                                                                 |
| ----------------------------------------- | ------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------- |
| `entrypoints-cpp`                         | `api/workers-module.{h,c++}`                                              | those the variant's date gives: `set_tostring_tag`                                          |
| `entrypoints-opt-in-cpp`                  | the same                                                                  | also `spec_compliant_property_attributes` and `immutable_api_prototypes` (`--experimental`) |
| `entrypoints-ts`, `entrypoints-opt-in-ts` | `src/per_isolate/entrypoints.ts`, under the `TS_RPC_ENTRYPOINTS` autogate | as the C++ cell of the same name                                                            |

`which-impl.js` reads the flags; a cell's `USING_TS_IMPL` binding says which
implementation it means to run. Every cell's `@all-autogates` variant runs it
through the startup snapshot, and with the Rust `ExecutionContext`
(`RUST_EXECUTION_CONTEXT`); the C++ cells' leaves `TS_RPC_ENTRYPOINTS` off.

Each check of one class (`shape.js`, `construct.js`, `instance.js`,
`pollution.js`) runs for `WorkerEntrypoint` and `WorkflowEntrypoint` in the
test handler, with its `ExecutionContext` as `ctx`, and for `DurableObject` in
the `Checks` Durable Object, with its `DurableObjectState` (`main.js`,
`dispatch.js`). `dispatch.js` also exports the classes the runtime has to
recognize by their base class.

## Core semantics

- **Where:** `cloudflare:workers` re-exports them from
  `cloudflare-internal:workers` (`EntrypointsModule`). Under `TS_RPC_ENTRYPOINTS`
  the module's properties are the classes `entrypoints.ts` exports, which
  `main-post.ts` loads as the context is created, and
  `api::getEntrypointClasses()` gives the runtime the same classes.
- **The constructor:** a function named after the class, of length 0, or 2
  under `spec_compliant_property_attributes`, whose [[Prototype]] is
  `Function.prototype`, with only `length`, `name` and `prototype` as own
  properties. `prototype` is writable unless `immutable_api_prototypes`
  (`shape.js`).
- **The prototype:** `constructor`, then JSG's marks: `Symbol.toStringTag`
  under `set_tostring_tag`, which is the C++ class's name, so
  `DurableObjectBase` for `DurableObject`; the internal-class marker; the
  inspect hook. No method, string-keyed or not: the runtime only looks for the
  prototype in an exported class's chain.
- **Construction:** called without `new`, it throws before it looks at its
  arguments. Then `ctx` is checked: any object or function for
  `WorkerEntrypoint`, a `DurableObjectState` for `DurableObject`, an
  `ExecutionContext` (C++ or Rust) for `WorkflowEntrypoint`. Then `env`: any
  object or function. Further arguments are ignored. The errors are JSG's
  TypeErrors, naming `DurableObject` `DurableObjectBase`, and their stacks
  start at the caller (`construct.js`).
- **The instance:** `ctx` and then `env` are set as by assignment (a
  subclass's or `Object.prototype`'s setter runs; a getter without a setter
  leaves the property unset, without throwing), so they are normally its only
  own properties, writable, enumerable and configurable. What a setter throws
  reaches the code that constructs the subclass, with the stack ledger row 3
  describes. It is made from the new target's prototype, and is not
  serializable: serializing it throws `DataCloneError` naming the class
  (`instance.js`), except as ledger row 2 says.
- **Dispatch:** a service binding naming a class whose own prototype chain
  reaches the `WorkerEntrypoint` constructor, however indirectly, gets an
  instance of it over RPC and `fetch()`; a Durable Object class extending
  `DurableObject` is an RPC target; a class extending nothing is still a
  Durable Object class (`dispatch.js`). The runtime compares constructors, not
  their `prototype` objects. A service binding naming a `WorkflowEntrypoint`
  subclass reaches an instance of it, with its `ctx` and `env`, and its
  `run(event, step)` runs over RPC as the Workflows engine calls it, with a
  stand-in `step`. `//src/workerd/server/tests/workflows:workflows-test`,
  whose `@all-autogates` variant enables `TS_RPC_ENTRYPOINTS`, runs one
  through the engine itself.
- **Pollution:** replacing built-ins (`Reflect`, `Object.defineProperty`,
  `Function.prototype` methods, `Error.captureStackTrace`, `TypeError`)
  changes nothing a constructor does (`pollution.js`).

## Ledger of differences

| #   | Behavior                                                                                                                                                       | C++                                                 | TypeScript                                                                               | Why                                                                                                                                                                                                                                                                                                                                   |
| --- | -------------------------------------------------------------------------------------------------------------------------------------------------------------- | --------------------------------------------------- | ---------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| 1   | `Function.prototype.toString()` of a constructor, and the messages that quote it, such as assigning `prototype` under `immutable_api_prototypes`               | `function WorkerEntrypoint() { [native code] }`     | the function's source                                                                    | Intentional: a function defined in JavaScript shows its source. Nothing should depend on it.                                                                                                                                                                                                                                          |
| 2   | Serializing an instance whose prototype is `Object.prototype` or `null`, which `Reflect.construct()` with such a new target or `Object.setPrototypeOf()` gives | throws `DataCloneError`                             | copies it as a plain object, its own properties; JS RPC does so only for `Object.prototype`, and throws for `null` as C++ does | The serializer reads the mark that makes an instance of a JavaScript class uncloneable only for an object with another prototype, so that plain objects stay cheap (`jsg/ser.h`). A C++ instance has internal fields, which make it a host object whatever its prototype. JS RPC serializes with `treatClassInstancesAsPlainObjects` off, so an object with a `null` prototype is a host object there too, and the mark is read (`worker-rpc.c++`). Only such a contrived instance is affected (`instance.js`). |
| 3   | The stack of an error that a subclass's `ctx` or `env` setter throws as the constructor sets it                                                                | the setter's frame, then the subclass constructor's | the same, with the bootstrap's frames (`construct()`, the base constructor) between them | The TypeScript constructor is JavaScript, whose frames a stack shows; a JSG constructor has none. Only the stack differs: the error is the same and reaches the same caller (`instance.js`).                                                                                                                                          |

Not a difference: `new WorkflowEntrypoint(Object.create(ctx), env)` is
accepted, whichever `ExecutionContext` `ctx` is: both implementations find the
instance in the prototype chain, through the same unwrap (`construct.js`).
