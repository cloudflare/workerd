# JSG Binding Layer Reference

Terse reference for the JSG (JavaScript Glue) C++/V8 binding layer. For narrative tutorial,
see [docs/jsg.md](../../../docs/jsg.md).

For file map and coding invariants, see [AGENTS.md](AGENTS.md).

## Primitive Type Mapping

| C++ Type         | v8 Type         | JavaScript Type | Notes                                      |
| ---------------- | --------------- | --------------- | ------------------------------------------ |
| `bool`           | `v8::Boolean`   | `boolean`       |                                            |
| `double`         | `v8::Number`    | `number`        |                                            |
| `int`            | `v8::Integer`   | `number`        |                                            |
| `int8_t`         | `v8::Integer`   | `number`        |                                            |
| `int16_t`        | `v8::Integer`   | `number`        |                                            |
| `int32_t`        | `v8::Int32`     | `number`        |                                            |
| `int64_t`        | `v8::BigInt`    | `bigint`        |                                            |
| `uint`           | `v8::Integer`   | `number`        |                                            |
| `uint8_t`        | `v8::Integer`   | `number`        |                                            |
| `uint16_t`       | `v8::Integer`   | `number`        |                                            |
| `uint32_t`       | `v8::Uint32`    | `number`        |                                            |
| `uint64_t`       | `v8::BigInt`    | `bigint`        |                                            |
| `kj::String`     | `v8::String`    | `string`        | Owned; JS `string` never → `kj::StringPtr` |
| `kj::StringPtr`  | `v8::String`    | `string`        | View; C++→JS only                          |
| `jsg::USVString` | `v8::String`    | `string`        | USV-encoded variant                        |
| `kj::Date`       | `v8::Date`      | `Date`          |                                            |
| `nullptr`        | `v8::Null`      | `null`          | Via `kj::Maybe<T>`                         |
| `nullptr`        | `v8::Undefined` | `undefined`     | Via `jsg::Optional<T>`                     |

An integer of up to 32 bits is unwrapped with `ToNumber`, truncation toward zero and a range
check (`value.h`), in the order of Web IDL's `[EnforceRange]` and V8's `kEnforceRangeBit` fast API
arguments, so a fraction just past a range limit (`2 ** 31 - 0.5` as `int`, `-0.5` as an unsigned
type) converts. NaN and the infinities are a `TypeError` for every type except `int`, which reads
them as 0, and so is a value out of the type's range. `int64_t` and `uint64_t` take a `BigInt`
that fits, or any other value converted to a number that is finite and in range.

## Nullable/Optional Semantics

| Type                      | JS `undefined` → C++ | JS `null` → C++ | C++ empty → JS |
| ------------------------- | -------------------- | --------------- | -------------- |
| `kj::Maybe<T>`            | `kj::none`           | `kj::none`      | `null`         |
| `jsg::Optional<T>`        | `kj::none`           | **throws**      | `undefined`    |
| `jsg::LenientOptional<T>` | `kj::none`           | `kj::none`      | `undefined`    |

## Composite Type Mapping

| C++ Type                      | JS Type                     | Notes                                                       |
| ----------------------------- | --------------------------- | ----------------------------------------------------------- |
| `kj::Array<T>`                | `Array`                     | Input must be JS array                                      |
| `kj::ArrayPtr<T>`             | `Array`                     | View                                                        |
| `kj::Array<kj::byte>`         | `ArrayBuffer`/`TypedArray`  | Shared backing store, no copy                               |
| `kj::HashSet<T>`              | `Set`                       | No custom struct keys                                       |
| `jsg::Sequence<T>`            | `Symbol.iterator` → `Array` | Accepts any iterable; outputs array                         |
| `jsg::Generator<T>`           | `Symbol.iterator`           | Synchronous per-item iteration                              |
| `jsg::AsyncGenerator<T>`      | `Symbol.asyncIterator`      | Async per-item iteration                                    |
| `jsg::Dict<T>`                | `Object`                    | Record type; string keys, uniform value type                |
| `kj::OneOf<T...>`             | Union                       | Web IDL validated at compile time                           |
| `jsg::Function<Ret(Args...)>` | `Function`                  | Bidirectional: JS↔C++ callable                              |
| `jsg::Promise<T>`             | `Promise`                   | Full `.then()`/`.catch_()` API                              |
| `jsg::V8Ref<T>`               | Any V8 type                 | Persistent strong reference                                 |
| `jsg::Value`                  | Any                         | Alias for `V8Ref<v8::Value>`                                |
| `jsg::Ref<T>`                 | Resource wrapper            | Strong ref to JSG Resource Type                             |
| `jsg::WeakRef<T>`             | —                           | Non-owning weak ref to JSG Resource Type                    |
| `jsg::WeakV8Ref<T>`           | Any V8 type                 | Non-owning weak ref to V8 value                             |
| `jsg::WeakJsRef<T>`           | Any JsValue type            | Non-owning weak ref to JsValue type                         |
| `jsg::HashableV8Ref<T>`       | Any V8 type                 | `V8Ref` + `hashCode()`                                      |
| `jsg::MemoizedIdentity<T>`    | Any                         | Preserves JS object identity across round-trips             |
| `jsg::Identified<T>`          | Any                         | Captures JS object identity + unwrapped value               |
| `jsg::NonCoercible<T>`        | Exact type                  | No automatic coercion; `T` = `kj::String`, `bool`, `double` |
| `jsg::Required<T>`            | Same as `T`                 | Web IDL required dictionary member; `undefined` → TypeError |
| `jsg::LenientOptional<T>`     | Optional                    | Silently ignores type errors → `undefined`                  |
| `SelfConvertible` types       | Custom                      | Types defining static `jsgWrap()`/`jsgTryUnwrap()`; no registration needed. Declare `using JsgRttiDelegate = ...` to describe the type to RTTI (TypeScript generation) as an existing type |

