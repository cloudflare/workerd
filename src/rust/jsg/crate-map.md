# Where things are in Rust JSG

A map of `src/rust/jsg/`, for finding the code behind a topic and the helpers that already exist.
[`cpp-to-rust.md`](cpp-to-rust.md) indexes the same crate by C++ JSG construct instead. Both
follow the code: when you add, move or rename one of the symbols below, update its row.

## By topic

| Topic | File: symbol or section |
| --- | --- |
| Public re-exports | `lib.rs`, the `pub use` list at the top |
| `Error`, `ErrorName`, error constructors | `lib.rs`: `struct Error`, `impl_error_constructors!` |
| `Lock` methods (objects, errors, throw, `try_catch`, termination) | `lib.rs`: `impl<'s> Lock<'s>` |
| `Lock`, `Isolate`, handle scopes, `CallbackScope` | `scope.rs`: `struct Lock`, `with_handle_scope`, `EscapableScope`, `CallbackScope` |
| Raw callbacks (function, getter, setter, wildcard) | `scope.rs`: `function_callback`, `getter_callback`, `setter_callback`, `wildcard_getter_callback`, `wildcard_query_callback` |
| Marker types (`Value`, `String`, `Object`, typed arrays, ...) | `v8.rs`, after `pub mod ffi` |
| `Local<'s, T>` common methods (`is_*`, coercions, `to_global`) | `v8.rs`: `impl<'s, T> Local<'s, T>` |
| Casting between handle types | `v8.rs`: `impl_local_cast!` invocations |
| Strings, `Utf8Value`, `WriteFlags` | `v8.rs`: `impl<'s> Local<'s, String>`, `impl String`, `struct Utf8Value`; `string.rs`: `JsString`, `Wtf8String` |
| Names and symbols | `v8.rs`: `impl Local<'_, Name>`, `impl Symbol` |
| Numbers, integers, `BigInt`, `Date` | `v8.rs`: `impl Number`, `impl Integer`, `impl BigInt`, `impl Date` |
| Objects | `v8.rs`: `impl Object`, `impl<'s> Local<'s, Object>` (`set`, `set_read_only`) |
| Arrays | `v8.rs`: `impl Array`, `impl<'s> Local<'s, Array>` |
| `ArrayBuffer`, views, typed arrays, `BackingStore` | `v8.rs`: `impl ArrayBuffer`, `impl<'s> Local<'s, ArrayBuffer>`, `impl<'s> Local<'s, ArrayBufferView>`, `impl_typed_array!`, `struct BackingStore`; `buffer.rs`: `Bytes`, `BufferSource`, `ToJsTypedArray`, `ToJsArrayBuffer` |
| Functions (closures, plain callbacks, calling) | `v8.rs`: `impl Function` (`new`, `from_callback`, `compile`), `impl<'s> Local<'s, Function>` (`call`); `function.rs`: typed `Function<S>` |
| `Global`, `TracedGlobal` | `v8.rs`: `struct Global`, `struct TracedGlobal` |
| Callback info (`FunctionCallbackInfo`, property callback info) | `v8.rs`: `struct FunctionCallbackInfo`, `struct PropertyCallbackInfo` and siblings |
| Scripts and Wasm | `v8.rs`: `impl Script`, `impl WasmModuleObject`, `struct WasmCompileOptions` |
| Untyped promises and resolvers | `promise.rs`: `Promise`, `PromiseResolver`, `VoidPromise` (exported from `jsg::v8`) |
| Typed promises | `typed_promise.rs`: `Promise<'s, T>`, `PromiseResolver`, `TracedPromise`, `Lock::eval_now` |
| Tunneled exceptions, DOMException names | `tunnel.rs`: `TunneledException`, `try_unwrap_dom_exception` |
| A `kj::Exception`'s description, as C++ JSG reads and annotates it | `exception.rs`: `find_tunneled_error`, `is_tunneled_exception`, `add_remote_exception_prefix_if_tunneled`, `maybe_add_durable_object_id` |
| Conversion traits and the supported-types table | `wrappable.rs`: `FromJS`, `ToJS`, `Traced`, `HoldsNoGcReferences`, `NoGcReferences` (module docs list the main types) |
| GC visits, `WrappableRc` | `v8.rs`: `struct GcVisitor`, `impl WrappableRc` |
| Resources, `Rc`, `Weak`, templates, members | `resource.rs`: `Rc`, `Weak`, `wrap`, `function_template_of`, `is`, `MemberRegistry`, `nested_type` |
| Unwrapping a resource argument through the prototype chain | `v8.rs`: `WrappableRc::from_js_in_prototype_chain`; `resource.rs`: `Rc::try_from_wrapper` for `this` |
| Unions | `oneof.rs`; macro in `../jsg-macros/oneof.rs` |
| Structs (cached names, `DictionaryTemplate`) | `structs.rs`: `StructShape` |
| Serialization | `ser.rs` (`serialize`, `Serializable`, `Serializer`, `Deserializer`); C++ in `ser.c++` |
| RTTI and TypeScript | `rtti.rs`: `TypeInfo`, `Context`, `Type` |
| Heap snapshots | `memory.rs`: `MemoryInfo`, `MemoryRetainer`, `MemoryTracker`, `jsg_memory_retainer!` |
| External memory | `external_memory.rs` |
| Async context | `async_context.rs` |
| JSON | `json.rs`: `jsg::json::parse`, `parse_string`, `stringify`, `stringify_with_gap` |
| Rest parameters | `arguments.rs`: `Arguments<T>` |
| Records (`record<DOMString, V>`) | `dict.rs`: `Dict<V, K>`, `DictKey` |
| State only the isolate lock guards | `lock_guarded.rs`: `LockGuarded` |
| Rust values carried through JavaScript (crate-internal, used by typed promises) | `opaque.rs`: `wrap_opaque`, `unwrap_opaque` |
| Dropping handles without the lock, isolate liveness | `isolate_state.rs`: `IsolateState` |
| Fast API | `fast_api.rs`: `FastApiArg`, `FastApiReturn`, `method`, `static_method` |
| Cells | `cell.rs`: `Cell`, `RefCell` |
| Startup snapshots | `snapshot.rs`: `SnapshotTransfer`, `SnapshotReferences`, `RestoredReferences` |
| Compatibility flags | `feature_flags.rs`: `FeatureFlags` |
| Module registration | `modules.rs`: `add_builtin`, `add_type` |
| C++ shims | `ffi.h` (declarations, grouped by `// Local<T>` and similar headers), `ffi.c++`, `ffi-inl.h`; the CXX bridge is `pub mod ffi` in `v8.rs` |
| C++ JSG uses still allowed in shims | `cpp-jsg-allowlist.txt`, checked by `cpp-jsg-allowlist-test.py` |

