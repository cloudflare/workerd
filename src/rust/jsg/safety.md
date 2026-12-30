# Rust JSG safety rules


Every change to Rust JSG, and to the C++ shims under it, must follow these five rules. Each rule
lists the tests that check it. Reviewers check the rest.

## 1. Don't enter V8 while an exception or a termination is pending

When JavaScript that Rust called throws, V8 leaves the exception pending. Rust returns, and the
exception propagates to the JavaScript that catches it. When V8 terminates a script (for example
because the Worker ran out of CPU time), it throws a special termination exception, which
JavaScript cannot catch. It must reach the C++ code that started the script.

Two things break this:

- Calling a V8 API that takes a `v8::Local<v8::Context>` while an exception or a termination is
  pending: a call, a property read or write, a coercion, `ObjectTemplate::NewInstance`, `Function::New`, `FunctionTemplate::GetFunction`, `Date::New`,
  `ArrayBuffer::Detach` (which uses the current context itself) and the promise APIs. Some of
  these APIs clear the pending exception on entry, a termination included, so it is lost and
  JavaScript runs on as if nothing had happened. Others fail a V8 debug check, and in a release
  build run on with the exception still pending.
- Throwing while execution is terminating. `v8::Isolate::ThrowException` replaces the pending
  termination with the new exception, which JavaScript can catch. The Worker then keeps running.

Creating strings, numbers, BigInts, symbols, plain objects and arrays, typed arrays, error objects
and templates takes no context. It is fine at any time, also while execution is terminating. A
`DOMException` is not an error object in this sense: creating one instantiates a template in the
current context.

How the code keeps the rule:

- Every C++ shim that passes a context to V8 first checks
  `if (exceptionPending(isolate)) return ...;` (`ffi.c++`). While an exception or a termination
  is pending, it calls nothing in V8 and fails, leaving the exception pending. Rust turns that
  into an error for which `Error::is_pending()` is true, as it does when the call itself throws
  (see [Errors from JavaScript](README.md#errors-from-javascript)). So while an exception is pending,
  every operation that would pass a context to V8 fails, even one that wouldn't run JavaScript
  for this value, such as converting a string primitive or wrapping a resource that already has
  a wrapper. A new shim follows the same pattern, or says in a comment why it doesn't need to
  (`local_type_of`).
- "Pending" includes an exception that the innermost `v8::TryCatch` has caught but not yet
  reset, as `v8::Isolate::HasPendingException()` reports it. Inside `Lock::try_catch`, once
  JavaScript has thrown, the closure should return the error rather than go on. C++ code that
  catches with its own `v8::TryCatch` resets it before calling into Rust JSG or running
  JavaScript that might. The `custom-raw-v8-trycatch` clang-tidy check flags every raw
  `v8::TryCatch`; each one has a `NOLINT` comment that says why it is safe. With debug
  assertions, a Rust JSG callback that V8 enters while an exception is pending panics.
- The `isolate_throw_*` shims throw nothing while execution is terminating, so
  `Lock::throw_exception`, `Lock::throw_error`, `Lock::throw_internal_error` and the fast API
  error path are safe. A shim that calls `isolate->ThrowException` itself must check first.
- Don't discard a `jsg::Error` from an operation that can fail with a pending error
  (`Function::call`, `Object::get`, `Object::set`, a coercion, `ToJS::to_js`). It may be the
  termination, or a JavaScript exception that is still pending (see
  [Errors from JavaScript](README.md#errors-from-javascript)). Pass it on with `?` instead of using
  `.ok()`, `unwrap_or`, or `map_err` to a different error. To handle the exception, use
  `Lock::try_catch`.
- To terminate execution from Rust, as C++ `jsg::Lock::terminateExecutionNow()` does, return the
  error `Lock::terminate_execution_now` returns. It delivers the termination before returning,
  so no more JavaScript runs; `Lock::terminate_execution` only requests one.
- An empty result from an FFI shim doesn't always mean termination. It can also mean a stack
  overflow or an ordinary exception. Check `IsExecutionTerminating()`, or catch the exception
  with a `v8::TryCatch` in the shim and decide with `catch_exception()` (`ffi.h`).

Bad: `let name = obj.get(lock, "name").ok();`. If the script is being terminated, the termination
is lost. Fix: `let name = obj.get(lock, "name")?;`.

Tested by: `src/rust/jsg-test/tests/termination.rs` and `pending_exception.rs`, the
termination and pending-exception tests in `src/rust/jsg-test/tests/coercion_safety.rs`,
`function_new.rs` and `resource_callback.rs`, and the termination test in `promise.rs`.

## 2. Keep traced state with its one GC owner

Traced state is a `TracedGlobal`, a `jsg::Rc`, or a type that holds them. It belongs to the one
GC owner that traces it: a resource, or a `Wrappable` such as the data of a function created with
`Function::new` or the value of a typed promise. A typed promise's reaction takes its value out
of the wrapper detached, as a moved C++ `jsg::Ref` is: every `jsg::Rc` and `TracedGlobal` in it is
strong again, with no owner, so the reaction can keep it or put it in another owner (see
`GcVisitor::is_detaching`; `GcVisitor::as_ffi` returns `None` for such a visit, which a `Traced`
impl that visits through it must handle). The `jsg::` cells below detach a value the same way.

- Never put traced state inside an `std::rc::Rc`. A clone of the `Rc` held by a second GC owner
  would trace the same state again. (`std::rc::Rc` isn't `Send`, so it isn't `Traced`; see
  rule 5.) For a `jsg::Rc`, C++ asserts a single owner
  (`Wrappable::visitRef` in `src/workerd/jsg/wrappable.c++`), so the process aborts. For a
  `TracedGlobal`, nothing asserts, but whichever owner traces it last decides whether its handle
  is strong or weak. The value can then be collected while the other owner still uses it. To give
  a callback or another party access to the state, give it a `jsg::Rc` or `jsg::Weak` to the
  resource that owns the state. A method gets one with a `this: jsg::Rc<Self>` parameter; see
  [Reaching the resource from a callback](resources.md#reaching-the-resource-from-a-callback).
- Keep a `jsg::Rc` or a `TracedGlobal` that a resource moves out of a field in a `jsg::Cell` or
  a `jsg::RefCell`, not in a `std::cell::Cell` or `RefCell`. Once GC has visited a `jsg::Rc` in
  a field, the `jsg::Rc` gives up its strong reference and relies on the field's owner to trace
  it; a `TracedGlobal` makes its handle weak the same way. Moved out of the field by a bitwise
  move, the reference is neither strong nor traced, so GC can collect the resource's JavaScript
  wrapper, or the `TracedGlobal`'s value, while Rust still holds it. The resource then gets a
  new wrapper the next time it reaches JavaScript, and nothing traces the `TracedGlobal`s it
  holds, so they can lose their values. C++ `jsg::Ref` doesn't have this problem because its
  move constructor makes the reference strong again, but Rust has no hook on moves.
  `jsg::Cell::take`, `jsg::Cell::replace` and `jsg::RefCell::borrow_mut` detach everything in
  the cell before it can leave, which makes it strong; see [Cells](resources.md#cells). A resource is
  reached only through `&self`, so a cell is the only way to move a reference out of a field,
  and the std cells are `Traced` only for types that hold no GC references
  (`jsg::HoldsNoGcReferences`). The exception is `Drop`, which has `&mut self`, so a type that
  holds GC references must not implement `Drop`. The macros enforce this: a `#[jsg_resource]`
  that implements `Drop` doesn't compile unless every field's type is
  `jsg::HoldsNoGcReferences`, and a `#[jsg_struct]` or `#[jsg_oneof]` can't implement `Drop` at
  all. Rust has no negative trait bounds, so nothing stops a hand-written type that holds a
  `jsg::Rc` or a `TracedGlobal` from implementing `Drop`; reviewers check those. See
  [#7976](https://github.com/cloudflare/workerd/issues/7976).
- Don't put a `jsg::v8::Global` in anything GC traces. A `Global` is always strong, so if it
  points back at its owner (for example function data that holds the function itself), neither
  is ever collected. Use a `TracedGlobal`. The compiler rejects a `Global` field in a resource,
  but not inside a type with a hand-written `impl Traced`, so check those by hand.

Bad: two `Function::new` callbacks whose data are clones of one `std::rc::Rc<State>`, where
`State` holds a `TracedGlobal`, which doesn't compile. Fix: a resource holds `State`, and each
callback holds a `jsg::Rc` or `jsg::Weak` to that resource.

Bad: `pending: Cell<Option<jsg::Rc<Task>>>` or
`callback: Cell<Option<TracedGlobal<Value>>>`, which don't compile. Fix:
`pending: jsg::Cell<Option<jsg::Rc<Task>>>`, taken out with `self.pending.take(lock)`.

Bad: a `#[jsg_resource]` that holds a `jsg::Rc` and implements `Drop`, which doesn't compile.
Fix: move the cleanup into a field type that holds no GC references and give that type the
`Drop` impl.

Tested by: the `global-is-not-traced` compile test, for a `Global` field in a resource, the
`gc-reference-in-std-cell-is-not-traced` compile test, for a `jsg::Rc` or a `TracedGlobal` in a
std cell, and the `resource-with-gc-references-has-no-drop`, `jsg-struct-has-no-drop` and
`jsg-oneof-has-no-drop` compile tests, for a `Drop` impl on a type the macros generate code for.
No test checks a hand-written `impl Traced` that shares traced state some other way or reaches it
through another kind of cell, a std cell included, a hand-written `impl NoGcReferences` on a
type that holds a GC reference, or a `Drop` impl of a hand-written type that holds GC
references; reviewers check those.

## 3. Don't build on C++ JSG

C++ JSG will be removed, so Rust JSG must not depend on it. New code in the C++ shims in
`src/rust/jsg` calls V8 directly (`v8::TryCatch`, `v8::MaybeLocal`, `isolate->ThrowException`) and
leaves decisions to Rust. Some existing shims still use C++ JSG. Those uses are listed in the
allowlist described below, and are to be removed. The one exception is `throwPendingToRun()` in
`src/workerd/io/io-context/ffi.c++`, which throws `JsExceptionThrown` to pass an exception or a
termination that Rust left pending to `IoContext::run()`, which learns of them no other way. Only
Rust code that `run()` itself runs reaches it: the callback of `io_context_await_io_and_run()` and
the function of a `ReentryCallback`. Don't add another throw, or another caller that `run()`
doesn't run.

Don't add C++ JSG to the shims. This includes `jsg::Lock` (including `Lock::from` and
`IoContext::getCurrentLock()`),
`JSG_TRY`/`JSG_CATCH`/`tryCatch`, `jsg::check`/`JsExceptionThrown`, `createTunneledException`,
`makeInternalError`, `jsg::throw*`, `jsg::Data`/`jsg::Value`/`JsValue`/`JsRef`/`V8Ref`,
`jsg::Ref`/`jsg::Promise`/`jsg::Function`/`jsg::Object`, `JSG_REQUIRE`/`JSG_ASSERT` and `liftKj`.
`CONSTRUCTS` in `cpp-jsg-allowlist-test.py` has the full list. Using `Wrappable`,
`GcVisitor`, `IsolateBase` (with the `ExternalMemoryTarget` it owns and its
`ExternalMemoryAdjustment`s, which go with it when C++ JSG is removed) or the module registries is
fine for now, since Rust JSG still shares them with C++ JSG. So are thin calls into
`src/workerd/io`; the serialization hooks in `workerd/jsg/ser.h` (`writeApiObject`,
`readApiObject`, `readHostObjectWithoutJs`, `newDataCloneError` and `tryGetBootstrapExports`), through which workerd's API objects and DOMExceptions serialize, since
their serializers are written against C++ JSG, and the deserializer finds classes implemented in
JavaScript among the bootstrap's modules; `newDOMException` and `tryGetDOMExceptionNameAndMessage`
in `workerd/jsg/dom-exception.h`, through which Rust creates and reads DOMExceptions without
depending on how DOMException is implemented; and `toDetailString` in `workerd/jsg/jsg.h`, through
which Rust describes a value as `kj::str()` of a handle does. These hooks take and return only V8 and KJ types.

The one exception is `src/rust/jsg-cpp`, the interop between Rust JSG and C++ JSG, which exists
because C++ APIs and Rust APIs have to take, return and hold each other's resources until C++ JSG
is gone, and because the module registries resolve modules only for a `jsg::Lock`. Its shims
(`jsg-cpp.h` and `ffi.c++`) form the interop tier of the allowlist, and may use `jsg::Lock`,
`jsg::Ref`/`jsg::Optional`/`jsg::Object`, `jsg::V8Ref`, `JsExceptionThrown` and
`jsg::throwInternalError`: what holding, wrapping and unwrapping a C++ resource through the
isolate's `TypeHandler`s, resolving a built-in module with `jsg::Lock::resolveInternalModule()`
(`jsg_cpp::resolve_internal_module`) and turning a C++ exception into a pending JavaScript one
take. Even there, `JSG_TRY`/`tryCatch`, `createTunneledException`, `makeInternalError`,
`jsg::check`, `liftKj`, `JSG_REQUIRE`, the other `jsg::throw*` functions
(`throwTunneledException` included), JavaScript value handles (`jsg::Data`, `jsg::Value`,
`JsValue`, `JsRef`, `JsObject`, ...) and `jsg::Promise`/`jsg::Function`/`jsg::Sequence` are not
allowed, except for one `jsg::JsObject` in `ffi.c++` that the allowlist counts: the module
namespace that `resolveInternalModule()` returns, which the shim turns into a V8 handle before
returning it. The containment is:

- Only files with an `interop` line in the allowlist are in the tier, and the test rejects an
  `interop` line for a file outside `src/rust/jsg-cpp`.
- Other shims must not use `jsg_cpp` (the test counts it as a construct), so `src/rust/jsg`
  cannot reach C++ JSG through it. Bazel enforces the direction too: `jsg-cpp` depends on `jsg`.
- The per-type and per-method shims that instantiate `jsg-cpp.h` for a C++ class live with the
  class, as C++ API code, not in a Rust JSG crate. They are not Rust JSG shims, so the allowlist
  does not check them, and they use C++ JSG freely, as the class does. Porting an API to Rust
  therefore moves C++ JSG use into these shims rather than removing it; it goes away with the C++
  classes the shims bind.

`cpp-jsg-allowlist-checker-test.py` tests what the tier admits and rejects.

Bad: a shim that wraps a V8 call in `JSG_TRY(js) { ... } JSG_CATCH(error) {
kj::throwException(createTunneledException(...)); }`. Fix: catch with a `v8::TryCatch` in the
shim, return the exception through a `MaybeLocal` out-parameter, and build the `Error` in Rust.

Tested by: `//src/rust/jsg:cpp-jsg-allowlist-test`. It counts these names in each shim file and
compares the counts with `src/rust/jsg/cpp-jsg-allowlist.txt`, which lists the uses that exist
today. A new use fails the test. When you remove a use, lower its count in the allowlist. The
test only checks the files in `CPP_SHIMS` in `src/rust/jsg/BUILD.bazel`, which lists every `.c++`
and `.h` file in `src/rust/jsg`. To check a shim file in another package, export it with
`exports_files` and add it to `CPP_SHIMS`.

## 4. Handles and locks stay in their scope

- A `Local<'s, T>` must not outlive the `Lock<'s>` it came from. A `Lock<'s>`, or anything else
  with the `'s` lifetime, must not be stored, outlive the callback, or be used inside a nested
  callback or a later request.
- A future passed to async I/O, and the callback that runs when it completes, must be
  `'static`, because they run after the current callback has returned.
- Use a `Global` for a handle that Rust holds outside a resource, and a `TracedGlobal` for a
  resource field. Both can be dropped without the lock, and after the isolate is gone.
- A method's `&self` lasts for the call: the wrapper the method was called on keeps the resource
  alive only until the method returns. A method that keeps its resource takes
  `this: jsg::Rc<Self>`.

Tested by: the compile tests in `src/rust/jsg-compile-tests` (`local-*`, `lock-*`, `callback-*`,
`global-*`, `traced-global-*`, `method-receiver-cannot-escape`) and
`src/workerd/io/io-context/compile-tests` (`await-io-and-run-*`), and the drop tests in
`src/rust/jsg-test/tests/global.rs`, `traced_global_lifetime.rs` and `gc.rs`.

## 5. State guarded by the isolate lock is `Send`

This rule prevents data races: two threads using the same non-`Sync` state at once, at least one
of them writing. Rust JSG shares state with no synchronization of its own: the reference counts
of a `jsg::Rc` and of its `Wrappable`, and the `Cell`s and `RefCell`s of resources. Only the
isolate lock keeps two threads from using that state at once.

The isolate lock is a mutex over what the isolate's references reach: resources, the data of
functions created with `Function::new`, and reaction data, including the values of typed
promises. As with a `std::sync::Mutex`:

- One thread uses the state at a time. Code reaches it only through a `&Lock` of its isolate,
  and holding one proves that this thread holds that isolate's lock:
  - `Lock` is neither `Send` nor `Sync`, so no other thread can have it.
  - Every operation that reaches the state checks, in every build, that the lock is of the
    state's isolate, and panics otherwise. Holding one isolate's lock excludes no thread from
    another's, so this check is what makes the lock the right one, not a debugging aid.
  - Nothing in workerd releases the isolate lock while a `Lock` exists; there is no
    `v8::Unlocker`.
  - GC, which reads the state through `Traced::trace`, runs on the thread that holds the lock
    (`--single-threaded-gc` in `src/workerd/jsg/setup.c++`).
- The lock passes between threads, so state that one thread creates, another uses or drops.
- A thread that holds the lock can move a value out of the state (`jsg::Cell::take`, the value
  a typed promise passes to its reaction) and keep it after it releases the lock: send it to
  another thread, or give it to a future polled without the lock.

The last two are what `Send` means. So, as `Mutex<T>` is `Sync` only for `T: Send`, the state is
sound when every value in it is `Send`. It need not be `Sync`, since no two threads hold
references to it at once: the `&R` that `jsg::Rc::get` returns lasts no longer than the lock's
brand `'s`, and can reach another thread only if `R` is `Sync`.

A value that isn't `Send` races in one of these ways:

- It shares ownership without atomics. A resource holds an `std::rc::Rc<Cell<u32>>`; a thread
  that holds the lock clones it and keeps the clone where the lock doesn't guard it, such as in a
  `thread_local!` or a task on its event loop. The next thread to take the lock clones, drops or
  writes through the field while the first uses its clone. `Arc<RefCell<_>>` races the same way,
  through the `RefCell`.
- It is bound to a thread or an event loop. A bare `KjOwn` of a C++ `SpanBuilder` holds a
  `kj::Rc` shared with other objects on its `IoContext`'s event loop. Another thread that drops
  it, holding the isolate lock, changes that count while the loop's thread may too.
- It reaches the guarded state without the lock. If a `jsg::Rc` could be dereferenced or cloned
  without one, a thread that holds the `Rc` but not the lock could read the resource or change
  its counts while the lock's holder does.

How the code keeps the rule:

- `Traced` requires `Send`, and the state holds only `Traced` types: `#[jsg_resource]`,
  `#[jsg_struct]` and `#[jsg_oneof]` trace every field, and `Function::new` and typed promises
  require `Traced` data and values. So the compiler rejects state that isn't `Send`. State a
  resource shares with a future or another thread goes through an `Arc` of `Send + Sync` data,
  such as `Arc<Mutex<_>>`.
- `jsg::Rc`, `jsg::Weak` and `jsg_cpp::Ref` are `Send`, though their counts aren't atomic, since
  they touch their counts and their resource only under the lock of its isolate:
  - Every operation but dropping that reaches the resource or a count takes a `&Lock` (`get`,
    `clone`, `downgrade`, `upgrade`, `is_alive`, `to_js`, `attach_to_this`, and `as_cpp` for a
    `jsg_cpp::Ref`), and panics for another isolate's, or once the isolate's `Realm` is dropped.
  - GC and detaching visits change a reference only under its isolate's lock. A detaching visit
    (`jsg::Cell::take`, for example) under another isolate's lock panics. A GC visit on behalf of
    another isolate leaves the reference as it is, so a reference that one isolate's resource
    holds to another's leaks rather than racing; debug builds assert against it. See
    `GcVisitor::visit_rc` and `LockGuarded::get_for_visit`.
  - A heap snapshot, which runs under its isolate's lock, reports a reference only when it is of
    that isolate (`MemoryTracker::can_track_object_of`, `LockGuarded::get_for_memory_info`).
  - A drop under the lock releases at once, even while the isolate is torn down. A drop
    without it queues the release, under a mutex and without touching a count, for the next
    lock; once the isolate is disposed, one thread at a time releases what is queued. See
    [Dropping references](resources.md#dropping-references).
  - Equality, ordering and hashing use only the address, and `Debug` only the type.
  - `R: Send`, since the resource is dropped by whichever thread releases its last reference.
  - Nothing else reaches the counts: `v8::WrappableRc`, whose `Clone` and `Drop` change the
    `Wrappable`'s count, is private to `jsg`, and so is the `jsg_cpp` bridge.
- A crate outside `jsg` that holds a value only the isolate lock guards, such as the C++
  `jsg::Ref` in a `jsg_cpp::Ref`, keeps it in a `jsg::LockGuarded`. It lends the value only under
  a lock of its isolate, checked as for a `jsg::Rc`, and drops it as a `jsg::Rc` drops its parts,
  rather than as C++ would: C++ destroys an object that has no wrapper at once, with or without
  the lock.
  Its constructor is `unsafe`: the value must be bound to no thread but through the lock.
- A C++ object that a resource holds is `Send` only by an `unsafe impl` that says why the object
  belongs to no thread, as for `ffi::InspectorSession` (`src/rust/api/inspector.rs`) and
  `IoOwnedObject` (`src/workerd/io/io-context/ffi.rs`).
- A KJ I/O object belongs to its event loop, so a resource holds one only through an `IoOwned`
  (`src/workerd/io/io-context/lib.rs`). As for a C++ JSG object, destroying a resource that holds
  one otherwise aborts the process, whichever thread destroys it: the C++ `Wrappable` that owns
  a resource drops it under `kj::DisallowAsyncDestructorsScope` (`ffi.c++`).

`Traced` is a safe trait: a hand-written `impl Traced` can't cause a data race, since the type
must be `Send`. Its other duties, visiting every GC reference, following rule 2 and changing
nothing but through the visitor, aren't about memory safety, and breaking them leaks, panics or
aborts:

- A `jsg::Rc` or `TracedGlobal` that `trace` doesn't visit stays strong, which leaks its target.
- A `jsg::Rc` that two owners visit aborts in `Wrappable::visitRef`.
- A `TracedGlobal` that two owners visit can have its value collected while one still uses it.
  V8 then empties the handle, and `as_local` panics.
- A `Global` in traced state leaks any cycle through it.
- A write during a visit into a cell it reads panics: a `jsg::Cell` refuses writes on the thread
  while a visit or a heap snapshot reads one in place, a `jsg::RefCell` is borrowed while it is
  visited, and a std `Cell` or `RefCell`, which holds no GC references, is not read at all.
- A panic in `trace` aborts the process, since `trace` runs inside V8's GC, whose frames can't
  be unwound (`wrappable_invoke_trace` in `v8.rs`).

Bad: a resource field `counter: std::rc::Rc<Cell<u32>>` cloned into a future, which doesn't
compile. Fix: an `Arc<AtomicU32>`, or read the counter under the lock in the callback that runs
when the future completes.

Tested by: the `rc-needs-the-lock`, `lock-is-not-send`, `lock-is-not-sync`,
`traced-requires-send` and `ok-send-resource-state` compile tests in `src/rust/jsg-compile-tests`;
`await-io-future-cannot-borrow-a-resource` and `span-is-not-traced` in
`src/workerd/io/io-context/compile-tests`; the `wrappable-rc-is-private` and
`cpp-ref-bridge-is-private` compile tests; and the tests of operations in another isolate, and of
drops without the lock, in `src/rust/jsg-test/tests/isolates.rs` and `cpp_interop.rs`. No test checks an `unsafe impl Send`;
reviewers check those.