## JsValue Type Mapping

| JsValue Type        | V8 Equivalent         | Description                                                         |
| ------------------- | --------------------- | ------------------------------------------------------------------- |
| `JsValue`           | `v8::Value`           | Generic; holds any JS value                                         |
| `JsBoolean`         | `v8::Boolean`         | Boolean                                                             |
| `JsNumber`          | `v8::Number`          | Double-precision number                                             |
| `JsInt32`           | `v8::Int32`           | 32-bit signed integer                                               |
| `JsUint32`          | `v8::Uint32`          | 32-bit unsigned integer                                             |
| `JsBigInt`          | `v8::BigInt`          | Arbitrary precision integer                                         |
| `JsString`          | `v8::String`          | String                                                              |
| `JsSymbol`          | `v8::Symbol`          | Symbol                                                              |
| `JsObject`          | `v8::Object`          | Object                                                              |
| `JsArray`           | `v8::Array`           | Array                                                               |
| `JsMap`             | `v8::Map`             | Map collection                                                      |
| `JsSet`             | `v8::Set`             | Set collection                                                      |
| `JsFunction`        | `v8::Function`        | Function                                                            |
| `JsPromise`         | `v8::Promise`         | Promise (state inspection only; use `jsg::Promise<T>` for chaining) |
| `JsDate`            | `v8::Date`            | Date object                                                         |
| `JsRegExp`          | `v8::RegExp`          | Regular expression                                                  |
| `JsArrayBuffer`     | `v8::ArrayBuffer`     | ArrayBuffer                                                         |
| `JsArrayBufferView` | `v8::ArrayBufferView` | TypedArray or DataView                                              |
| `JsUint8Array`      | `v8::Uint8Array`      | Uint8Array                                                          |
| `JsProxy`           | `v8::Proxy`           | Proxy object                                                        |

Key rules: stack-only allocation (enforced in debug); implicit conversion to `v8::Local<T>`;
use `JsRef<T>` to persist beyond current scope.

## TypeHandler Acquisition

`jsg::TypeHandler<T>` converts between C++ values and V8 handles (`wrap`/`tryUnwrap`).
Two ways to obtain one:

| Mechanism                                    | Where it works                       | Types supported                                                            |
| -------------------------------------------- | ------------------------------------ | --------------------------------------------------------------------------- |
| Trailing `const TypeHandler<T>&` parameter   | JSG-called functions/methods only    | Any wrappable `T` (instantiated on demand)                                  |
| `js.tryGetTypeHandler<T>()`                  | Anywhere a `jsg::Lock` is available  | Resource types only, as `TypeHandler<jsg::Ref<T>>`; returns `kj::Maybe`     |

`Lock::tryGetTypeHandler` is backed by a per-isolate registry populated at isolate
construction (see `TypeWrapper::forEachTypeHandler`). It lets C++-initiated code wrap a
fresh resource object into its JavaScript wrapper (or unwrap one) without a JS→C++ call.
Value types (JSG_STRUCTs) are deliberately not registered — eager handler instantiation
requires both conversion directions to compile, and some structs are one-directional —
so they remain injection-only.

## JSG Macro Catalog

### Resource Type Declaration

| Macro                         | Description                                               |
| ----------------------------- | --------------------------------------------------------- |
| `JSG_RESOURCE_TYPE(T)`        | Required. Declares resource type with JS binding block    |
| `JSG_RESOURCE_TYPE(T, flags)` | With `CompatibilityFlags::Reader` for conditional members |

### Methods

| Macro                                        | Context  | Description                                           |
| -------------------------------------------- | -------- | ----------------------------------------------------- |
| `JSG_METHOD(name)`                           | Instance | Expose method on prototype; auto-marshals args/return |
| `JSG_METHOD_NAMED(jsName, cppMethod)`        | Instance | Different JS name (e.g., `delete` → `delete_`)        |
| `JSG_STATIC_METHOD(name)`                    | Class    | Expose static method on constructor                   |
| `JSG_STATIC_METHOD_NAMED(jsName, cppMethod)` | Class    | Different JS name for static                          |
| `JSG_CALLABLE(name)`                         | Instance | Make object callable as function                      |

### Properties

| Macro                                               | Scope     | Writable         | Overridable by subclass |
| --------------------------------------------------- | --------- | ---------------- | ----------------------- |
| `JSG_READONLY_PROTOTYPE_PROPERTY(name, getter)`     | Prototype | No               | Yes                     |
| `JSG_PROTOTYPE_PROPERTY(name, getter, setter)`      | Prototype | Yes              | Yes                     |
| `JSG_READONLY_INSTANCE_PROPERTY(name, getter)`      | Instance  | No               | No                      |
| `JSG_INSTANCE_PROPERTY(name, getter, setter)`       | Instance  | Yes              | No                      |
| `JSG_LAZY_READONLY_INSTANCE_PROPERTY(name, getter)` | Instance  | No               | No                      |
| `JSG_LAZY_INSTANCE_PROPERTY(name, getter)`          | Instance  | Yes (after eval) | No                      |
| `JSG_STATIC_CONSTANT(name)`                         | Class     | No               | N/A                     |
| `JSG_PRIVATE_SYMBOL(name)`                          | Instance  | Privileged only  | No                      |

`JSG_PRIVATE_SYMBOL(kName)` marks every instance with a V8-private property whose value is
`true`, using `v8::Private::ForApi(isolate, "kName")`. C++ reads it with
`JsObject::getPrivate(js, "kName")`; per-isolate bootstrap code reads
`object[nativeOps('util').getPrivateSymbol("kName")]`. The slot is not inherited, serialized, or
visible to JavaScript reflection, including `Object.getOwnPropertySymbols` and `Reflect.ownKeys`.
An ordinary JavaScript/API symbol with the same label cannot address it. The slot has no
`ReadOnly` or `DontDelete` attribute, which V8 deprecates for private template properties, so
code holding the private key can overwrite or delete it. Not represented in RTTI/generated
types. Keep the native private-property utilities inaccessible to user code.

