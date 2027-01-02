# JSG (JavaScript Glue) Rust Bindings

Rust bindings for the JSG (JavaScript Glue) layer, enabling Rust code to integrate with workerd's JavaScript runtime.

## Topic files

| File | Sections |
| --- | --- |
| [`safety.md`](safety.md) | The five safety rules |
| [`resources.md`](resources.md) | Resources: lifecycle, reaching the resource from a callback, cells, GC behavior, dropping references, external memory, creating resources from C++, startup snapshots, constructors, properties, wildcard properties, explicit resource management, callable and iterable resources, static constants, nested types |
| [`handles.md`](handles.md) | V8 handle types: `Lock<'s>` and handle scopes, `Local`, `Global`, `TracedGlobal`, functions from Rust closures, conventions of the `v8` module, async context |
| [`conversions.md`](conversions.md) | Type conversions, rest parameters, arrays, typed arrays and `ArrayBuffer`s, union types |
| [`crate-map.md`](crate-map.md) | Where each topic lives in this crate, and the helpers that already exist |
| [`cpp-to-rust.md`](cpp-to-rust.md) | C++ JSG to Rust JSG: resource types and members, value types, GC and memory, lock, errors and exceptions, serialization and async context, `IoContext` |

## Safety rules

Every change to Rust JSG, and to the C++ shims under it, must follow the five rules in
[`safety.md`](safety.md), which gives the reasons, the bad and fixed examples, and the tests that
check each rule:

1. [Don't enter V8 while an exception or a termination is pending](safety.md#1-dont-enter-v8-while-an-exception-or-a-termination-is-pending)
2. [Keep traced state with its one GC owner](safety.md#2-keep-traced-state-with-its-one-gc-owner)
3. [Don't build on C++ JSG](safety.md#3-dont-build-on-c-jsg)
4. [Handles and locks stay in their scope](safety.md#4-handles-and-locks-stay-in-their-scope)
5. [State guarded by the isolate lock is `Send`](safety.md#5-state-guarded-by-the-isolate-lock-is-send)

## RTTI and TypeScript declarations

`TypeInfo::describe()` describes a binding's JavaScript representation without
constructing a resource or acquiring a V8 lock. `#[jsg_struct]`, `#[jsg_resource]`,
and `#[jsg_oneof]` generate implementations that compose the descriptions of
their fields, signatures, and variants. Rust resolves aliases and imported types
through trait dispatch. Custom conversion types implement `TypeInfo` explicitly.

- One `jsg::rtti::Context` collects all modules in an export, interning shared and
  recursive definitions before visiting their members.
- Rust's fully qualified type identity is separate from the declaration name,
  which honors `name = "..."`. Explicit names must be unique among emitted Rust
  and C++ declarations; inactive compatibility variants may reuse a name.
- `Option<T>` describes `T | undefined` and `Nullable<T>` describes `T | null`,
  so a `Nullable<T>` parameter is required, as at runtime. `LenientOption<T>` describes
  `T | undefined`, as `Option<T>` does. `NullOrUndefined<T>` and `Option<Nullable<T>>`
  describe an optional `T | null | undefined`.
- `Dict<V>` describes `Record<string, V>`, as C++ describes `jsg::Dict`.
- Vectors and slices describe JavaScript arrays, numbers included; a typed array
  is described by its `v8` handle type, such as `v8::Local<v8::Uint8Array>`.
- Integers of up to 32 bits describe `number`; `i64` and `u64` describe
  `number | bigint`, as C++ RTTI describes `int64_t`.
- `v8::Promise` describes `Promise<any>`, `v8::VoidPromise` describes
  `Promise<void>` and `jsg::Promise<T>` describes `Promise<T>`; as in C++, a
  promise parameter also accepts a value that is not a promise.
- A `jsg_cpp::Ref<T>` refers to the C++ class's own description by the name
  `CppResource::FULLY_QUALIFIED_NAME`, so the class must be in a C++ type
  group of the export.
- Fallible returns describe their success type. Injected `this` and `Lock`
  parameters and inspect-only properties are omitted.
- A nested type is described with its whole structure, as in C++, so it is
  declared as a class even when nesting is the only way to reach it.
- Parameter names use camelCase, omit unused-parameter underscores, and escape
  TypeScript reserved words. Bindings with colliding normalized parameter names
  are rejected. Members are described in registration order, as in C++.

Both C++ and Rust emit `src/workerd/jsg/rtti.capnp` for the `types/` generator.
Resources are described with the members they register under the context's
compatibility flags; in `workerd:rtti`, these are the flags `jsg::rtti::Builder`
gives C++ resources.

Register modules with a callback receiving `&mut Lock<'s>` and returning
`jsg::Result<Rc<Exports>>`, for example `jsg::modules::add_builtin(registry,
"node-internal:dns", |lock| Ok(DnsUtil::new(lock)), ModuleType::Internal)`. The return
type determines both runtime wrapping and RTTI. `workerd:rtti` collects each module's
export type and reachable definitions without invoking the callback, using the same
context for every module. Registration-time compatibility gates also govern RTTI
discovery.

A type that no module exports, such as the type of an argument the runtime passes to a
handler, is registered with `jsg::modules::add_type::<T>(registry)`, which only the RTTI
encoder acts on. `T` must be a resource, and is declared in ambient TypeScript only if it is a
TypeScript root (`ts_root`): a type that a root reaches is described without registration.

Definitions are emitted into ambient TypeScript only when reachable from a
TypeScript root. Use `#[jsg_resource(ts_root)]` or `#[jsg_struct(ts_root)]` on a
struct to mark such a root, analogous to C++ `JSG_TS_ROOT`. Internal module
registration alone does not make a type an ambient declaration.

`ts_override = "..."` and `ts_define = "..."` on the same structs customize the generated
declaration and add declarations next to it, analogous to C++ `JSG_TS_OVERRIDE` and
`JSG_TS_DEFINE`. A resource's `Resource::members` can choose them by compatibility flag with
`MemberRegistry::ts_override` and `ts_define`. There is no counterpart to
`JSG_STRUCT_TS_OVERRIDE_DYNAMIC` for `#[jsg_struct]`.

## Core Types

### `Lock`

Provides access to V8 operations within an isolate lock. Passed to resource methods and callbacks.

### `Rc<R>`

Strong reference to a Rust resource managed by GC. Cloning and dropping a `Rc` tracks strong references for the garbage collector. `Rc::new` takes a `Lock`: the resource belongs to that lock's isolate, and wrapping it in another panics. Every other operation that reaches the resource or its counts takes a `Lock` of that isolate too, and panics for another's: `get(lock)` borrows the resource for no longer than the lock's scope, and `clone(lock)` and `downgrade(lock)` change the counts; so `Rc` implements neither `Deref` nor `Clone`. Dropping needs no lock, and neither do equality, ordering, hashing and `Debug`, which use only the address or the type. See [Safety rules](safety.md), rule 5, and [Dropping references](resources.md#dropping-references) for drops without the isolate lock.

### `Weak<R>`

Weak reference that doesn't prevent GC collection. Use `upgrade(lock)` to get a `Rc<R>` if the resource is still alive. Like an `Rc`, it takes a `Lock` for everything but dropping, and is dropped like one.

### `Realm`

Per-isolate state for Rust resources exposed to JavaScript. Stores cached function templates.

### `Nullable<T>` and `NullOrUndefined<T>`

Use `Nullable<T>` for `T | null`: it coerces `undefined` to `null` on input and
method arguments remain required. Use `NullOrUndefined<T>` for `T | null | undefined`
with distinct `Some(T)`, `Null`, and `Undefined` states and optional method arguments.
Prefer it to `Option<Nullable<T>>`. Both wrappers trace their contained value.

| Rust type | Nullish input conversion | Omitted method argument |
|---|---|---|
| `Option<T>` | `undefined` → `None`; `null` is converted by `T` | `None` |
| `Nullable<T>` | `null` or `undefined` → `Null` | `TypeError` |
| `NullOrUndefined<T>` | `null` → `Null`; `undefined` → `Undefined` | `Undefined` |

As for C++ `kj::Maybe<T>`, a value that `T` does not take, such as a number for a
`Nullable<NonCoercible<String>>` or a plain object for a `Nullable<jsg::Rc<R>>`, is `Null`
for a worker without the `dont_substitute_null_on_type_error` compatibility flag (dated
before 2022-06-01), and a `TypeError` with it. Only the top-level type counts: a
`Nullable<Vec<T>>` whose element `T` does not take is an error either way.

`NullOrUndefined::default()` is `Undefined`, without requiring `T: Default`.
`as_ref()`, `as_mut()`, and `map()` preserve `Null` and `Undefined`.
Conversions to and from `Option<Nullable<T>>` preserve all three states;
`Nullable<T>` also converts into `NullOrUndefined<T>`.

In a `#[jsg_struct]`, a missing `NullOrUndefined<T>` field reads as `Undefined`.
When converting back to JavaScript, `Null` produces a `null` property; `Undefined`
is omitted without `fast_jsg_struct`, or becomes an own `undefined` property with
that flag, just as `None` does for an `Option<T>` field.

`LenientOption<T>` is C++ `jsg::LenientOptional<T>`: an optional `T` for which a top-level
type mismatch is absent rather than an error, while `null` goes through `T`. See its rustdoc
in `lenient.rs`.

### `Function<S>`

C++ `jsg::Function<Ret(Args...)>`: a JavaScript function whose signature `S` is a function
pointer type, such as `fn(f64, String) -> TracedPromise<()>`. `call()` converts the arguments
and the result as C++ does, and passes the function's receiver as `this`: the object it was
read from, for a `#[jsg_struct]` field or a `Dict` value, and otherwise the global object.
`call_with_receiver()` passes another. It is traced, so a resource can keep one in a field.
`function.rs` lists the types a signature can name.

## Typed promises

`jsg::Promise<'s, T>` is the counterpart of C++ JSG's `jsg::Promise<T>`: a promise that carries
a Rust `T`, which need not have a JavaScript form. The JavaScript promise under it is settled
with an opaque wrapper of the value, which JavaScript never sees. As C++ `wrapOpaque()` does,
the wrapper of a value with no GC references (one whose `Traced::holds_gc_references()` is
false, as for the built-in and derived `jsg::HoldsNoGcReferences` types) is created with no
strong reference. The value is converted only where the promise crosses into or out of
JavaScript, where C++ JSG converts it:

- Returned to JavaScript (`ToJS`), it becomes the promise of a reaction that converts the value,
  as C++ `PromiseWrapper::wrap()` does: it settles one microtask after the typed promise, and is
  marked as handled if the typed promise was (`mark_as_handled`).
- Taken from JavaScript (`FromJS`, as a method parameter), a promise gets one reaction that
  converts its value, as C++ `thenUnwrap()` does. A value of the wrong type rejects it with
  C++ JSG's `TypeError` ("Incorrect type for Promise: the Promise did not resolve to 'T'.");
  a conversion that fails, such as of a non-integer to a `u32`, rejects it with its own error.
  A value that is not a promise is converted at once; a thenable is followed first if
  `unwrap_custom_thenables` is on.

`T` is any `Traced` type, including ones that hold `jsg::Rc`s and `TracedGlobal`s: a reaction gets
the value detached from the wrapper ([Safety rules](safety.md), rule 2). `Promise<()>` is
`jsg::Promise<void>`: it is settled with `undefined`, and as an argument it accepts any value.
`Promise<v8::Value>` is `jsg::Promise<jsg::Value>`: it carries the JavaScript value itself, and its
reactions take a `Local<v8::Value>`. A marker such as `v8::Uint8Array` names a kind of handle, not a
value, so there is no `Promise<v8::Uint8Array>`; use `Promise<v8::Value>`. The untyped
`Local<v8::Promise>` stays the counterpart of `JsPromise`.

As in C++, a typed promise is used once: `then`, `catch` and `then_or_catch` consume it, so only
one reaction ever takes the value, and moves it out of its wrapper. `when_resolved` gives a
`Promise<()>` without consuming it. The callbacks follow the rules of `Local<v8::Promise>::then`:
they capture nothing, and their state is the reaction's `data`. Their return type is the
projection `U::Value<'a>`, so the `U` of the promise they return is inferred from where that
promise goes, such as a method's return type, or from an annotation
(`let p: jsg::Promise<String> = ...`, or `then::<_, String, _>(...)`):

```rust
#[jsg_method]
fn describe<'s>(
    &self,
    lock: &mut jsg::Lock<'s>,
    input: jsg::Promise<'s, u32>,
) -> Result<jsg::Promise<'s, String>, jsg::Error> {
    let doubled: jsg::Promise<'s, u32> = input.then(lock, (), |_lock, (), n| Ok(n * 2))?;
    doubled.then(lock, (), |_lock, (), n| Ok(format!("twice that is {n}")))
}
```

A callback that returns a promise, for the returned promise to follow, goes to `then_promise`,
`catch_promise` or `then_or_catch_promise`, which C++ JSG's `then()` and `catch_()` cover by
chaining a continuation that returns a `jsg::Promise<U>`.

`Promise::new_with_resolver` gives a promise and its `PromiseResolver<'s, T>`. To keep either
beyond the current scope, as in a resource field, make it a `TracedPromise<T>` or a
`TracedPromiseResolver<T>` with `into_traced`; the garbage collector traces both. A method that
returns a promise reports its errors by rejecting it rather than by throwing: `Lock::eval_now`
runs a closure that returns a promise and turns what it fails with into a rejected promise, as
C++ JSG's `Lock::evalNow()` does; a closure that has a plain value returns
`Promise::resolved(lock, value)`.

The promise that an instance `#[jsg_method]` or property returns keeps the resource alive until
it settles, as C++ JSG's do: the method passes its receiver to `ToJS::to_js_with_creator`, and the
promise's conversion reaction holds it, as `PromiseWrapper::wrap()` makes `creator` the data of
its reaction. Containers, `#[jsg_struct]` fields and `#[jsg_oneof]` variants pass the creator on,
so a promise inside them keeps it too.

A value that JavaScript settled a typed promise with, which can only happen through a
`Promise.prototype.then` it replaced (V8 calls it when `resolve_with_promise` resolves one promise
with another, as C++ JSG's `Resolver::resolve()` does), rejects the reaction with an internal
error, as C++ JSG fails with a `KJ_ASSERT`.

## Errors from JavaScript

When a function that `Local<Function>::call` calls throws, the exception stays pending in V8, as with C++ JSG's `JsExceptionThrown`, and `call` returns an error for which `Error::is_pending()` is true. The same goes for these other operations that run JavaScript: converting a value to a string or a number (its `toString`, `valueOf` or `Symbol.toPrimitive`, or a Proxy trap), including with `Utf8Value::new`; `Object::get` and `Object::has` (a getter or Proxy trap), `Object::set` (a setter, also one on the prototype chain, or a Proxy trap) and `Array::set` (a setter, also one on the prototype chain), `Array::get` and so converting to a `Vec` (an element's getter, also one on the prototype chain for a hole), `ser::serialize` (a getter or Proxy trap, or a `DataCloneError`), and `json::parse` and `json::stringify` (a `SyntaxError`; a getter, `toJSON()` or Proxy trap). Building the array when converting a `Vec` to JavaScript runs no JavaScript: like C++ JSG, it defines the elements as data properties (`Array::with_elements`), so no setter on `Array.prototype` runs. Nor does converting a `jsg::Dict` to JavaScript, which defines its entries as data properties. A `#[jsg_struct]` follows C++ JSG's `fast_jsg_struct` flag: with it, the object is created from a `v8::DictionaryTemplate` cached for the struct type, as C++ JSG creates it, so the fields are data properties, an absent optional field is `undefined`, and no JavaScript runs; without it, they are set one by one with `Object::set`, an absent optional field is omitted, so a setter on `Object.prototype` runs, and what it throws is passed on. `Error`'s own `FromJS`, which reads `name` and `message`, passes such an error on too. `Lock::throw_exception` throws nothing for that error, so a callback that returns it propagates the original exception to its JavaScript caller. V8 keeps reporting the exception where it was thrown, and DevTools' "pause on uncaught exceptions" still sees whether JavaScript further up catches it. A termination is handled the same way.

A `#[jsg_method]`, property getter or wildcard property that returns `()`, `bool` or one of the numeric types a Fast API callback returns, directly or as the `Ok` type of a `Result`, sets its result directly in V8: a `bool` with `set_return_boolean`, a number with `set_return_number`, and `()` leaves V8's default `undefined`. Any other return value converts with `ToJS::to_js_with_creator`. Instance members pass the resource's wrapper as the creator, and static members pass `None`. As in C++ JSG's `wrap()`, a `jsg::Promise` keeps its creator resource alive until it settles. Containers pass the creator on; a `ToJS` impl that holds such values should forward it too.

Converting a value to JavaScript can fail too, as C++ JSG's `wrap()` can throw, so `ToJS::to_js` returns a `Result`: creating a `Date` or a resource's wrapper fails, leaving the exception pending, when V8 throws or an exception or a termination is already pending, and a container passes on the error from converting an element, whichever kind it is. A `&str` or `String` longer than `v8::String::MAX_LENGTH` fails with a `RangeError` ("Invalid string length", as V8 reports it), which is not pending; every other conversion of a single value in this crate fails only with a pending error. A `#[jsg_method]`, property getter or wildcard property throws an error from converting its return value as it throws one the method returns, with `Lock::throw_exception`: for a pending error the original exception, or the termination, keeps propagating, and any other error is thrown as a new JavaScript error of its type. The method has already run by then; only its return value is lost.

Code that gets a pending error must not call into JavaScript, and should return the error. Converting it to another error and throwing that replaces the exception, as when C++ code throws while a `JsExceptionThrown` unwinds; nothing ever replaces a termination. While an exception or a termination is pending, none of these operations runs: each fails with a pending error without entering V8, which would clear the exception or run JavaScript with it pending, even for a value that would convert without running JavaScript ([Safety rules](safety.md), rule 1). A pending error is only meaningful while its exception is pending: one kept past that, such as a clone stored after `try_catch` caught the exception, is thrown as an internal error when V8 has no exception pending.

To handle an exception instead, run the code in `Lock::try_catch`, which catches as C++ `jsg::Lock::tryCatch()` does: the exception, or an error the closure returns, as a value; a termination keeps propagating.

```rust
match lock.try_catch(|lock| {
    let result = callback.call(lock, None, &[])?;
    f64::from_js(lock, result)
})? {
    Ok(result) => { /* ... */ }
    Err(exception) => { /* handle what the callback threw */ }
}
```

## Errors thrown from Rust

An `Error`'s `name` is an `ErrorName`: a JavaScript error class (`TypeError`, `RangeError`,
`ReferenceError`, `SyntaxError`, `Error`), or a `DOMException` with any name, as C++
`JSG_REQUIRE(..., DOMAbortError, ...)` throws. The two are separate because `SyntaxError` is both.
The `ExceptionType`s named after a DOMException (`OperationError`, `DataCloneError`, `AbortError`
and the rest, for which `ExceptionType::is_dom_exception()` is true) are shorthands for that
`DOMException`, as in `jsg_require!(..., AbortError, ...)`; `Error::new_dom_exception` takes any
name, including `SyntaxError` and names that are no `ExceptionType`, such as `QuotaExceededError`. A
C++ error that reaches Rust as a `kj::Exception` keeps its DOMException name, whatever it is, and
`FromJS` for `Error` reads a `DOMException` as one, with the name and message it was created with,
and any other JavaScript error as its class, even one whose `name` is a DOMException name. An
`ErrorName` compares equal to the `ExceptionType` that is thrown the same way, so `err.name ==
ExceptionType::TypeError` works. `Lock::dom_exception` creates a `DOMException` with any name, as
C++ `jsg::Lock::domException()` does. Both create it through `jsg::newDOMException()` ([Safety
rules](safety.md), rule 3), which needs the current context: while an exception or a termination is
pending, or if creating it throws, `Lock::dom_exception` and `Lock::exception` fail with a pending
error, and `Lock::throw_exception` throws nothing, so the pending exception propagates. A fast
callback never throws a `DOMException`, since only a method that returns no `Result` has one.

## Serialization

`jsg::ser::serialize` and `jsg::ser::deserialize` convert a value to and from bytes in the format
of C++ JSG's `jsg::Serializer` and `jsg::Deserializer`, with their default options: the bytes are
the same, and each reads what the other writes, so the two can share stored data. Native errors
are written as host objects when the `enhanced_error_serialization` flag is on, workerd API
objects such as `Blob` and `Headers` through their C++ serializers, and a `DOMException` or a
`QuotaExceededError` as C++ JSG writes it, with its other own properties if the
`enhanced_error_serialization` flag is on. Rust resources are written if their type is
serializable (below), and otherwise throw the `DataCloneError` that a C++ type that isn't
serializable throws. Instances of the runtime's classes implemented in JavaScript
are written through the per-isolate bootstrap's protocol for them, as C++ JSG writes them: the
data that the class's `clone` function returns follows the value. Reading one makes the copy from the
class's prototype, which it finds among the bootstrap's loaded modules, and passes it the data
with the class's `deserialize` function once the whole value is read. That function, and the work
that a workerd API object's deserializer or a Rust resource's reader (below) leaves until then, are
the only JavaScript deserialization runs, and where C++ code has disallowed JavaScript execution, reading such an
instance or API object throws `DataCloneError`. A reader that tries to run JavaScript while the
value is read fails the read with `DataCloneError`, as in C++ JSG. A `SharedArrayBuffer` is written as a reference to a
buffer that is not part of the bytes, which neither `ser::deserialize` nor a `jsg::Deserializer`
given only the bytes can resolve, so data containing one can't be read back.

Two options of C++ JSG's are supported as well. `jsg::ser::serialize_with_options` takes
`SerializeOptions::version`, the version of V8's format to write rather than the latest, as
`jsg::Serializer::Options::version` does; a version V8 can't write throws `DataCloneError`.
`jsg::ser::deserialize_with` takes `DeserializeOptions::preserve_stack_in_errors`, as
`jsg::Deserializer::Options::preserveStackInErrors` does. Transfer lists, externals and the other
options are not supported. The C++ side is `src/rust/jsg/ser.c++`.

### Serializable resources

A resource type implements `jsg::ser::Serializable` to be serializable, as a C++ type declares
`JSG_SERIALIZABLE`: `const TAG: u32` and `serialize`, which writes the resource to a
`jsg::ser::Serializer` (`write_u32`, `write_u64`, `write_raw_bytes`, `write_length_delimited`,
and `write_value` for a JavaScript value nested in it). `#[jsg_resource]` finds the
implementation, so every serializer writes such a resource: C++ JSG's `jsg::Serializer`, through
`jsg::Wrappable::serializeForeign()`, and `jsg::ser::serialize`. So `structuredClone()`, Durable
Object storage and RPC take it as they take a serializable C++ type, except that V8 refuses a
callable resource as a function before it asks a serializer, as it does a callable C++ type, unless
an `ExternalHandler` that takes functions is set, as RPC's is. Writing the resource writes its tag
first.

A type that also implements `jsg::ser::Deserializable` (`deserialize`, and `OLD_TAGS`, the tags of
older formats it still reads) is read back once `jsg::ser::register_deserializable::<T>()` has
registered it. The registration is per process, made at startup before the first isolate, since
a value can reach a Worker that never made the resource; a tag registered for two types panics,
as a duplicate tag is fatal in C++ JSG. Creating the first Realm freezes the table, so that
readers are looked up without a lock; registering a type after that panics, unless it is
registered already. Each Realm installs the `IsolateBase::DeserializeHook` through which C++
JSG's `Deserializer::readApiObject()` finds the registered readers, before the C++ types', and
creating one panics if a C++ type reads a registered tag. A type ported to Rust behind an
autogate registers its reader with `register_deserializable_replacing_cpp::<T>()` instead, only
while the gate is on, to read its tags in place of the C++ type. A tag that C++ JSG reads
itself, such as a native error's, fails to compile. A type that implements only `Serializable` is
written but not read, as `JSG_ONEWAY_SERIALIZABLE`: another type registered for its tag reads it.

`deserialize` runs while V8 reads the value, with JavaScript disallowed, as a C++ type's does: it
reads with `jsg::ser::Deserializer` (the reads above, `read_value`, `version`) and creates its
resource, and puts work that can run JavaScript in a callback that it gives
`Deserializer::after_read`, which runs once the whole value is read. The tags share one space with
the C++ types' (`rpc::SerializationTag` in `worker-interface.capnp`), and a tag's format never
changes once data has been written with it. Externals (the RPC and capability-table handlers)
are not supported yet.

## JSON

`jsg::json::parse` and `jsg::json::stringify` are C++ JSG's `jsg::Lock::parseJson()` and
`serializeJson()`: `JSON.parse()` without a reviver and `JSON.stringify()` without a replacer,
through V8 directly, so a script that replaces the `JSON` global doesn't affect them.
`jsg::json::stringify_with_gap` indents the result, as `JSON.stringify()`'s third argument does.

```rust
let value = jsg::json::parse(lock, r#"{"a": [1, 2]}"#)?;
assert_eq!(jsg::json::stringify(lock, value)?, r#"{"a":[1,2]}"#);
```

Invalid JSON leaves a `SyntaxError` pending. What stringifying runs (getters, `toJSON()`, Proxy
traps) can throw, as can a cycle or a `BigInt`. Both return a pending error then (see
[Errors from JavaScript](#errors-from-javascript)). A `text` or `gap` longer than
`v8::String::MAX_LENGTH` bytes fails with `Error::invalid_string_length()`, as converting a
`&str` to JavaScript does. A value that JSON can't represent, which
`JSON.stringify()` returns `undefined` for (such as `undefined`, a function or a symbol), gives
the string `"undefined"`, as in C++ JSG.

## Compiling JavaScript and WebAssembly

`v8::Script::compile(lock, source, resource_name)` compiles a classic script bound to the current
context, as C++ JSG's `NonModuleScript::compile()` does, and `run` runs it and returns its
completion value. `v8::Function::compile(lock, source, resource_name, params)` compiles `source`
as the body of a function with parameters named `params` (`v8::ScriptCompiler::CompileFunction()`);
`set_name` sets its `name`. `v8::WasmModuleObject::compile(lock, bytes, options)` compiles a
WebAssembly binary into a `WebAssembly.Module`. Its `WasmCompileOptions` are V8's
`CompileOptions`: the builtins the module imports at compile time (`WasmBuiltins::JS_STRING`), the
module that imported string constants come from, and a source URL for stack traces. C++ JSG's
`compileWasmModule()` sets them from the `wasm_esm_integration_builtins` and
`wasm_source_url_support` compatibility flags, so a caller that loads a Worker's modules must set
them as it does; `WasmCompileOptions::default()` sets none, as C++ `UnsafeEval::newWasmModule()`
does. None of them uses a code cache.

```rust
let source = v8::String::new_from_utf8(lock, b"1 + 1").unwrap();
let name = v8::String::new_from_utf8(lock, b"two.js").unwrap();
let result = v8::Script::compile(lock, source, name)?.run(lock)?;
```

Code that does not compile leaves a `SyntaxError` (a `CompileError` for WebAssembly) pending, and
what a script throws stays pending; both return a pending error (see
[Errors from JavaScript](#errors-from-javascript)). While an exception or a termination is
already pending, they compile and run nothing and return a pending error.

These compile whatever the isolate's eval setting: unlike `eval()`, `new Function()` and
`WebAssembly.compile()` called from JavaScript, they don't check it. `Lock::is_eval_allowed()`
and `Lock::set_allow_eval()` read and change that setting, as C++ `jsg::Lock::isEvalAllowed()`
and `setAllowEval()` do. `Value::is_async_function()` tells an async function apart, and
`Lock::is_starting_from_snapshot()` is true in an isolate started from a startup snapshot.

## Feature Flags (Compatibility Flags)

`Lock::feature_flags()` provides Rust-native access to the worker's compatibility flags, backed by the Cap'n Proto Rust crate (`capnp`). The flags are deserialized from the `CompatibilityFlags` schema in `src/workerd/io/compatibility-date.capnp`.

### Reading flags

```rust
if lock.feature_flags().get_node_js_compat() {
    // Node.js compatibility behavior
}
```

`feature_flags()` returns a capnp-generated `compatibility_flags::Reader` with a getter for each boolean flag (e.g., `get_node_js_compat()`, `get_url_standard()`, `get_fetch_refuses_unknown_protocols()`).

### Testing with flags

`jsg_test::Harness::new()` starts with every compatibility flag false. Use `Harness::with_flags()`
to set individual flags before creating resource templates:

```rust
let harness = jsg_test::Harness::with_flags(|mut flags| {
    flags.set_node_js_compat(true);
    flags.set_set_to_string_tag(true);
});
harness.run_in_context(|lock, _ctx| {
    assert!(lock.feature_flags().get_node_js_compat());
    Ok(())
});
```

Autogates (`src/workerd/util/autogate.h`) are process-wide, not per harness.
`jsg_test::set_autogates(&["test-workerd"])` configures exactly the named gates (kebab-case,
without the `workerd-autogate-` prefix) for as long as the returned guard lives, and an empty slice
disables them all, whatever `WORKERD_ALL_AUTOGATES` says. Dropping the guard deinitializes the
configuration, so the gates follow `WORKERD_ALL_AUTOGATES` again. The tests run serially, so a test
holds the guard for its duration; the guards do not nest.

Use `Harness::with_fast_api_and_flags()` to combine compatibility flags with V8 Fast API callbacks.

The harness sets raw flag values; it does not apply a compatibility date or resolve flag
implications. It uses the same `configureJsgIsolate()` helper as workers to apply isolate-level
JSG settings, including template behavior, Node.js compatibility, and module settings.
It does not reproduce worker-specific initialization such as logging, inspectors, or limits.

### How it works

1. During worker initialization, C++ canonicalizes the worker's `CompatibilityFlags` via `capnp::canonicalize()` and passes the bytes to `realm_create()`, which parses them once and stores the result in the per-context `Realm`.
2. `lock.feature_flags()` reads the cached `FeatureFlags` and returns its capnp reader. No copies or re-parsing on access.

### Compatibility-dependent API surfaces

`#[jsg_resource(custom_members)]` generates member factories while leaving
`Resource::members(registry, flags)` to the resource author. Use ordinary Rust conditionals to select
members and choose property placement when the template is built. RTTI export runs the same function
with the export's flags, so TypeScript declarations follow the same choices. See [custom member registration](../jsg-macros/README.md#custom-member-registration)
for the factory naming conventions and a complete example.

### Key types and files

| Item | Location |
|------|----------|
| `FeatureFlags` struct | `src/rust/jsg/feature_flags.rs` |
| `Lock::feature_flags()` | `src/rust/jsg/lib.rs` |
| `realm_create()` FFI | `src/rust/jsg/lib.rs` (CXX bridge) |
| C++ call site | `src/workerd/io/worker.c++` (`initIsolate`) |
| Cap'n Proto schema | `src/workerd/io/compatibility-date.capnp` |
| Generated Rust bindings | `compatibility_date_capnp` crate, Bazel target `//src/workerd/io:compatibility-date_capnp_rust` |

## Fast API

`#[jsg_method]` adds a V8 Fast API callback for the types in `fast_api.rs`; it must not call into V8.
An integer argument reaches the callback as a `double` and converts with the slow path's checks
and truncation; an integer of up to 32 bits returns as an `int32_t` or a `uint32_t`, while a
method that returns an `i64` or a `u64` has no fast callback.

## FFI Functions with Raw Pointers

Functions exposed to C++ via FFI that receive raw pointers must be marked `unsafe fn`:

```rust
pub unsafe fn realm_create(isolate: *mut v8::ffi::Isolate, feature_flags_data: &[u8]) -> Box<Realm> {
    // ...
}
```
