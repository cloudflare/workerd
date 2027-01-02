# C++ JSG to Rust JSG

For each C++ JSG construct, the Rust JSG construct that replaces it, where it is, and how far it
is ported.

Status: **ported** (use it), **partial** (gap noted), **not ported** (nothing yet; adding it is
new work), **won't port** (don't add it). Rust paths are relative to `src/rust/`; other paths are
from the workerd root. Search for the symbol with `rg`; don't rely on line numbers.

## Resource types and members

| C++ JSG | Rust JSG | Status | Notes |
| --- | --- | --- | --- |
| `JSG_RESOURCE_TYPE(T)` | `#[jsg_resource]` on the struct and on its impl block | ported | `jsg-macros/resource.rs`; trait `jsg::Resource` (`jsg/resource.rs`) |
| `JSG_RESOURCE_TYPE(T, flags)` with conditional members | `#[jsg_resource(custom_members)]` + `Resource::members(registry, flags)` | ported | `jsg::MemberRegistry` (`jsg/resource.rs`); see [Custom member registration](../jsg-macros/README.md#custom-member-registration) |
| `JSG_METHOD`, `JSG_METHOD_NAMED` | `#[jsg_method]`, `#[jsg_method(name = "...")]` on `&self` | ported | snake_case becomes camelCase |
| `JSG_STATIC_METHOD` | `#[jsg_method]` on a function with no receiver | ported | can't be named `length`, `name` or `prototype` |
| Constructor (`static jsg::Ref<T> constructor(...)`) | `#[jsg_constructor]` | ported | no constructor: `new` throws `Illegal constructor` |
| `JSG_PROTOTYPE_PROPERTY`, `JSG_READONLY_PROTOTYPE_PROPERTY` | `#[jsg_property(prototype [, readonly])]` on `get_*` / `set_*` | ported | `prototype` is the default placement |
| `JSG_INSTANCE_PROPERTY`, `JSG_READONLY_INSTANCE_PROPERTY` | `#[jsg_property(instance [, readonly])]` | ported | |
| `JSG_LAZY_INSTANCE_PROPERTY`, `JSG_LAZY_READONLY_INSTANCE_PROPERTY` | `#[jsg_property(lazy_instance [, readonly])]` | ported | no setter |
| `JSG_STATIC_READONLY_PROPERTY`, `JSG_STATIC_READONLY_PROPERTY_NAMED` | none | not ported | only consumer is `PerformanceObserver.supportedEntryTypes` (`src/workerd/api/performance.h`) |
| `JSG_INSPECT_PROPERTY` | `#[jsg_inspect_property]` | ported | |
| `JSG_STATIC_CONSTANT` | `#[jsg_static_constant]` on a `const` | partial | numbers only (`jsg::ConstantValue::Number`, `jsg/lib.rs`) |
| `JSG_NESTED_TYPE`, `JSG_NESTED_TYPE_NAMED` | `#[jsg_resource(nested_types(A, Name = B))]`; `jsg::nested_type::<T>(name)` in `custom_members` | partial | Rust resources only; a C++ class can't be nested |
| `JSG_INHERIT` | none | won't port | composition instead: the Rust resource holds what it needs from the other type |
| `JSG_INHERIT_INTRINSIC` | `#[jsg_resource(inherit_intrinsic = IteratorPrototype)]`; `registry.inherit_intrinsic(jsg::Intrinsic::IteratorPrototype)` | partial | `jsg::Intrinsic` (`jsg/v8.rs`) has only `IteratorPrototype`; C++ also inherits `v8::kErrorPrototype` (`R2Error`) and `v8::kAsyncIteratorPrototype` |
| `JSG_ITERABLE`, `JSG_ITERATOR` | `#[jsg_iterable]` on the method that returns the iterator; iterator resource with `inherit_intrinsic = IteratorPrototype` | ported | see [Iterable resources](resources.md#iterable-resources) |
| `JSG_ASYNC_ITERABLE`, `JSG_ASYNC_ITERATOR`, `jsg::AsyncGenerator` | none | not ported | |
| `JSG_WILDCARD_PROPERTY` | `#[jsg_wildcard_property]` | ported | name as `String` or `jsg::Wtf8String` (`jsg::WildcardName`, `jsg/scope.rs`) |
| `JSG_CALLABLE` | `#[jsg_callable]` | ported | one call shape per type |
| `JSG_DISPOSE`, `JSG_ASYNC_DISPOSE` | `#[jsg_dispose]`, `#[jsg_async_dispose]` | ported | |
| `JSG_TS_ROOT`, `JSG_TS_OVERRIDE`, `JSG_TS_DEFINE` | `ts_root`, `ts_override = "..."`, `ts_define = "..."` on `#[jsg_resource]` / `#[jsg_struct]`; `MemberRegistry::ts_override` / `ts_define` | ported | |
| `JSG_STRUCT_TS_OVERRIDE_DYNAMIC` | none | not ported | `#[jsg_struct]` has no `members` function to read flags from |
| `JSG_MEMORY_INFO`, `visitForMemoryInfo` | `#[jsg_resource(memory_info)]`, `custom_memory_info` + `jsg::VisitForMemoryInfo`, `jsg_memory_retainer!` | ported | `jsg/memory.rs`; `#[jsg_memory_info(skip)]` on a field |
| `JSG_THIS` | `this: jsg::Rc<Self>` as the first parameter | ported | |
| `JSG_THIS_WEAK` | `this.downgrade(lock)`, a `jsg::Weak<Self>` | ported | |
| `JSG_REFLECTION` | none | not ported | only consumer is `EventTarget` (`src/workerd/api/basics.h`) |
| `JSG_PRIVATE_SYMBOL` | none | not ported | only consumers are `src/workerd/api/js-readable-stream.h` and `js-writable-stream.h` |
| `ContextGlobal` | none | not ported | Rust JSG runs in contexts that C++ creates |
| `jsgSnapshotStateless`, `Wrappable::snapshotClone()` / `snapshotReferences()` / `snapshotRelink()` | `#[jsg_resource(snapshot_stateless)]`; `jsg::SnapshotTransfer` (`snapshot`, `restore`, `snapshot_references`, `snapshot_relink`) | ported | `jsg/snapshot.rs`; see [Startup snapshots](resources.md#startup-snapshots) |
| Built-in module registration | `jsg::modules::add_builtin`, `jsg::modules::add_type` | ported | `jsg/modules.rs` |
| `jsg::Lock::resolveInternalModule()` | `jsg_cpp::resolve_internal_module` | ported | `jsg-cpp/ffi.rs` |

## Value types

| C++ JSG | Rust JSG | Status | Notes |
| --- | --- | --- | --- |
| `JSG_STRUCT` | `#[jsg_struct]` | partial | `name`, `rename_all = "camelCase"`, per-field `#[jsg(name = "...")]`; no `validate()`, no `jsg::SelfRef` field |
| `JSG_STRUCT` `$`-prefixed field | plain field (`pub class`) or raw identifier (`r#type` exports `type`) | won't port | not needed in Rust |
| `jsg::Ref<T>`, `jsg::WeakRef<T>` | `jsg::Rc<T>`, `jsg::Weak<T>` | ported | `jsg/resource.rs`; `get`, `clone`, `downgrade` and `upgrade` take a `&Lock`; an argument may be an object inheriting from the wrapper, as C++ `FindInstanceInPrototypeChain()` accepts, but `this` must be the wrapper itself (`Rc::try_from_wrapper`) |
| C++ resource held by Rust | `jsg_cpp::Ref<T>`, `jsg_cpp::CppResource` | ported | `jsg-cpp/ffi.rs`, re-exported from `jsg-cpp/lib.rs`; Rust calls it through `jsg_cpp::call_cpp`; read [`jsg-cpp/AGENTS.md`](../jsg-cpp/AGENTS.md) |
| Rust resource held by C++ | `RustRef<Tag>` | ported | `jsg-cpp/jsg-cpp.h`; like `jsg::Rc`, it accepts an object inheriting from the wrapper |
| `jsg::Optional<T>` | `Option<T>` | ported | |
| `jsg::LenientOptional<T>` | `jsg::LenientOption<T>` | ported | `jsg/lenient.rs` |
| `kj::Maybe<T>` parameter (`T` or `null`) | `jsg::Nullable<T>` | ported | `jsg/nullable.rs`; table in [`Nullable<T>` and `NullOrUndefined<T>`](README.md#nullablet-and-nullorundefinedt) |
| `jsg::Optional<kj::Maybe<T>>` | `jsg::NullOrUndefined<T>` | ported | `jsg/null_or_undefined.rs` |
| `jsg::NonCoercible<T>` | `jsg::NonCoercible<T>` | ported | `jsg/lib.rs` |
| `jsg::Required<T>` (required dictionary member) | none | not ported | |
| `jsg::Dict<V>`, `jsg::Dict<V, K>` | `jsg::Dict<V>`, `jsg::Dict<V, jsg::Wtf8String>` | ported | `jsg/dict.rs`; keys are `String` or `Wtf8String` (`jsg::DictKey`) |
| `jsg::Sequence<T>` | none (`Vec<T>` takes arrays only) | not ported | |
| `kj::Array<T>` | `Vec<T>`, `&[T]` (parameter only) | ported | see [Arrays, typed arrays and `ArrayBuffer`s](conversions.md#arrays-typed-arrays-and-arraybuffers) |
| `jsg::Arguments<T>` | `jsg::Arguments<T>` | ported | `jsg/arguments.rs`; last parameter only |
| `kj::OneOf<...>` | `#[jsg_oneof]` enum | ported | `jsg-macros/oneof.rs`, `jsg/oneof.rs` |
| `jsg::JsBufferSource` | `jsg::BufferSource<'s>` | ported | `jsg/buffer.rs`; an enum of an `ArrayBuffer` or a view of one (`Buffer`, `View`), borrowed, never copied at conversion; rejects a `SharedArrayBuffer` but not a view of one, as C++ does; `with_bytes()` reads it, copying shared memory first; `is_shared`, `is_immutable`, `as_raw_slice` |
| `kj::Array<kj::byte>` (in or out) | `jsg::Bytes` | ported | `jsg/buffer.rs`; returning `Bytes` copies into an `ArrayBuffer` through the infallible `ArrayBuffer::new`, where C++ allocates with `allocBackingStore()`: for output a Worker sized, return `v8::ArrayBuffer::try_new` |
| `jsg::JsArrayBuffer`, typed arrays, `v8::BackingStore` | `v8::ArrayBuffer`, `v8::Uint8Array` and the other markers, `v8::BackingStore` | partial | writes go through `unsafe fn as_mut_slice`, or `ArrayBuffer::new_zeroed_with` to fill a new one; `SharedArrayBuffer` has type checks and reads only |
| `jsg::Lock::allocBackingStore()` | `ArrayBuffer::new_with_mode`, `ArrayBuffer::new_zeroed_with` | partial | `jsg/v8.rs`; allocate by byte length and return `None`, not C++'s `RangeError`, when allocation fails |
| Copies that throw when memory runs out | `ArrayBuffer::try_new` (copies a slice), `try_to_vec` on `ArrayBuffer`, `SharedArrayBuffer` and `ArrayBufferView`; `Bytes::try_to_vec`, `Bytes::try_into_vec` | ported | `jsg/v8.rs`, `jsg/buffer.rs`; return C++'s `RangeError` where `ArrayBuffer::new` and `to_vec` abort the process; use them for bytes a Worker sized |
| Return a typed array or `ArrayBuffer` from bytes | `jsg::ToJsTypedArray`, `jsg::ToJsArrayBuffer` | ported | `jsg/buffer.rs` |
| `jsg::USVString` | `String` | ported | lone surrogates become U+FFFD |
| `kj::String` / `jsg::DOMString` (WTF-8) | `jsg::Wtf8String` | ported | `jsg/string.rs` |
| `jsg::JsString` | `jsg::JsString<'s>` | ported | `jsg/string.rs`; no copy |
| `kj::Date` | `std::time::SystemTime` | ported | |
| `jsg::JsValue`, `JsObject`, `JsArray`, `JsSymbol`, `JsBigInt`, `JsDate`, `JsFunction`, `JsNumber`, `JsBoolean` | `v8::Local<'s, v8::Value>`, `v8::Local<'s, v8::Object>`, ... (marker types in `jsg/v8.rs`) | ported | cast with `try_into()` (`impl_local_cast!`) |
| `JsObject::setReadOnly()` | `Local<'s, v8::Object>::set_read_only` | ported | `jsg/v8.rs`; defines the property on the object, so no setter on the prototype chain runs |
| `jsg::JsMap`, `JsSet`, `JsRegExp`, `JsProxy` | none | not ported | |
| `jsg::Value`, `jsg::V8Ref<T>`, `jsg::JsRef<T>` | `v8::Global<T>` outside resources; `v8::TracedGlobal<T>` in resource fields | ported | `jsg/v8.rs` |
| `jsg::Function<Ret(Args...)>` | `jsg::Function<S>`, `S` a `fn(...) -> R` pointer type | ported | `jsg/function.rs`; untyped: `Local<'s, v8::Function>::call` |
| `jsg::Constructor<...>` | none | not ported | only `io/worker.h` uses it |
| `jsg::Promise<T>`, `newPromiseAndResolver`, `resolvedPromise` | `jsg::Promise<'s, T>`, `PromiseResolver`, `Promise::new_with_resolver`, `Promise::resolved`; `jsg::TracedPromise<T>` in fields | ported | `jsg/typed_promise.rs`; untyped `v8::Promise` in `jsg/promise.rs` |
| `jsg::MemoizedIdentity<T>`, `jsg::Identified<T>` | none | not ported | C++ consumers include `CryptoKey`, the streams' `closed` getters and Container `ExecProcess` |
| `jsg::SelfRef` | none | not ported | |
| `jsg::Generator` | none | not ported | |

## GC and memory

| C++ JSG | Rust JSG | Status | Notes |
| --- | --- | --- | --- |
| `visitForGc` | `jsg::Traced`, derived by `#[jsg_resource]` / `#[jsg_struct]` / `#[jsg_oneof]`; `custom_trace` for a hand-written one | ported | `jsg/wrappable.rs`; `Traced` requires `Send` |
| `GcVisitor` | `jsg::GcVisitor` | ported | `jsg/v8.rs` |
| Traced type with no GC references | `#[jsg_traced]`, `jsg_traced_unchecked!`; bound `jsg::HoldsNoGcReferences` | ported | `jsg-macros/traced.rs`, `jsg/macros.rs`; `HoldsNoGcReferences` is exactly `Traced` + `jsg::NoGcReferences` and can't be implemented by hand (`jsg/wrappable.rs`) |
| Untraced value with no GC references (one an `IoContext` owns, such as a `kj_rs::LoopChecked`) | `#[jsg_no_gc_references]`; bound `jsg::NoGcReferences` | ported | `jsg-macros/traced.rs`, `jsg/wrappable.rs`; not `Traced`, so it reaches a resource only through an `IoOwned` |
| Mutable field holding a `jsg::Ref` | `jsg::Cell<T>`, `jsg::RefCell<T>` | ported | `jsg/cell.rs`; never `std::cell` for GC references (safety rule 2) |
| `getExternalMemoryAdjustment`, `ExternalMemoryTarget` | `Lock::external_memory_adjustment`, `Lock::external_memory_target`; `jsg::ExternalMemoryAdjustment`, `jsg::ExternalMemoryTarget` | ported | `jsg/external_memory.rs` |
| Value only the isolate lock guards | `jsg::LockGuarded<T>` | ported | `jsg/lock_guarded.rs` |

## Lock, errors and exceptions

| C++ JSG | Rust JSG | Status | Notes |
| --- | --- | --- | --- |
| `jsg::Lock` | `jsg::Lock<'s>` (`jsg/scope.rs`); its methods are in `impl<'s> Lock<'s>` in `jsg/lib.rs` | ported | derefs to `jsg::Isolate` (`jsg/scope.rs`): `is_execution_terminating`, `has_pending_exception`, `is_eval_allowed`, `set_allow_eval`, `is_starting_from_snapshot` |
| `withinHandleScope` | `Lock::with_handle_scope`, `Lock::with_escapable_handle_scope` + `EscapableScope::escape` | ported | `jsg/scope.rs` |
| `js.undefined()`, `null()`, `global()`, `obj()`, `objNoProto()` | `Lock::undefined`, `null`, `global_object`, `new_object`, `new_object_with_null_prototype` | ported | |
| `js.error()`, `typeError()`, `rangeError()`, `domException()` | `Lock::error`, `type_error`, `range_error`, `dom_exception` | ported | |
| `js.throwException()` | return `Err(jsg::Error)`; `Lock::throw_exception`, `Lock::throw_error` | ported | generated callbacks throw a returned `Err` |
| `js.tryCatch()`, `JSG_TRY` / `JSG_CATCH` | `Lock::try_catch` | ported | a termination keeps propagating |
| `js.evalNow()` | `Lock::eval_now` | ported | `jsg/typed_promise.rs` |
| `terminateExecutionNow()` | `Lock::terminate_execution_now`; `Lock::terminate_execution` only requests | ported | |
| `exceptionToKj()` | `Lock::exception_to_kj` | ported | |
| `JsExceptionThrown` | an `Err` for which `Error::is_pending()` is true | ported | pass it on with `?` (safety rule 1) |
| `JSG_REQUIRE`, `JSG_FAIL_REQUIRE` | `jsg_require!`, `jsg_fail_require!` | ported | `jsg/macros.rs`; return `Err`, `format!` syntax |
| `jsg::throwTypeError()` and friends, `KJ_EXCEPTION(FAILED, "jsg.TypeError", ...)` | `jsg::Error::new_type_error`, `new_range_error`, `new_error`, `new_operation_error`, ... | ported | `impl_error_constructors!` in `jsg/lib.rs` |
| `JSG_REQUIRE(..., DOMAbortError, ...)`, `jsg::newDOMException()` | `ExceptionType` DOMException names (`AbortError`, `DataCloneError`, ...); `Error::new_dom_exception` for any name | ported | the `DOMException` class is V8's; `jsg::newDOMException()` (`src/workerd/jsg/dom-exception.h`) only creates one, and Rust JSG's shims call it |
| `makeInternalError`, `throwInternalError` | `Error::new_internal_error`, `Lock::throw_internal_error` | ported | |
| `KJ_ASSERT` in a callback | `panic!`: `jsg::catch_panic` throws an internal error and terminates | ported | `jsg/lib.rs` |
| `liftKj` | built into generated callbacks: `Err` thrown, panics caught by `catch_panic`; `capture_throws_as_rejection` for promise-returning members | ported | `jsg/lib.rs` |
| JavaScript exception → tunneled `kj::Exception` (`createTunneledException()`, `throwTunneledException()`) | `Lock::exception_to_kj` | ported | `jsg/lib.rs` |
| Tunneled `kj::Exception` → JavaScript exception (`exceptionToJs()`, `makeInternalError()`) | `From<cxx::KjException> for jsg::Error`; `jsg::TunneledException`, `jsg::try_unwrap_dom_exception` | ported | `jsg/lib.rs` (the `From` impl), `jsg/tunnel.rs` |
| `isTunneledException`, `stripRemoteExceptionPrefix`, `isExceptionFromInputGateBroken`, `addRemoteExceptionPrefixIfTunneled`, `addDurableObjectId`, `maybeAddDurableObjectId` | `jsg::is_tunneled_exception`, `strip_remote_exception_prefix`, `is_exception_from_input_gate_broken`, `add_remote_exception_prefix_if_tunneled`, `add_durable_object_id`, `maybe_add_durable_object_id` | ported | `jsg/exception.rs`; a description is bytes (`cxx::KjException::description_bytes`); annotations keep the exception's type, details and traces through `KjException::set_description` (C++ `setDescription()`) |
| `addRemoteExceptionPrefix`, `annotateBroken`, `annotateOutputGateBroken`, `wrapCapnpRpcException`, `redactInternalRequestError`, `appendInternalErrorContext`, `unwrapJsgException` | none | not ported | C++ JSG's other description rewrites (`src/workerd/jsg/exception.h`) |
| `jsg::Lock::logWarning`, `IoContext::logWarningOnce` | none | not ported | |
| `recursivelyFreeze` | none | not ported | |
| `parseJson`, `serializeJson` | `jsg::json::parse`, `stringify`, `stringify_with_gap` | ported | `jsg/json.rs` |
| `NonModuleScript::compile()`, `compileWasmModule()` | `v8::Script::compile`, `v8::Function::compile`, `v8::WasmModuleObject::compile` | partial | see [Compiling JavaScript and WebAssembly](README.md#compiling-javascript-and-webassembly). `Script::compile` binds the script to the current context at once, where `NonModuleScript` binds it on each run; `WasmModuleObject::compile` takes the caller's `WasmCompileOptions` rather than reading compatibility flags, and starts no compilation observer, where `compileWasmModule()` does both |
| `wrapReturningFunction()` | `v8::Function::new(lock, data, f)` | ported | `jsg/v8.rs`, `impl Function` |
| `v8::Function::New()` with a plain callback | `v8::Function::from_callback` + `jsg::function_callback` | ported | `jsg/v8.rs`, `jsg/scope.rs` |
| `wrapOpaque()`, `unwrapOpaque()` | `wrap_opaque`, `unwrap_opaque` (crate-private) | ported | `jsg/opaque.rs`; carried for you by `jsg::Promise<'s, T>` |
| `FeatureFlags::get(js)` | `Lock::feature_flags()`, which returns the capnp `compatibility_flags::Reader` | ported | `jsg/lib.rs`; `jsg::FeatureFlags` (`jsg/feature_flags.rs`) holds the flags a `Realm` is created with |

## Serialization and async context

| C++ JSG | Rust JSG | Status | Notes |
| --- | --- | --- | --- |
| `jsg::Serializer`, `jsg::Deserializer` | `jsg::ser::serialize`, `serialize_with_options`, `deserialize`, `deserialize_with` | partial | `jsg/ser.rs`, `jsg/ser.c++`; options `version` and `preserve_stack_in_errors` only; no transfer lists, no externals |
| `JSG_SERIALIZABLE` | `jsg::ser::Serializable` + `jsg::ser::Deserializable`, registered with `jsg::ser::register_deserializable` (`register_deserializable_replacing_cpp` behind an autogate) | partial | no externals (RPC and capability-table handlers) |
| `JSG_ONEWAY_SERIALIZABLE` | `jsg::ser::Serializable` only | ported | |
| `AsyncContextFrame::currentRef()`, `AsyncContextFrame::Scope` | `jsg::AsyncContextFrame::current`, `enter`; `jsg::TracedAsyncContextFrame` in fields | ported | `jsg/async_context.rs` |

## IoContext

`IoContextRef` (`src/workerd/io/io-context/lib.rs`) binds C++ `IoContext`. Its methods and their C++
counterparts are listed in
[`src/workerd/io/io-context/AGENTS.md`](../../workerd/io/io-context/AGENTS.md).