### Type Relationships

| Macro                                | Description                                             |
| ------------------------------------ | ------------------------------------------------------- |
| `JSG_INHERIT(Base)`                  | Declare JS prototype inheritance                        |
| `JSG_INHERIT_INTRINSIC(v8Intrinsic)` | Inherit from V8 intrinsic (e.g., `v8::kErrorPrototype`) |
| `JSG_NESTED_TYPE(T)`                 | Expose nested type constructor (e.g., `Foo.Bar`)        |
| `JSG_NESTED_TYPE_NAMED(T, jsName)`   | Nested type with different JS name                      |

### Iterators

| Macro                                                        | Description                          |
| ------------------------------------------------------------ | ------------------------------------ |
| `JSG_ITERATOR(Name, method, ValueType, State, nextFn)`       | Define sync iterator type            |
| `JSG_ASYNC_ITERATOR(Name, method, ValueType, State, nextFn)` | Define async iterator type           |
| `JSG_ITERABLE(method)`                                       | Set `Symbol.iterator` to method      |
| `JSG_ASYNC_ITERABLE(method)`                                 | Set `Symbol.asyncIterator` to method |

### Structs

| Macro                             | Description                                           |
| --------------------------------- | ----------------------------------------------------- |
| `JSG_STRUCT(field1, field2, ...)` | Declare value-type mapping; only listed fields mapped |

### TypeScript Generation

| Macro                         | Context             | Description                         |
| ----------------------------- | ------------------- | ----------------------------------- |
| `JSG_TS_ROOT`                 | `JSG_RESOURCE_TYPE` | Mark as root for TS generation      |
| `JSG_TS_OVERRIDE(...)`        | `JSG_RESOURCE_TYPE` | Customize generated TS definition   |
| `JSG_TS_DEFINE(...)`          | `JSG_RESOURCE_TYPE` | Insert additional TS definitions    |
| `JSG_STRUCT_TS_ROOT`          | `struct`            | Struct variant of `JSG_TS_ROOT`     |
| `JSG_STRUCT_TS_OVERRIDE(...)` | `struct`            | Struct variant of `JSG_TS_OVERRIDE` |
| `JSG_STRUCT_TS_DEFINE(...)`   | `struct`            | Struct variant of `JSG_TS_DEFINE`   |

### Serialization

| Macro                               | Context                         | Description                                          |
| ----------------------------------- | ------------------------------- | ---------------------------------------------------- |
| `JSG_SERIALIZABLE(tag, ...oldTags)` | After `JSG_RESOURCE_TYPE` block | Enable structured clone; first tag = current version |
| `JSG_SERIALIZABLE_ONEWAY(tag)`      | After `JSG_RESOURCE_TYPE` block | Serialize only (deserialize via different type)      |

### Error Handling

| Macro                                      | Description                                   |
| ------------------------------------------ | --------------------------------------------- |
| `JSG_REQUIRE(cond, type, msg...)`          | Throw JS error if condition false             |
| `JSG_REQUIRE_NONNULL(maybe, type, msg...)` | Unwrap `kj::Maybe`; throw if none             |
| `JSG_FAIL_REQUIRE(type, msg...)`           | Unconditionally throw JS error                |
| `JSG_DTOR_REQUIRE(cond, type, msg...)`     | `JSG_REQUIRE` for destructors                 |
| `JSG_ASSERT(cond, type, msg...)`           | Like `KJ_ASSERT` but produces JSG-style error |

### Memory and Performance

| Macro                               | Description                                   |
| ----------------------------------- | --------------------------------------------- |
| `JSG_MEMORY_INFO(TypeName) { ... }` | Shorthand for heap snapshot tracking          |
| `JSG_ASSERT_FASTAPI(Class::method)` | Compile-time assert V8 Fast API compatibility |

## Property Type Decision Matrix

| Use case                                  | Macro                             | Why                                               |
| ----------------------------------------- | --------------------------------- | ------------------------------------------------- |
| Standard API property                     | `JSG_PROTOTYPE_PROPERTY`          | Overridable by subclasses; GC-friendly            |
| Read-only standard API                    | `JSG_READONLY_PROTOTYPE_PROPERTY` | Same benefits, no setter                          |
| Must shadow in subclass                   | `JSG_INSTANCE_PROPERTY`           | Own-property semantics prevent prototype override |
| New global without breaking existing code | `JSG_LAZY_INSTANCE_PROPERTY`      | Evaluated once; user can override value           |
| Constant on constructor                   | `JSG_STATIC_CONSTANT`             | Read-only class-level value                       |

**Default choice:** `JSG_PROTOTYPE_PROPERTY` (or readonly variant). Use instance properties
only with specific justification — they cost work at construction, and once a lazy one is
read, the wrapper can't be dropped in a minor GC.

## GC-Visitable Types

All types that must be visited in `visitForGc()` if held as Resource Type members:

| Type                        | Notes                            |
| --------------------------- | -------------------------------- |
| `jsg::Ref<T>`               | Strong ref to resource type      |
| `jsg::V8Ref<T>`             | Persistent ref to V8 value       |
| `jsg::Value`                | Alias for `V8Ref<v8::Value>`     |
| `jsg::HashableV8Ref<T>`     | Hashable variant of `V8Ref`      |
| `jsg::JsRef<T>`             | Persistent ref to JsValue type   |
| `jsg::Optional<T>`          | When `T` is GC-visitable         |
| `jsg::LenientOptional<T>`   | When `T` is GC-visitable         |
| `jsg::Function<Sig>`        | Wrapped JS/C++ function          |
| `jsg::Promise<T>`           | JS promise wrapper               |
| `jsg::Promise<T>::Resolver` | Promise resolver                 |
| `jsg::Sequence<T>`          | When `T` is GC-visitable (use `visitor.visitAll`) |
| `jsg::Generator<T>`         | Sync generator                   |
| `jsg::AsyncGenerator<T>`    | Async generator                  |
| `kj::Maybe<T>`              | When `T` is GC-visitable         |
| `jsg::TracedOwn<T>`         | Owned heap object with handles   |

