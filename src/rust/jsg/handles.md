# Rust JSG V8 handles

Handle scopes, `Local`, `Global` and `TracedGlobal`, functions from Rust closures, the
conventions of the `v8` module, and async context.

## V8 Handle Types

### `Lock<'s>` and handle scopes

`Lock<'s>` stands for "the isolate is locked and the `HandleScope` `'s` is the innermost open
one". Locks are only handed out as `&'s mut Lock<'s>`, borrowed from the pinned storage of
a `jsg::CallbackScope`, so no handle created through one (`Local<'s, _>`) can outlive the
scope. There is no public constructor; locks come from:

- `#[jsg_method]` / `#[jsg_constructor]` callbacks, one lock per callback. They are built
  with `jsg::function_callback`, which turns a closure that captures nothing into a V8
  function callback without any `unsafe`, as `rusty_v8` does; `#[jsg_property(instance)]`
  accessors likewise with `jsg::getter_callback` / `jsg::setter_callback`, and
  `#[jsg_property(lazy_instance)]` accessors with `jsg::getter_callback`,
- `jsg::modules::add_builtin`, whose callback is a closure that captures nothing, of type
  `for<'s> Fn(&mut Lock<'s>) -> Result<Rc<Exports>, jsg::Error>`; registration wraps its
  result in the caller's scope and derives RTTI from the resource type,
