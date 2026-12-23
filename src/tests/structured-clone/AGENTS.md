# src/tests/structured-clone/

Tests for the global `structuredClone()`, which the per-isolate bootstrap
implements (`src/per_isolate/structured-clone.ts`) and `main.ts` installs on
`ServiceWorkerGlobalScope.prototype`.

The layout follows `src/tests/streams/AGENTS.md`:

- `structured-clone-modules.capnp` lists the modules once.
- `structured-clone.wd-test` runs that list.
- `main.js` re-exports every test by name.

The clone itself is the native serializer's, `jsg::structuredClone` in
`src/workerd/jsg/ser.c++`, reached through
`nativeOps('serialization').structuredClone()`: which
values clone, which objects transfer, and the `DataCloneError` and `TypeError`
texts (`cloning.js`). The TypeScript is the WebIDL layer in front of it.

## Semantics

- **Shape.** A method of `ServiceWorkerGlobalScope.prototype`, all three
  attributes true, defined after the properties JSG registers there, so
  `for...in` over the global visits it after them. `length` is 1 (WebIDL: the
  optional options argument does not count). Not a constructor.
  `Function.prototype.toString()` returns the method's source
  (`api-surface.js`).
- **Receiver.** `undefined`, `null` and the global are accepted, as WebIDL has
  it for an operation of the global. Any other receiver throws JSG's
  illegal-invocation `TypeError`. The check runs before any argument is read
  (`receiver.js`).
- **Argument count.** A call with no arguments throws JSG's `parameter 1 is
  not of type 'Value'` `TypeError` (`arguments.js`).
- **Options.** `undefined` and `null` mean no options. Any object, including
  functions and arrays, is a dictionary. A primitive throws `parameter 2 is
  not of type 'StructuredCloneOptions'`. `transfer` is read once, through the
  prototype chain, before the value is serialized (`arguments.js`).
- **`transfer`.** A WebIDL `sequence<object>`: any iterable, arrays, Sets,
  iterators and Proxies of arrays included, read through its own iterator, an
  array's included. As WebIDL reads one, `[Symbol.iterator]` and `next` are
  read once each, and the iterator is not closed when an element is rejected.
  A non-iterable or primitive `transfer` throws `... is not of type
  'sequence<object>'.`, and a non-object element, an array hole included,
  `... an element of the 'transfer' field ... not of type 'object'.`
  (`transfer-conversion.js`).
- **Pollution.** Built-ins that user code patches after startup, and
  accessors it defines at the indices of `Array.prototype`, do not reach the
  conversion, other than the iterator `transfer` is read through
  (`pollution.js`).

## Transfer semantics

These come from the serializer (`cloning.js`, `transfer-conversion.js`):

- Only ArrayBuffers transfer. Any other object, shared memory included,
  throws a `DataCloneError`, `Object is not transferable.`
- A view transfers its buffer, where the spec says DataCloneError.
- Duplicates and already-detached buffers are accepted, where the spec says
  DataCloneError.
- Buffers are detached only after the value is written. A buffer that a getter
  detaches while the value is being written, by transferring it, is cloned as
  an empty buffer, where the spec says DataCloneError; a view of it written
  before the getter ran fails to deserialize.

## Running

```
bazel test //src/tests/structured-clone/...
```

Target: `structured-clone@`, with `@all-compat-flags` and `@all-autogates`
variants.