Hold a heap object whose handles you visit in a `jsg::TracedOwn<T>`, not a `kj::Own<T>`.
Moving a `kj::Own<T>` moves only the pointer, so an object moved out of the owner that
visited it keeps traced handles that nothing visits, and the GC can free their targets
while the object still uses them. A `TracedOwn<T>` makes them strong again when it moves.
The `jsg-traced-own` clang-tidy check flags a `visitForGc()`, or a helper handed the
visitor, that visits through a `kj::Own`, whether as `*own`, `own->field`, through
`own.get()`, or through a local reference or pointer bound to the object behind it. It
also flags moving, swapping or `std::exchange`-ing a container whose elements hold a
`TracedOwn`, or a struct that holds such a container, and handing its storage to a new
`kj::Array` with `releaseAsArray()` or `ArrayBuilder::finish()`. Moving or releasing a
non-reference local isn't flagged, since the function that moves it filled it.

**Not GC-visitable** (compile error if visited):
`jsg::WeakRef<T>`.
This is intentionally weak and does NOT keep its target alive during GC.
Attempting to `visitor.visit()` a weak ref field is a compile error — the correct
signal that weak references should not be traced. Do not include them in `visitForGc()`.

**Iterator State.** The `State` of `JSG_ITERATOR` and `JSG_ASYNC_ITERATOR` must have a
public `visitForGc()`, or declare `JSG_HOLDS_NO_GC_HANDLES` if it holds none; otherwise it
fails to compile. For a type you can't add a member to, specialize `jsg::holdsNoGcHandles<T>`.

**Visit only what this object owns alone.** An object behind a `kj::Rc`, `kj::Arc`, or a
`kj::Own` of a refcounted type can have other owners that visit it too, and a handle visited
from two owners is strong or traced depending on which visited last. The `jsg-shared-visit`
clang-tidy check flags such visits.

## Calls That Run JavaScript

A call that runs JavaScript (calling a `jsg::Function` or `v8::Function`, resolving a promise,
reading or writing a property, converting a value to a string or number, running microtasks,
forcing a GC) can free anything a script can reach: user code can drop the last reference to
an object, transition its state, or change a container the caller is iterating. Do not hold a
local reference, pointer, iterator, or view (`kj::ArrayPtr`, `kj::StringPtr`, `kj::Ptr`) into
JSG-owned state across such a call, and do not make such a call on one.

```cpp
// Bad: triggerAbort() runs listeners, which can drop the last reference to `follower`.
auto& follower = KJ_ASSERT_NONNULL(weakFollower.tryGet());
follower.triggerAbort(js, reason);

// Good: the strong reference keeps it alive for the whole call.
KJ_IF_SOME(follower, weakFollower.tryAddRef(js)) {
  follower->triggerAbort(js, reason);
}
```

Running JavaScript requires the lock, so treat any call you pass `js` to as able to run it. The
`jsg-js-reentry` clang-tidy check does the same: a callee that takes a `jsg::Lock&`, one marked
`JSG_MAY_RUN_JS`, a V8 entry point that runs script, or a function whose body in the translation
unit calls one of those can run JavaScript, and the check reports borrows used after, or as the
receiver of, such a call. A virtual call or an out-of-line definition needs no annotation, because
the lock in its signature is enough. A lambda is judged by its body instead, which is always
visible, and a call named only in an unevaluated operand such as `decltype` doesn't count. Both
markers live in `util.h`:

- `JSG_NO_JS` marks a primitive that takes the lock but never runs JavaScript, such as
  `getHandle()`, `addRef()` or `jsg::Promise::then()`. Calls to it, and to its overrides, don't
  count.
- `JSG_MAY_RUN_JS` marks a function that runs JavaScript without taking the lock, such as one that
  finds the lock itself.

A `jsg::Function` keeps itself alive while it is called, and a `kj::Function` is held in C++
state, so calling either through a borrow is not reported. Suppress a known-safe site with
`// NOLINT(jsg-js-reentry)` and the reason.

## Weak References

`jsg::WeakRef<T>` provides a non-owning, automatically-invalidated reference
to a JSG resource type. Unlike `workerd::WeakRef<T>` from `util/weak-refs.h`,
it integrates with the JSG lifecycle and requires **no manual invalidation** —
it becomes invalid automatically when the target is destroyed.

### `jsg::WeakRef<T>` — Weak reference to a JSG Resource Type

Created from any `jsg::Ref<T>` via `getWeakRef()`. Becomes invalid when the
underlying `Wrappable` is destroyed (all `Ref<T>`s dropped and JS wrapper collected).
The invalidation happens in `Wrappable::~Wrappable()`.

```cpp
jsg::Ref<Foo> strong = js.alloc<Foo>();
jsg::WeakRef<Foo> weak = strong.getWeakRef(js);

weak->doSomething();             // OK if alive; throws kj::Exception if dead
KJ_ASSERT(weak.isAlive());          // true

// Safe check-and-use:
KJ_IF_SOME(ref, weak.tryGet()) {
  ref.doSomething();
}

// Promote to strong reference:
KJ_IF_SOME(ref, weak.tryAddRef(js)) {
  // ref is a jsg::Ref<Foo> that keeps the object alive
}
```