- `v8::Function::new`, whose closure captures nothing and gets a lock per call,
- `jsg::callback_scope!(unsafe let lock, isolate)` for other Rust code that C++ calls with a
  scope already open; the caller vouches for the isolate's state, hence `unsafe`. A panic
  that reaches C++ aborts, so entry points instead pin a `jsg::CallbackScope` and open it
  with `jsg::catch_panic`, which turns a panic into a JS internal error, or, when they return a
  handle to C++, go through `jsg::v8::run_ffi_callback` (see
  [Creating resources from C++](resources.md#creating-resources-from-c)),
- `jsg_test::Harness::run_in_context`.

Code that only needs the isolate to be locked, with no context or scope, takes
`&mut jsg::Isolate`. A `Lock` dereferences to its isolate, and C++ that only locks the
isolate passes it through `unsafe` `jsg::Isolate::from_raw`.

All scopes open on a thread at the same time must belong to one isolate: opening a scope of
another isolate while one is open panics, so a handle is never used with another isolate's
lock. `jsg::allow_scopes_of_another_isolate` (`unsafe`) lifts the rule for code that must open
scopes of a second isolate. Handles that outlive scopes remember their isolate and panic when
used in another: `Global<T>`, `TracedGlobal<T>`, and the JS wrapper of a `jsg::Rc<T>`.

`lock.with_handle_scope(|lock, _| ...)` runs a closure in a new `v8::HandleScope`, which frees the
handles the closure creates when it returns, as a C++ `v8::HandleScope` does at the end of its
block. A loop that creates handles on every iteration, such as one that calls a function many
times, runs its body in one, so that they don't pile up in the callback's scope. The closure gets
the new scope's lock, with which the enclosing scope's handles can still be used: its second
argument, a `jsg::NestedScope<'t, 's>`, tells the compiler that the enclosing scope `'s` outlives
the new one `'t`, as `std::thread::scope`'s `Scope` does. What the closure returns can't hold a
handle of the new scope. A panic in the closure resumes once the scope is closed.

```rust
for _ in 0..calls {
    lock.with_handle_scope(|lock, _| f.call(lock, None, &[]).map(drop))?;
}
```

To return a handle of the new scope, as a C++ `js.withinHandleScope()` callback that returns a
`v8::Local` does, `lock.with_escapable_handle_scope(|lock, scope| ...)` opens a
`v8::EscapableHandleScope` instead. Its closure gets a `jsg::EscapableScope<'t, 's>`, which is
proof of the same bound as `NestedScope`, and whose `escape(local)` turns one `Local<'t, T>` into
a `Local<'s, T>`. `escape` consumes it, since a scope can escape one handle (V8 only
debug-checks a second escape, which in a release build overwrites the first escaped handle), and
the closure can return what it returns in a `Result` or `Option`.

```rust
let object = lock.with_escapable_handle_scope(|lock, scope| -> jsg::Result<_> {
    let object = lock.new_object();
    let value = compute(lock)?;
    object.set(lock, "value", value)?;
    Ok(scope.escape(object))
})?;
```

### `Local<'s, T>`

A `Copy` handle to a V8 value, valid for the scope `'s` it was created in. Every API that
creates a handle takes `&mut Lock<'s>` and returns `Local<'s, _>`; methods that may run
JavaScript take `&mut Lock<'s>` as well, and borrowed views into V8 memory
(`as_slice(&lock)`) borrow the lock, so no JavaScript can run while they are alive.

`T` is a marker type that mirrors the V8 class of the same name: `v8::Value`, `v8::Boolean`,
`v8::Number`, `v8::String`, `v8::Object`, `v8::Function`, `v8::Uint8Array` and so on, all in
`jsg::v8` and nowhere else, so that `v8::String` reads as it does in C++ and never collides with
`std::string::String`. A marker's `Local<T>` methods are named after the methods of its V8 class,
in snake case (`Local<Number>::value()`, `Local<String>::length()`), and a marker has a
constructor where V8 has one (`v8::Number::new(lock, 1.5)`). The markers are defined in `v8.rs`
(promises in `promise.rs`); the comment above `Value` lists the V8 classes that have no marker
yet. Other V8 classes that Rust JSG wraps, such as `v8::BackingStore`, are also only in
`jsg::v8`.

A `Local` is one non-null pointer, laid out like `v8::Local<T>`. It does not record its
isolate; methods that need the isolate take the lock. A handle that may be empty is an
`Option<Local<'s, T>>`, laid out like `v8::MaybeLocal<T>`: for example, the `String`
constructors that take runtime input return `None` for a string longer than
`String::MAX_LENGTH`, which V8 refuses with no exception pending.

A cast to a supertype, such as `Local<Function>` to `Local<Object>` or `Local<Value>`, is a
`From` and costs nothing, whichever supertype it targets. A cast to a subtype is a
`TryFrom`, which checks the value and fails with a `DataError`.

```rust
let str_value = "hello".to_js(lock)?;
let num_value = 42u32.to_js(lock)?;
let global = str_value.to_global(lock);

let name: v8::Local<v8::Name> = v8::Local::<v8::String>::try_from(str_value).unwrap().into();
assert!(v8::Local::<v8::Function>::try_from(str_value).is_err());
```

A method parameter can be a handle of the types that C++ JSG's `v8::Local<T>` parameters
take: `Local<Value>` takes any value, and `Local<String>`, `Local<Object>`,
`Local<Function>`, `Local<BigInt>`, `Local<TypedArray>`, `Local<ArrayBuffer>`,
`Local<ArrayBufferView>`, `Local<WasmModuleObject>` and the typed arrays take a value of exactly
that type, with no coercion, and throw a `TypeError` for any other. `Local<Promise>` takes any
value, as a promise resolved with it.

A `Local<WasmModuleObject>` is a `WebAssembly.Module`. Its `compiled_module()` returns a
`v8::CompiledWasmModule`, which owns the module's compiled code and its `wire_bytes()`, needs no
lock, and can be handed to C++ with `into_ffi()` as a `kj::Own<v8::CompiledWasmModule>`, from
which C++ makes another module object without recompiling. As in C++, RTTI describes the module
as `unknown`; a TypeScript override names it `WebAssembly.Module`.

A `Local<SharedArrayBuffer>` is not a `Local<ArrayBuffer>`, as in V8. `to_vec()` on a
`Local<SharedArrayBuffer>`, `Local<ArrayBuffer>` or `Local<ArrayBufferView>` copies the bytes in
C++, so it never borrows memory that another agent may write. As in V8, a view's `buffer()` may
return a `SharedArrayBuffer` as a `Local<ArrayBuffer>`. The `as_slice()` of an `ArrayBuffer`, an
`ArrayBufferView` or a typed array does borrow, so use it only on a buffer that isn't shared.

### `Global<T>`

A persistent handle that outlives `HandleScope`s, for handles that Rust code owns outside
resources, such as the `Realm`'s resource templates. GC never visits it, so it is strong for as
long as it exists, and a cycle through it is never collected. Opening or cloning it in an isolate
other than the one it was created in panics. It holds its handle inline, with no box: V8 keeps
the address of a handle's slot only while the handle is weak. It is `Send` and `Sync`, since
nothing writes into it through a shared reference.

A `Global` has no `Traced` impl, so it cannot be a field of a `#[jsg_resource]`. A field holds a
`TracedGlobal`, which GC traces; `TracedGlobal::from` turns a `Global` into one.

Dropping a `Global` or a `TracedGlobal` resets its V8 handle, which needs the isolate lock; what
the drop does depends on the state of the isolate, which the `Realm` shares with every persistent
handle of it:

- Under the isolate lock, the handle is reset at once. Hand-written FFI that resets a V8 handle
  directly must hold the lock.
- Without the lock, on any thread, the handle is queued and reset the next time the isolate is
  locked, as C++ JSG's deferred destruction queue does. Until then it keeps its value alive. A
  `Global`'s handle is boxed to be queued.
- Once the isolate is being disposed, the handle is left alone: `v8::Isolate::Dispose` frees
  every handle of the isolate in bulk, and a reset after it would touch freed memory. The
  `Realm` is dropped under the lock, before `Dispose`, and closes the state then.

The queue is emptied from `IsolateBase::applyDeferredActions()`, which `IsolateBase::Lock` calls
whenever it locks the isolate, as workerd and the test harness do. A bare `v8::Locker`, or
relocking after a `v8::Unlocker`, does not empty it; the handles wait for the next
`IsolateBase::Lock`.

### `TracedGlobal<T>`

A persistent handle for a field of a `#[jsg_resource]`, which GC traces so that a cycle through it
can be collected. Opening or cloning it in an isolate other than the one it was created in panics,
and it is dropped like a `Global`. A `TracedGlobal` is `Send`, and not `Sync`: every use takes a
`Lock` of its isolate except dropping it and putting it in a new resource (`jsg::Rc::new` takes the
lock of the resource's isolate, which may be another one), and both leave its handles alone on a
thread that does not hold its isolate lock.

A `TracedGlobal` in traced mode also holds a `v8::TracedReference`, which Rust never resets. A
`TracedGlobal` taken out of its resource is traced by nothing, so the next full GC may free its
node, and nothing tells the `TracedGlobal` that it moved, the way C++ JSG's `jsg::Data` move
constructor re-strengthens its handle. So each GC visit lets go of the old node and makes the strong
handle strong again (`ClearWeak`) before C++ decides afresh whether to install a new node, and a
drop just lets go of it. A detaching visit, which `jsg::Cell::take` and the other ways out of a
`jsg::` cell run, does the same, so a `TracedGlobal` leaves its resource strong. V8 frees nodes that
nothing traces at the next full GC; see `GcVisitor::visit_traced_global` for the cost of this and
how to avoid it.

Bitwise moves are also why a `TracedGlobal` keeps its handles in a box (`Box<GlobalSlot>`). In
traced mode the strong handle is weak, and V8 keeps the address of its slot to null it when the
value dies; the box keeps that address valid however the `TracedGlobal` itself moves. A
`TracedGlobal` leaves a `jsg::` cell strong, and a `std::cell::Cell` or `RefCell` cannot hold one,
so a weak `TracedGlobal` moves only on its way to being dropped (`jsg::Cell::set`) or in the `Drop`
impl of a hand-written type that holds it, which has `&mut self`. The box lives until the strong
handle has been reset. GC can still run after the `Realm` is dropped, so the box of a `TracedGlobal`
dropped then is kept until the isolate is disposed.

A `TracedGlobal` taken out of a `jsg::Cell` with `take(lock)` or `replace(lock, ..)`, or moved
out of a mutably borrowed `jsg::RefCell`, is strong and keeps its value; see [Cells](resources.md#cells).
Tracing skips a `jsg::RefCell` while it is mutably borrowed, which is safe because `borrow_mut`
made everything in it strong.

`TracedGlobal<T>` fields on `#[jsg_resource]` structs participate in GC tracing when visited via `GcVisitor::visit_traced_global`. This enables the garbage collector to detect and collect back-reference cycles — for example, a resource that stores a JS callback which closes over the resource's own JS wrapper:

```rust
#[jsg_resource]
struct EventEmitter {
    // jsg::Cell<Option<_>> for interior mutability: the callback is set after
    // construction, and trace() receives &self.
    on_event: jsg::Cell<Option<jsg::v8::TracedGlobal<jsg::v8::Value>>>,
}

#[jsg_resource]
impl EventEmitter {
    #[jsg_method]
    fn set_callback<'s>(&self, lock: &mut jsg::Lock<'s>, cb: jsg::v8::Local<'s, jsg::v8::Value>) {
        self.on_event.set(Some(cb.to_traced_global(lock)));
    }
}
```

Without tracing, storing a `TracedGlobal` back to the resource's own wrapper creates an unbreakable reference cycle that leaks until the worker is torn down. With `visit_traced_global` tracing (generated automatically by `#[jsg_resource]`), the cycle is collected by the next full GC after all strong Rust `Rc`s are dropped.

### Functions from Rust closures

`v8::Function::new(lock, data, f)` creates a JavaScript function that calls `f` with `data`,
the counterpart of C++ JSG's `Lock::wrapReturningFunction()`. `f` captures nothing; its state
is `data`, which the function owns through a C++ `Wrappable`, as a resource's wrapper owns the
resource. The garbage collector traces `data` (`T: Traced`) through the function and drops it
once the function is unreachable, so the `TracedGlobal`s and `jsg::Rc`s that `data` traces may
lead back to the function. Two things break this:

- A reference that `T::trace` does not visit, such as a `v8::Global` (which has no `Traced`
  impl, but can hide inside a type with a hand-written one). If it can reach the function, the
  cycle is invisible to the garbage collector, and the function and `data` are freed only when
  the isolate is torn down.
- Another owner that the garbage collector also traces. `data` must be the only owner that
  traces what it traces: tracing one `jsg::Rc` from two owners fails an assertion, and a
  `TracedGlobal` traced from two owners can be freed while one of them still uses it. To share
  state, hold a `jsg::Rc` or `jsg::Weak` to the resource that owns it.

```rust
let greet = v8::Function::new(lock, String::from("hello"), |lock, greeting, args| {
    let name = String::from_js(lock, args.get(0))?;
    format!("{greeting}, {name}").to_js(lock)
})?;
```

`f` returns `Result<Local<Value>, jsg::Error>`: an `Err` is thrown, and a panic throws an
internal error and terminates execution, as in a `#[jsg_method]`. While execution is terminating,
or a JavaScript exception is pending, `Function::new` creates nothing and returns a pending error
(see "Errors from JavaScript"), as `call` does; return it to keep the termination or the exception
propagating. As with the functions C++ JSG wraps, the function's `name` is empty, its `length` is
0, and it can be called with `new`.

A function that needs no state can skip the `Wrappable`: `v8::Function::from_callback(lock,
callback)` creates one that V8 calls `callback` for directly, like C++ `v8::Function::New()` with
a plain callback, so a call costs no more than V8's own. Its data is `undefined` and it has no
signature, so `this` can be any value; like a `Function::new` function, its `name` is empty, its
`length` is 0 and it can be called with `new`. It fails as `Function::new` does. Build `callback`
with `jsg::function_callback` from a closure that captures nothing: the closure gets a lock per
call and sets its result with `set_return_value`, and a panic in it throws an internal error and
terminates execution. An `extern "C"` callback also works, but it gets no lock and no panic
handling, so a panic in it aborts the process.

```rust
let second = v8::Function::from_callback(
    lock,
    jsg::function_callback(|_lock, args| {
        let value = args.get(1);
        args.set_return_value(value);
    }),
)?;
```

### Conventions of the `v8` module

The `v8` module takes handles and returns handles. Converting between a Rust value and a
JavaScript value is the job of `FromJS` and `ToJS`, not of a `v8` method.

- A method returns a Rust value only where V8 itself returns a C scalar, or copies memory out
  (`to_vec`, `to_string`). The scalar comes from a typed handle (`value`, `length`, `value_of`,
  `int64_value`, `is_*`, `byte_length`), or from one of V8's own coercions of any value
  (`int32_value`, `uint32_value`, `integer_value`). `Function::call` and `Object::get` return a
  `Local<Value>`; convert it where a Rust value is wanted:

  ```rust
  let result = func.call(lock, None, &[x, y])?;
  let sum = f64::from_js(lock, result)?;
  ```

- A method takes raw Rust data only where V8 takes C data: a constructor's input
  (`String::new_from_str`, `Number::new`, `Integer::new`), an index, a time, and a `&str`
  property key as a convenience (`obj.get(lock, "name")`).
- A method that can run JavaScript, or that needs a context, returns a `Result`, as the
  coercions do; its error is usually pending (see
  [Errors from JavaScript](README.md#errors-from-javascript)). It returns an `Option` only for "absent",
  as `int64_value` does for a `BigInt` that does not fit, or for "V8 refused, with nothing
  pending", as the `String` constructors do for input longer than `String::MAX_LENGTH`. The
  exception is `String::new_from_utf8_literal`, which panics for an overlong literal, as V8's
  `NewFromUtf8Literal` fails a `static_assert`. A method never has an infallible signature over
  a C++ shim that can throw: the shim is declared `Result` in the bridge, or Rust decides before
  calling it, as `String::new_from_utf8` checks the length.
- Naming: `as_*` is free and borrows (`as_slice`, `as_local`); `to_*` costs a copy or an
  allocation (`to_vec`, `to_string`, `to_global`); `value` and `*_value` read a scalar under
  the name V8 gives it (`Local<Number>::value`, `int64_value`, `int32_value`).
- FFI naming: a bridge function that calls a method on an existing handle is named
  `local_<type>_<method>` (`local_array_buffer_byte_length`). One that creates a new value has no
  `local_` prefix: `<type>_<method>` (`array_buffer_new_with_mode`, `backing_store_new_resizable`).
  Some constructors break this (`local_new_number`, `local_new_object`); don't copy them.
- FFI groups: the bridge in `v8.rs` (`mod ffi`), `ffi.h` and `ffi.c++` use matching comment groups
  (`// Local<T>`, `// Local<Array>`, `// Local<TypedArray>`, `// Local<ArrayBufferView>`,
  `// Local<SharedArrayBuffer>`, `// BackingStore`, `// Global<T>`, `// Unwrappers`,
  `// FunctionCallbackInfo`, ...). Put a new FFI function in the right group in all three files,
  and keep related functions in one group.

### Async context

`jsg::AsyncContextFrame::current(lock)` captures the async context frame that is current now,
which carries the values of `AsyncLocalStorage`, and `frame.enter(lock, |lock| ...)` runs a
closure with it current, as C++ JSG's `AsyncContextFrame::currentRef()` and
`AsyncContextFrame::Scope` do. `enter` makes the previous frame current again however the closure
ends, including with an error, while execution is terminating, or by panicking. It opens no handle
scope, so handles created in the closure stay valid after it. A microtask checkpoint run inside the
closure leaves the root frame current after it, as under C++ JSG's `AsyncContextFrame::Scope`.

V8 carries the current frame into promise reactions, those that `Local<Promise>::then` registers
included, so they need nothing more. Code that resumes JavaScript from outside a JavaScript
continuation does: the continuation of async I/O, or a callback that runs later, captures the frame
when the work starts and enters it when it resumes.

The current frame is the isolate's continuation-preserved embedder data: `undefined` for the root
frame (`AsyncContextFrame::root()`, `is_root()`), otherwise the opaque wrapper of a C++
`jsg::AsyncContextFrame`. A captured frame holds that wrapper, which owns the C++ frame, so the
frame and its values live as long as an `AsyncContextFrame` holding it, or as long as the resource
that traces a `TracedAsyncContextFrame` holding it.

As with `Global` and `TracedGlobal`, there are two types:

- `AsyncContextFrame` holds a `Global`, for a frame that Rust holds outside a resource, such as in
  a future passed to async I/O. It is `Send` and `Sync`, and has no `Traced` impl.
- `TracedAsyncContextFrame` holds a `TracedGlobal`, for a resource field or `Function::new` data,
  so that GC collects a cycle through the frame's values. It is `Send`, not `Sync`, and must have
  exactly one owner that GC traces. `TracedAsyncContextFrame::from` converts an
  `AsyncContextFrame`, and `to_async_context_frame(lock)` goes the other way, for example to pass
  a resource's frame to async I/O. Like a `TracedGlobal`, a `TracedAsyncContextFrame` that a
  resource changes after construction lives in a `jsg::Cell` or `jsg::RefCell`, which make it
  strong as it leaves; see [Cells](resources.md#cells).

```rust
let frame = jsg::AsyncContextFrame::current(lock);
// ... later, under another lock:
frame.enter(lock, |lock| callback.call(lock, None, &[]))?;
```