## Helpers that already exist

Agents have rewritten each of these. `rg` for the name before writing your own, and follow the
rules under "BEFORE ADDING A HELPER" in [`AGENTS.md`](AGENTS.md).

- JavaScript function from a closure: `v8::Function::new` (with traced data) or
  `v8::Function::from_callback` + `jsg::function_callback` (no state).
- Calling a function: `Local<'s, v8::Function>::call`; typed: `jsg::Function<S>::call`.
- Handle scopes: `Lock::with_handle_scope`, `Lock::with_escapable_handle_scope`.
- Rust to JavaScript and back: `jsg::ToJS`, `jsg::FromJS`.
- `T | null`: `jsg::Nullable<T>`; `T | null | undefined`: `jsg::NullOrUndefined<T>`; lenient
  optional: `jsg::LenientOption<T>`.
- Strings: `jsg::JsString<'s>` (no copy), `jsg::Wtf8String` (C++ `kj::String` behaviour),
  `v8::String::new_from_str`, `v8::Utf8Value`.
- Bytes: `jsg::Bytes`, `jsg::BufferSource` (borrowed, `with_bytes`),
  `ToJsTypedArray::to_js_typed_array`, `ToJsArrayBuffer::to_js_array_buffer`,
  `v8::ArrayBuffer::new_zeroed_with`, `v8::ArrayBuffer::try_new`, `try_to_vec`.
- Errors: `jsg_require!`, `jsg_fail_require!`, `jsg::Error::new_*`, `Lock::try_catch`,
  `Lock::exception_to_kj`, `From<cxx::KjException> for jsg::Error`.
- A `kj::Exception`'s description: `jsg::is_tunneled_exception`,
  `jsg::strip_remote_exception_prefix`, `jsg::add_remote_exception_prefix_if_tunneled`,
  `jsg::maybe_add_durable_object_id`, `cxx::KjException::set_description`.
- Promises: `jsg::Promise::resolved`, `rejected`, `new_with_resolver`, `then`, `catch`,
  `Lock::eval_now`.
- Plain objects: `Lock::new_object`, `v8::Object` with data properties
  (`Object::with_data_properties`), `Local<Object>::keys`, `get_by_name`, `set_read_only`.
- Mutable GC references in a resource: `jsg::Cell`, `jsg::RefCell`.
- A type with nothing to trace: `#[jsg_traced]`; a value held untraced in an `IoOwned`:
  `#[jsg_no_gc_references]`.
- Yielding to the KJ event loop, as C++ `co_await kj::yield()`: `kj_rs::yield_now`; see
  [Yielding to the event loop](../cxx/kj-rs/README.md#yielding-to-the-event-loop).
- Resource wrapper and type checks: `jsg::resource::wrap`, `jsg::resource::is`,
  `jsg::resource::function_template_of`.
- Awaiting KJ I/O or a JavaScript promise from a method: `IoContextRef` (`await_io*`, `await_js*`);
  see [`io-context/AGENTS.md`](../../workerd/io/io-context/AGENTS.md).