| Method          | Returns              | Behavior when dead             |
| --------------- | -------------------- | ------------------------------ |
| `operator->()`  | `T*`                 | Throws `kj::Exception`         |
| `isAlive()`     | `bool`               | Returns `false`                |
| `tryGet()`      | `kj::Maybe<T&>`      | Returns `kj::none`             |
| `tryAddRef()`   | `kj::Maybe<Ref<T>>`  | Returns `kj::none`             |
| `addRef()`      | `WeakRef<T>`         | Returns null-constructed copy  |

**Not GC-traced** — attempting to visit in `visitForGc()` is a compile error.
Does not hold V8 handles. Safe to drop outside the isolate lock.

`operator*()` is deliberately omitted to prevent storing dangling references.

Supports converting moves: `WeakRef<Derived>` → `WeakRef<Base>`.

### `jsg::WeakV8Ref<T>` — Weak reference to a V8 value

Created from any `jsg::V8Ref<T>` via `getWeakRef(isolate)` or `getWeakRef(js)`.
Uses `v8::Global::SetWeak()` internally — V8 automatically clears the handle
when the target is garbage collected.

Note: `WeakV8Ref` is provided mostly to support the impl of `WeakJsRef`.
As newer code should be focusing on use of `jsg::Js*` types and `jsg::JsRef<T>`
rather than using `v8::Value` types and `jsg::V8Ref<T>` directly.

```cpp
jsg::V8Ref<v8::Object> strong = js.v8Ref(someLocal);
jsg::WeakV8Ref<v8::Object> weak = strong.getWeakRef(js);

KJ_IF_SOME(local, weak.tryGetHandle(js)) {
  // value is still alive
}

KJ_IF_SOME(ref, weak.tryAddRef(js)) {
  // ref is a jsg::V8Ref<v8::Object> that keeps the value alive
}
```

| Method                    | Returns                   | Behavior when collected   |
| ------------------------- | ------------------------- | ------------------------- |
| `getHandle(isolate/js)`   | `v8::Local<T>`            | Throws `kj::Exception`    |
| `tryGetHandle(isolate/js)`| `kj::Maybe<v8::Local<T>>` | Returns `kj::none`        |
| `isAlive()`               | `bool`                    | Returns `false`           |
| `tryAddRef(isolate/js)`   | `kj::Maybe<V8Ref<T>>`     | Returns `kj::none`        |

**Not GC-traced** — attempting to visit in `visitForGc()` is a compile error.

For both `WeakV8Ref` and `WeakJsRef`, hold the owning isolate's lock to access the
target, including when calling `isAlive()` on a ref that isn't null or moved from.
Moving or dropping a ref does not require the lock. Dropping a ref, including
replacing it by move assignment, must not race isolate teardown. It is safe to
drop a ref after teardown completes.

### `jsg::WeakJsRef<T>` — Weak reference to a JsValue type

Created from any `jsg::JsRef<T>` via `getWeakRef(js)`. Wraps `WeakV8Ref<v8::Value>`
with typed `JsValue` access.

```cpp
jsg::JsRef<JsObject> strong(js, someJsObj);
jsg::WeakJsRef<JsObject> weak = strong.getWeakRef(js);

KJ_IF_SOME(handle, weak.tryGetHandle(js)) {
  // handle is a JsObject
}
```

## Error Type Catalog

| JSG Error Name             | JS Exception Type                       | When to Use                                    |
| -------------------------- | --------------------------------------- | ---------------------------------------------- |
| `TypeError`                | `TypeError`                             | Wrong argument type, missing required argument |
| `Error`                    | `Error`                                 | Generic error                                  |
| `RangeError`               | `RangeError`                            | Value out of valid range                       |
| `DOMOperationError`        | `DOMException("OperationError")`        | Operation failed for operation-specific reason |
| `DOMDataError`             | `DOMException("DataError")`             | Provided data is invalid                       |
| `DOMInvalidStateError`     | `DOMException("InvalidStateError")`     | Object in wrong state for operation            |
| `DOMNotSupportedError`     | `DOMException("NotSupportedError")`     | Operation not supported                        |
| `DOMSyntaxError`           | `DOMException("SyntaxError")`           | Invalid syntax                                 |
| `DOMInvalidAccessError`    | `DOMException("InvalidAccessError")`    | Invalid access to object                       |
| `DOMNotFoundError`         | `DOMException("NotFoundError")`         | Requested item not found                       |
| `DOMAbortError`            | `DOMException("AbortError")`            | Operation was aborted                          |
| `DOMInvalidCharacterError` | `DOMException("InvalidCharacterError")` | Invalid character in string                    |
| `DOMQuotaExceededError`    | `DOMException("QuotaExceededError")`    | Storage quota exceeded                         |

## JSG_TS_OVERRIDE Rules

### Full Replacement

Override starts with `export `, `declare `, `type `, `abstract `, `class `, `interface `,
`enum `, `const `, `var `, or `function ` → replaces the entire generated definition.
`declare` added automatically if not present.

Special case: `type X = never` → deletes the definition entirely.

### Merge (all other overrides)

Override is converted to a class and merged with the generated definition:

1. **Prefix inference:**
   - Starts with `extends `, `implements `, `{` → prepend `class <Name> `
   - Starts with `<` → prepend `class <Name>`
   - Otherwise → prepend `class `

2. **Suffix:** If override doesn't end with `}`, append ` {}`

3. **Merge rules:**
   - Different name → rename type and update all references
   - Type parameters → copy to generated type
   - Heritage clauses → replace generated heritage
   - Members:
     - New members → inserted at end
     - Same-name member → replaces generated member
     - Member typed `never` → removes generated member without inserting

### Examples

| Override                               | Effect                                  |
| -------------------------------------- | --------------------------------------- |
| `KVNamespaceListOptions`               | Rename type                             |
| `{ json<T>(): Promise<T> }`            | Replace `json()` method, keep others    |
| `<R = any> { read(): ... }`            | Add type param, replace listed methods  |
| `{ actorState: never }`                | Remove `actorState` member              |
| `extends EventTarget<Map>`             | Replace heritage                        |
| `class Body { json<T>(): Promise<T> }` | Full replacement (starts with `class `) |
| `type X = never`                       | Delete definition                       |

Notes:

- Renaming happens after all overrides applied; use original C++ names in cross-references
- Roots visited before overrides; new types referenced by overrides may need `JSG_TS_ROOT`
- `JSG_TS_DEFINE` inserts additional definitions; `declare` added automatically; once per block

## Serialization Pattern

### Signatures

```cpp
void serialize(jsg::Lock& js, jsg::Serializer& serializer);
static jsg::Ref<T> deserialize(jsg::Lock& js, TagEnum tag, jsg::Deserializer& deser);
```

Both may take additional `TypeHandler<T>&` trailing parameters.

### Raw Methods

| Serializer                                   | Deserializer                                        |
| -------------------------------------------- | --------------------------------------------------- |
| `writeRawUint32(uint32_t)`                   | `readRawUint32() → uint32_t`                        |
| `writeRawUint64(uint64_t)`                   | `readRawUint64() → uint64_t`                        |
| `writeRawBytes(ArrayPtr<const byte>)`        | `readRawBytes(size) → ArrayPtr<const byte>`         |
| `writeLengthDelimited(ArrayPtr<const byte>)` | `readLengthDelimitedBytes() → ArrayPtr<const byte>` |
| `writeLengthDelimited(StringPtr)`            | `readLengthDelimitedString() → String`              |
| `write(js, JsValue)`                         | `readValue(js) → JsValue`                           |
| `transfer(js, JsArrayBuffer)`                | `getVersion() → uint32_t`                           |

A raw read past the end of the data throws DataCloneError.

### Rules

- `JSG_SERIALIZABLE` MUST appear AFTER `JSG_RESOURCE_TYPE` block
- Tag enum values MUST NOT change once data has been serialized
- First tag = current version; subsequent tags = accepted old versions
- `deserialize()` receives the tag for version dispatch
- `deserialize()` MUST NOT run JavaScript, since V8 is reading the value. It may read, check
  types, create objects, define properties and unwrap a `JSG_STRUCT`. It must not get an
  inherited property, assign one, convert to a primitive or JSON, call a function, or serialize.
  Nor may it call C++ that does, such as `exceptionToKj()` on a value it read. Put that work in a
  `deserializer.afterRead()` callback, which runs once the whole value has been read and its
  instances of classes implemented in JavaScript are initialized. An attempt to run JavaScript
  fails the read with `DataCloneError`. `docs/jsg.md` has the details
- Deserialization header errors include input size, header presence, decoded and supported wire
  versions, and receiving V8 version. `Deserializer::Options::diagnosticContext` supplies a fixed
  runtime call-site label (defaults to `"unknown"`).

### Classes Implemented in JavaScript

The runtime's classes implemented in JavaScript (the per-isolate bootstrap's) have no
`JSG_SERIALIZABLE`. They take part through V8-private properties that `src/per_isolate/serialization.ts`
sets up: each instance is marked with its class's descriptor, and is written as
`SERIALIZATION_TAG_JS_SERIALIZABLE` with a `"module:Export"` `deserializeInfo` naming the class,
its data following the top-level value. The deserializer creates each instance without calling its
constructor and initializes it once the whole value has been read, with JavaScript allowed.
`ser.h` describes the protocol and the format; `docs/jsg.md` has a complete example.

- A `deserializeInfo` MUST NOT change once data has been serialized
- A value a `JSG_SERIALIZABLE` type's `deserialize()` reads with `readValue()` may contain such
  instances before they are initialized: keep it as a `JsRef` rather than unwrapping it or reading
  its properties, unless the type's own state, which can't contain one, produced it. An
  `afterRead()` callback finds them initialized
- A Serializer or Deserializer that writes to or reads for another delegate (`writeApiObject()`,
  `readApiObject()`, as the Rust serializer uses) rejects such instances with DataCloneError

## Web IDL Union Validation Rules

`kj::OneOf<T...>` is validated at compile time against these rules:

1. At most one boolean type
2. At most one numeric type
3. At most one string type
4. At most one object type (excludes interface-like, callback, dictionary-like, sequence-like)
5. At most one callback function type
6. At most one dictionary-like type
7. At most one sequence-like type
8. At most one nullable (`kj::Maybe`) or dictionary type combined
9. No duplicate types
10. No `Optional<T>` types (use `kj::Maybe<T>`)

## Web IDL Type Categories

| Web IDL Category  | JSG Concept            | C++ Types                                          |
| ----------------- | ---------------------- | -------------------------------------------------- |
| Boolean           | `BooleanType`          | `bool`, `NonCoercible<bool>`                       |
| Numeric           | `NumericType`          | `int`, `double`, `uint32_t`, etc.                  |
| String            | `StringType`           | `kj::String`, `USVString`, `DOMString`, `JsString` |
| Object            | `ObjectType`           | `v8::Local<v8::Object>`, `v8::Global<v8::Object>`  |
| Symbol            | `SymbolType`           | (not yet implemented)                              |
| Interface-like    | `InterfaceLikeType`    | `JSG_RESOURCE` types                               |
| Callback function | `CallbackFunctionType` | `kj::Function<T>`, `Constructor<T>`                |
| Dictionary-like   | `DictionaryLikeType`   | `JSG_STRUCT` types, `Dict<V, K>`                   |
| Sequence-like     | `SequenceLikeType`     | `kj::Array<T>`, `Sequence<T>`                      |

## Module System Overview

| Type       | Description                                     | Resolution priority                      |
| ---------- | ----------------------------------------------- | ---------------------------------------- |
| `BUNDLE`   | Worker bundle (user code)                       | From bundle: Bundle → Builtin → Fallback |
| `BUILTIN`  | Runtime modules (`node:*`, `cloudflare:*`)      | From builtin: Builtin → Internal         |
| `INTERNAL` | Only importable by builtins (`node-internal:*`) | From internal: Internal only             |

## Module Info Types

| Type                 | Description                  | Use case                  |
| -------------------- | ---------------------------- | ------------------------- |
| ESM                  | V8-compiled ES module        | Standard JS modules       |
| `CommonJsModuleInfo` | CJS with `require`/`exports` | Node.js compat            |
| `DataModuleInfo`     | Binary data as `ArrayBuffer` | Embedded binary resources |
| `TextModuleInfo`     | Text content as string       | Embedded text             |
| `WasmModuleInfo`     | WebAssembly module           | `.wasm` files             |
| `JsonModuleInfo`     | Parsed JSON data             | Config files              |
| `ObjectModuleInfo`   | JSG C++ object as module     | C++ API exposure          |
| `CapnpModuleInfo`    | Cap'n Proto schema module    | Schema files              |

## Two Module Implementations

| Aspect            | Original (`modules.h`)         | New (`modules-new.h`)             |
| ----------------- | ------------------------------ | --------------------------------- |
| Specifiers        | `kj::Path`                     | URL-based                         |
| Thread safety     | Single isolate                 | Cross-replica safe                |
| import.meta       | No                             | Yes (`url`, `main`, `resolve()`)  |
| Import attributes | No                             | Yes                               |
| Bundles           | Flat registry                  | Modular `ModuleBundle`            |
| Use when          | Simpler control, existing code | New code, URL specifiers, sharing |

## Context Embedder Data Slots

| Slot | Enum                       | Purpose                           |
| ---- | -------------------------- | --------------------------------- |
| 0    | `RESERVED`                 | **Never use** — reserved by V8    |
| 1    | `MODULE_REGISTRY`          | Pointer to module registry        |
| 2    | `EXTENDED_CONTEXT_WRAPPER` | Extended type wrapper for context |
| 3    | `VIRTUAL_FILE_SYSTEM`      | Virtual file system               |
| 4    | `BOOTSTRAP_STATE`          | Pointer to bootstrap state        |

## Wrappable Lifecycle

```
1. C++ object created (no JS wrapper)
         |
2. Object passed to JavaScript
         |
3. attachWrapper() → JS wrapper created
         |
4. JS wrapper ←→ C++ object linked
         |
5. GC may collect wrapper if:
   - No JS references
   - No strong Ref<T>s
   - Wrapper unmodified
         |
6. Wrapper collected, C++ alive →
   new wrapper on next JS access
         |
7. C++ destroyed →
   WeakRef anchors invalidated;
   detachWrapper(); JS wrapper = empty shell
```

The `Wrappable` is reached through the wrapper's CppHeap pointer, whose tag says what it wraps
(`wrappable-tag.h`). A wrapper has no internal fields.
Check: `jsg::Wrappable::tryUnwrapWorkerdApiObject(isolate, object)`.

## Members of Resource Types

A resource is destroyed on whichever thread holds the isolate lock: the garbage collector's,
or the one that drains the deferred destruction queue. That need not be the thread of the
IoContext it was made in, where I/O code runs without the lock. So a member must be safe to
destroy there:

| Member                                      | Hold it in                                  |
| ------------------------------------------- | ------------------------------------------- |
| Owned by the resource alone                 | `kj::Own<T>` of a non-refcounted `T`        |
| Shared only with JavaScript heap objects    | `jsg::IsolateRc<T>`                         |
| Shared with I/O code                        | `kj::Arc<T>`, or an `IoOwn<T>`              |
| A KJ promise, stream, client or other async | `IoOwn<T>`, which destroys it on its thread |

`jsg::IsolateRc<T>` is a `kj::Rc<T>` whose count changes only under the lock: taking a
reference needs a `jsg::Lock`, and a reference dropped without the lock is released the next
time a thread takes it. A plain `kj::Rc` or a `kj::Own` of a `kj::Refcounted` type is a race
as soon as I/O code takes a reference. The `jsg-thread-bound-member` clang-tidy check flags such members—as well as `wrapOpaque()` /
`Lock::opaque()` arguments, `jsg::Promise` continuations and results, `Resolver::resolve()`,
`Lock::resolvedPromise()` / `evalNow()`, `IoContext::awaitIo*()` / `awaitDeferredProxy()` results,
and visitable `IoContext::awaitJs()` continuations—when they hold non-atomic shared ownership or
KJ/Cap'n Proto async objects without an `IoOwn`.

## Startup Snapshot

A zygote isolate (built by a `v8::SnapshotCreator`) evaluates a Worker's top level and
serializes its context; the Worker's own isolate is created from the blob and skips evaluation.
Guide: [docs/startup-snapshot.md](../../../docs/startup-snapshot.md). Declarations:
`snapshot.h` (`SnapshotArtifact`, serializer callbacks) and the snapshot section of `setup.h`.

| Declaration on a resource type | Meaning |
| --- | --- |
| `static constexpr bool jsgSnapshotStateless = true;` | Any fresh instance is interchangeable: the snapshot records only the wrapper's tag, and the restored wrapper gets an instance from the type's `Lock&` (or default) constructor |
| `kj::Maybe<kj::Own<Wrappable>> snapshotClone() const override` | Deep, isolate-independent copy of the instance's C++ state (no V8 handles or IoContext, and no `jsg::Ref` except to a fresh, never-wrapped object the copy owns); called in the zygote on the original and again per started worker on the stored copy |
| neither | Not transferable: a Worker whose top level leaves an instance reachable starts without a snapshot |

Both run outside any IoContext and must not throw. `IsolateBase::isPreparingSnapshot()` and
`isStartingFromSnapshot()` tell which side of the pipeline code is on.

## BackingStore Factory Methods

| Method                                             | Template Param  | Description                                       |
| -------------------------------------------------- | --------------- | ------------------------------------------------- |
| `BackingStore::from<T>(js, kj::Array<byte>)`       | TypedArray type | From owned array (may copy if outside V8 sandbox) |
| `BackingStore::alloc<T>(js, size)`                 | TypedArray type | Zero-initialized allocation inside sandbox        |
| `BackingStore::wrap<T>(data, size, disposer, ctx)` | TypedArray type | External data with custom cleanup                 |

Supported template params: `v8::ArrayBuffer`, `v8::Uint8Array`, `v8::Int8Array`,
`v8::Uint8ClampedArray`, `v8::Uint16Array`, `v8::Int16Array`, `v8::Uint32Array`,
`v8::Int32Array`, `v8::Float32Array`, `v8::Float64Array`, `v8::BigInt64Array`,
`v8::BigUint64Array`, `v8::DataView`.

## Sandbox Byte Views

`sandbox.h` provides `SandboxedBytes`, a non-owning byte view used by Blob. With
V8's sandbox enabled, it stores a 32-bit offset relative to the JS cage base plus
4 GiB, and a 32-bit length. Backing-store allocations must fit in that second
4 GiB cage, with sandbox guard regions disabled. Construction aborts if the range
cannot be encoded. Decoding uses the current isolate's base without a range check.
A corrupted offset can only address that isolate group's second cage.

The length bounds overrun distance but does not enforce allocation or cage
boundaries. Embedders relying on this representation for isolation must protect
neighboring regions, for example with MPK. Callers must retain the backing owner
and hold the source isolate lock while accessing bytes. Empty views decode to
null. Builds without the sandbox store an ordinary pointer.

## Observer Hooks

| Observer                    | Method                            | When Called                               |
| --------------------------- | --------------------------------- | ----------------------------------------- |
| `CompilationObserver`       | `onEsmCompilationStart`           | ESM module compilation begins             |
| `CompilationObserver`       | `onScriptCompilationStart`        | Non-ESM script compilation                |
| `CompilationObserver`       | `onWasmCompilationStart`          | WebAssembly compilation                   |
| `CompilationObserver`       | `onWasmCompilationFromCacheStart` | WASM from cached data                     |
| `CompilationObserver`       | `onJsonCompilationStart`          | JSON module parsing                       |
| `CompilationObserver`       | `onCompileCacheFound`             | Cached compilation data hit               |
| `CompilationObserver`       | `onCompileCacheRejected`          | Cached data rejected (version mismatch)   |
| `CompilationObserver`       | `onCompileCacheGenerated`         | New cache data generated                  |
| `CompilationObserver`       | `onCompileCacheGenerationFailed`  | Cache generation failed                   |
| `CompilationObserver`       | `onCompileHintsConsumed`          | Bundle ESM compiled using function hints  |
| `CompilationObserver`       | `onFunctionSpansConsumed`         | Bundle ESM compiled using function spans  |
| `ResolveObserver`           | `onResolveModule`                 | Module resolution begins                  |
| `InternalExceptionObserver` | `reportInternalException`         | Internal exception for metrics            |
| `IsolateObserver`           | `onDynamicEval`                   | `eval()`, `new Function()`, etc. detected |

`onXxxStart` methods return `kj::Own<void>` destroyed on completion (RAII timing).
`reportInternalException` can be called without the isolate lock, so implementations must be
thread-safe.
Compilation `Option`: `BUNDLE` (user code) or `BUILTIN` (runtime modules).
Resolve `Context`: `BUNDLE`, `BUILTIN`, `BUILTIN_ONLY`.
Resolve `Source`: `STATIC_IMPORT`, `DYNAMIC_IMPORT`, `REQUIRE`, `INTERNAL`.

## RTTI Type Mapping

Rust JSG emits the same `rtti.capnp` schema through trait-based descriptions;
see [Rust RTTI](../../rust/jsg/README.md#rtti-and-typescript-declarations).
`MaybeType.allowsNull` and `MaybeType.allowsUndefined` describe which alternatives
the wrapped type accepts. When both are false, the generator uses the native name
to decode descriptions from legacy producers.

| C++ Type                  | RTTI Kind   |
| ------------------------- | ----------- |
| `void`                    | `voidt`     |
| `bool`                    | `boolt`     |
| `int`, `double`, etc.     | `number`    |
| `kj::String`, `USVString` | `string`    |
| `kj::Array<T>`            | `array`     |
| `kj::Maybe<T>`            | `maybe`     |
| `kj::OneOf<T...>`         | `oneOf`     |
| `jsg::Promise<T>`         | `promise`   |
| `jsg::Dict<V, K>`         | `dict`      |
| `JSG_STRUCT` types        | `structure` |
| `JSG_RESOURCE` types      | `structure` |
| `jsg::Function<T>`        | `function`  |

## V8 Fast API Requirements

For a method to be Fast API compatible:

- **Return type:** `void`, `bool`, `int32_t`, `uint32_t`, `float`, or `double`
- **Parameter types:** Primitives above, `v8::Local<v8::Value>`, `v8::Local<v8::Object>`,
  or TypeWrapper-unwrappable types
- **Method:** Regular/const instance method, optionally with `jsg::Lock&` first param
- Any `JSG_METHOD(name)` auto-enables fast path if signature is compatible
- Use `JSG_ASSERT_FASTAPI(Class::method)` for compile-time verification

## CompileCache

Process-lifetime in-memory cache for V8 compilation data (built-in modules only).

- Singleton: `jsg::CompileCache::get()`
- Lookup: `cache.find(key)` → `kj::Maybe<CompileCache::Data>`
- Store: `cache.add(key, shared_ptr<CachedData>)`
- Thread-safe (mutex-guarded)
- Entries never removed or replaced
