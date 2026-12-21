// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::pin::Pin;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;

use jsg::FromJS;
use jsg::feature_flags::compatibility_flags;
use jsg::v8;
use kj_rs::KjOwn;

pub mod cpp_interop;
#[cfg(test)]
mod tests;

#[cxx::bridge(namespace = "workerd::rust::jsg_test")]
mod ffi {
    #[namespace = "workerd::rust::jsg"]
    unsafe extern "C++" {
        include!("workerd/rust/jsg/ffi.h");
        type Isolate = jsg::v8::ffi::Isolate;
        type Local = jsg::v8::ffi::Local;
        type MaybeLocal = jsg::v8::ffi::MaybeLocal;
        type ModuleRegistry = jsg::v8::ffi::ModuleRegistry;
        type CompiledWasmModule = jsg::v8::ffi::CompiledWasmModule;
    }

    #[derive(Debug, Clone, Copy)]
    struct EvalResult {
        success: bool,
        /// The completion value, or the exception if `success` is false; empty if evaluation
        /// failed without one.
        value: MaybeLocal,
    }

    enum GcType {
        /// Full (major) GC — collects both young and old generations, plus cppgc heap.
        Full = 0,
        /// Minor (scavenge) GC — collects only the young generation.
        Minor = 1,
    }

    /// Whether resource methods get V8 Fast API callbacks.
    enum FastApi {
        Disabled = 0,
        Enabled = 1,
    }

    unsafe extern "C++" {
        include!("workerd/rust/jsg-test/ffi.h");
        type TestHarness;
        type EvalContext;

        pub unsafe fn create_test_harness(
            flags: &[u8],
            fast_api: FastApi,
        ) -> Result<KjOwn<TestHarness>>;

        /// See [`crate::describe_registered_types`].
        fn describe_registered_types(
            flags: &[u8],
            register_types: fn(Pin<&mut ModuleRegistry>),
        ) -> Vec<u8>;

        /// See [`crate::snapshot_round_trip`].
        pub unsafe fn snapshot_round_trip(
            flags: &[u8],
            top_level_data: usize,
            top_level: unsafe fn(usize, *mut Isolate, Pin<&mut EvalContext>),
            restored_data: usize,
            restored: unsafe fn(usize, *mut Isolate, Pin<&mut EvalContext>),
        ) -> String;
        pub unsafe fn run_in_context(
            self: &TestHarness,
            data: usize, /* callback */
            callback: unsafe fn(usize /* callback */, *mut Isolate, Pin<&mut EvalContext>),
        );

        /// Drops the realm, then calls `callback` and runs a full GC, under the isolate lock.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub unsafe fn drop_realm_then_gc(
            self: &TestHarness,
            data: usize, /* callback */
            callback: unsafe fn(usize /* callback */),
        );

        /// Takes the realm's cached templates and resets them, as the snapshot pipeline does.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub unsafe fn take_realm_templates(self: &TestHarness);

        pub unsafe fn eval(
            self: &EvalContext,
            code: &str,
            resource_name: KjMaybe<&str>,
        ) -> EvalResult;
        /// Catches an exception with a `v8::TryCatch`, then evaluates `code` without resetting
        /// it. See `eval_with_caught_exception` in `ffi.h`.
        #[expect(clippy::allow_attributes)] // Only used with debug assertions
        #[allow(dead_code)]
        pub unsafe fn eval_with_caught_exception(self: &EvalContext, code: &str) -> EvalResult;
        pub unsafe fn set_global(self: &EvalContext, name: &str, value: Local);
        /// Makes `exports` the exports of the loaded bootstrap module named `specifier`. See
        /// `set_bootstrap_module` in `ffi.h`.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub unsafe fn set_bootstrap_module(self: &EvalContext, specifier: &str, exports: Local);
        /// Has `register_modules` add builtin modules, then calls the callback of the one named
        /// `specifier`, as importing it does. See `call_builtin_module` in `ffi.h`.
        pub unsafe fn call_builtin_module(
            self: &EvalContext,
            register_modules: fn(Pin<&mut ModuleRegistry>),
            specifier: &str,
        ) -> Result<EvalResult>;

        /// Triggers garbage collection for testing purposes.
        /// Note: For GC to actually collect objects, they must not be reachable from the
        /// current HandleScope.
        #[expect(clippy::allow_attributes)] // Only used in tests, but #[expect(dead_code)] fails during test builds
        #[allow(dead_code)]
        pub unsafe fn request_gc(isolate: *mut Isolate, gc_type: GcType);
        /// Requests a termination and runs JavaScript until V8 delivers it, so that the
        /// termination exception is pending on return. See `terminate_and_deliver` in `ffi.h`.
        pub unsafe fn terminate_and_deliver(isolate: *mut Isolate);

        /// Runs the isolate's pending microtasks.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub unsafe fn run_microtasks(isolate: *mut Isolate);

        /// Calls `callback` with the isolate unlocked (`v8::Unlocker`), then locks it again.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub unsafe fn run_unlocked(
            isolate: *mut Isolate,
            data: usize, /* callback */
            callback: unsafe fn(usize /* callback */),
        );

        /// Calls `callback` with KJ logging at every severity and returns what it logged, each
        /// as `"<severity>: <text>"`. See `capture_kj_logs` in `ffi.h`.
        pub unsafe fn capture_kj_logs(
            data: usize, /* callback */
            callback: unsafe fn(usize /* callback */),
        ) -> Vec<String>;

        /// Fails with a `FAILED` KJ exception with `description`.
        pub fn fail_with_kj_exception(description: &str) -> Result<()>;

        /// C++ JSG's functions for the description of a failure, which Rust JSG reimplements.
        /// See `ffi.h`.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub fn cpp_is_tunneled_exception(description: &[u8]) -> bool;
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub fn cpp_strip_remote_exception_prefix(description: &[u8]) -> Vec<u8>;
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub fn cpp_is_exception_from_input_gate_broken(description: &[u8]) -> bool;
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub fn cpp_add_remote_exception_prefix_if_tunneled(exception: KjException) -> KjException;
        /// C++ `jsg::maybeAddDurableObjectId()`, with `durable_object_id` if `has_id`.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub fn cpp_maybe_add_durable_object_id(
            exception: KjException,
            has_id: bool,
            durable_object_id: &str,
        ) -> KjException;
        /// C++ `jsg::getDurableObjectId()` of `exception`, or an empty string for none. Fails if
        /// the id isn't UTF-8.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub fn cpp_durable_object_id(exception: KjException) -> Result<String>;

        /// `v8::HeapStatistics::used_global_handles_size()`: the bytes of the isolate's
        /// global and traced handle nodes in use.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub unsafe fn used_global_handles_size(isolate: *mut Isolate) -> usize;

        /// `v8::HandleScope::NumberOfHandles()`: the local handles alive in the isolate's
        /// handle scopes.
        pub unsafe fn number_of_handles(isolate: *mut Isolate) -> i32;

        /// The external memory that embedders have attributed to the isolate; see
        /// `external_memory` in `ffi.h`.
        pub unsafe fn external_memory(isolate: *mut Isolate) -> i64;

        /// Takes a heap snapshot of the isolate, which includes what `jsg::MemoryTracker`
        /// reports, and returns it serialized as JSON.
        pub unsafe fn take_heap_snapshot(isolate: *mut Isolate) -> Result<String>;

        /// `sizeof` the C++ `Wrappable` of a Rust resource, which its heap snapshot node counts.
        pub fn rust_wrappable_size() -> usize;

        /// A KJ async object, as KJ I/O objects are.
        type TestAsyncObject;

        /// Returns a new `TestAsyncObject`.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub fn new_test_async_object() -> KjOwn<TestAsyncObject>;

        /// Installs KJ's crash and `std::terminate()` handlers so an unhandled `kj::Exception`
        /// prints its description to stderr before exiting.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub fn print_stack_trace_on_crash();

        /// Creates the wrapper of a C++ `Wrappable`, whose `CppHeap` pointer has a C++ tag.
        /// Used to test that Rust unwrap rejects the wrappers of C++ objects.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub unsafe fn create_cpp_wrapped_object(isolate: *mut Isolate) -> Local;

        /// Calls a function that C++ JSG wrapped and returns whether
        /// `jsg::v8::ffi::fci_get_data_wrappable` finds a Rust Wrappable in its data.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub unsafe fn cpp_wrapped_function_data_is_rust_wrappable(isolate: *mut Isolate) -> bool;

        /// Returns an empty `v8::MaybeLocal`.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub fn empty_maybe_local() -> MaybeLocal;

        /// Returns whether C++ sees `value` as an empty `v8::MaybeLocal`.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub fn cpp_sees_empty_maybe_local(value: MaybeLocal) -> bool;

        /// Serializes `value` into `result` with C++ JSG's `jsg::Serializer`. Returns false if
        /// serialization throws, leaving the exception pending.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub unsafe fn cpp_serialize(
            isolate: *mut Isolate,
            value: Local,
            result: &mut Vec<u8>,
        ) -> Result<bool>;

        /// Serializes `value` as `cpp_serialize` does, with an `ExternalHandler` that serializes
        /// every function and Proxy as an external, as the RPC one does.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub unsafe fn cpp_serialize_with_external_handler(
            isolate: *mut Isolate,
            value: Local,
            result: &mut Vec<u8>,
        ) -> Result<bool>;

        /// Deserializes `data` with C++ JSG's `jsg::Deserializer`. Returns none if
        /// deserialization throws, leaving the exception pending, which is a JavaScript exception
        /// even where C++ JSG throws a KJ exception, as a JSG method's glue makes it one.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub unsafe fn cpp_deserialize(isolate: *mut Isolate, data: &[u8]) -> Result<MaybeLocal>;

        /// The serialization tags that C++ JSG reads itself, as `rpc::SerializationTag` numbers
        /// them.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub fn cpp_reserved_serialization_tags() -> Vec<u32>;

        /// Fails with the KJ exception C++ JSG's `jsg::Lock::exceptionToKj()` creates for
        /// `value`, or returns false if creating it threw, leaving the exception pending.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub unsafe fn cpp_exception_to_kj(isolate: *mut Isolate, value: Local) -> Result<bool>;

        /// Converts `exception` to a `kj::Exception` and back, as C++ JSG does with
        /// `jsg::Lock::exceptionToKj()` and `jsg::Lock::exceptionToJsValue()`. Fails if
        /// converting it throws, leaving that exception pending.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub unsafe fn cpp_tunnel_exception(isolate: *mut Isolate, exception: Local) -> MaybeLocal;

        /// The key of the V8 private property `name`, as the per-isolate bootstrap gives it to
        /// JavaScript.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub unsafe fn private_symbol(isolate: *mut Isolate, name: &str) -> Result<Local>;

        /// Disallows JavaScript execution as JSG code sees it, or allows it again. Fails if it
        /// allows it more often than it disallowed it.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub unsafe fn set_javascript_execution_disallowed(
            isolate: *mut Isolate,
            disallowed: bool,
        ) -> Result<()>;

        /// Allows or disallows dynamic code evaluation, WebAssembly compilation included.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub unsafe fn set_allow_eval(isolate: *mut Isolate, allow: bool);

        /// Makes a `WebAssembly.Module` from `module` without recompiling it, as C++ code
        /// that the module is handed to does. Fails if V8 creates none.
        #[expect(clippy::allow_attributes)]
        #[allow(dead_code)]
        pub unsafe fn wasm_module_object_from_compiled_module(
            isolate: *mut Isolate,
            module: KjOwn<CompiledWasmModule>,
        ) -> Result<Local>;

        /// Returns whether `a` and `b` belong to the same `v8::IsolateGroup`.
        pub unsafe fn isolates_share_group(a: *mut Isolate, b: *mut Isolate) -> bool;

        /// Configures the process's autogates to exactly `names`, each in kebab-case without
        /// the `workerd-autogate-` prefix, whatever `WORKERD_ALL_AUTOGATES` says. See
        /// `set_autogates`.
        pub fn set_autogates_for_test(names: &[&str]);
        /// Deinitializes the configuration that `set_autogates_for_test` made, so that the
        /// gates follow `WORKERD_ALL_AUTOGATES` again.
        pub fn deinit_autogates_for_test();

        /// Holds a value the way C++ code holds one that Rust created: calls `create`, keeps
        /// its result only in a `v8::Global` while a full GC runs, and calls `check` with it.
        /// Then resets the `Global` and runs a full GC again. See `hold_across_gc` in `ffi.h`.
        pub unsafe fn hold_across_gc(
            isolate: *mut Isolate,
            create: unsafe fn(*mut Isolate) -> MaybeLocal,
            check: unsafe fn(*mut Isolate, Local),
        );

        /// Calls `callback` in a new C++ `jsg::AsyncContextFrame` that stores `value` under the
        /// tests' storage key, as `AsyncLocalStorage.run()` does.
        pub unsafe fn run_in_async_context(
            isolate: *mut Isolate,
            value: Local,
            data: usize, /* callback */
            callback: unsafe fn(usize /* callback */),
        );

        /// The value the current async context frame stores under the tests' storage key, or
        /// empty if it stores none.
        pub unsafe fn async_context_value(isolate: *mut Isolate) -> MaybeLocal;

        /// Whether C++ `jsg::AsyncContextFrame::current()` finds no frame.
        pub unsafe fn cpp_sees_root_frame(isolate: *mut Isolate) -> bool;

        /// Sets `buffer`'s V8 detach key to `key`, so detaching without a matching key fails.
        pub unsafe fn set_array_buffer_detach_key(buffer: Local, key: Local);
    }
}

#[expect(
    unsafe_code,
    reason = "lets a test resource hold a KJ async object, as a resource must not"
)]
// SAFETY: a `TestAsyncObject` holds no state, so destroying it on any thread touches nothing of
// another's.
unsafe impl Send for ffi::TestAsyncObject {}

pub struct Harness(KjOwn<ffi::TestHarness>);

/// A canonical `CompatibilityFlags` message that `set_flags` filled in.
fn flags_words(set_flags: impl FnOnce(compatibility_flags::Builder<'_>)) -> Vec<capnp::Word> {
    let mut message = capnp::message::Builder::new_default();
    set_flags(message.init_root::<compatibility_flags::Builder<'_>>());
    message
        .into_reader()
        .canonicalize()
        .expect("canonicalizing a freshly built message cannot fail")
}

/// A callback that a harness runs in a context, and the panic it raised.
struct ContextCall<F> {
    callback: Option<F>,
    panic: Option<Box<dyn std::any::Any + Send>>,
}

impl<F> ContextCall<F>
where
    F: for<'s> FnOnce(&mut jsg::Lock<'s>, &mut EvalContext<'_>) -> Result<(), jsg::Error>,
{
    fn new(callback: F) -> Self {
        Self {
            callback: Some(callback),
            panic: None,
        }
    }

    /// Runs the callback for C++, which passes the address of a `ContextCall<F>` as `data`.
    #[expect(clippy::needless_pass_by_value)]
    fn trampoline(
        data: usize,
        isolate: *mut v8::ffi::Isolate,
        context: Pin<&mut ffi::EvalContext>,
    ) {
        // SAFETY: C++ passes back the address of the `ContextCall<F>` it was given.
        let call = unsafe { &mut *(data as *mut Self) };
        let Some(callback) = call.callback.take() else {
            return;
        };
        let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
            let mut eval_context = EvalContext { inner: &context };
            // SAFETY: C++ calls this with the isolate locked, a context entered and a
            // HandleScope open for the duration of the call.
            jsg::callback_scope!(unsafe let lock, isolate);
            if let Err(e) = callback(lock, &mut eval_context) {
                panic!("Test failed: {}: {}", e.name, e.message);
            }
        }));
        if let Err(payload) = result {
            call.panic = Some(payload);
        }
    }

    fn resume_panic(&mut self) {
        if let Some(payload) = self.panic.take() {
            std::panic::resume_unwind(payload);
        }
    }
}

/// Describes the types `register_types` registers as the RTTI encoder does, and returns the
/// encoded structure groups.
///
/// `register_types` registers them as a crate registers the types it passes to JavaScript, with
/// [`jsg::modules::add_type`]. Every compatibility flag is false.
pub fn describe_registered_types(register_types: fn(Pin<&mut v8::ffi::ModuleRegistry>)) -> Vec<u8> {
    let words = flags_words(|_| {});
    ffi::describe_registered_types(capnp::Word::words_to_bytes(&words), register_types)
}

/// Registers the deserializable types of this crate's tests, once, before the first Realm is
/// created, which freezes the registrations.
#[cfg(test)]
fn register_deserializables() {
    static REGISTER: std::sync::Once = std::sync::Once::new();
    REGISTER.call_once(tests::register_deserializables);
}

#[cfg(not(test))]
fn register_deserializables() {}

/// Builds a startup snapshot with `top_level`, and runs `restored` in an isolate started from it.
///
/// The zygote runs `top_level` in its context, as a Worker's does. The isolate started from the
/// snapshot runs `restored` in its context, which the snapshot carried over with the objects
/// `top_level` left reachable. Both isolates have all compatibility flags off. Returns why the
/// zygote failed, in which case `restored` does not run.
///
/// # Errors
///
/// The description of the KJ exception that failed the zygote.
///
/// # Panics
///
/// Panics if either callback panics or fails.
pub fn snapshot_round_trip<T, R>(top_level: T, restored: R) -> Result<(), String>
where
    T: for<'s> FnOnce(&mut jsg::Lock<'s>, &mut EvalContext<'_>) -> Result<(), jsg::Error>,
    R: for<'s> FnOnce(&mut jsg::Lock<'s>, &mut EvalContext<'_>) -> Result<(), jsg::Error>,
{
    register_deserializables();
    let words = flags_words(|_| {});
    let mut top_level = ContextCall::new(top_level);
    let mut restored = ContextCall::new(restored);
    // SAFETY: both calls are valid for the duration of snapshot_round_trip, and each trampoline
    // is given the address of its own.
    let failure = unsafe {
        ffi::snapshot_round_trip(
            capnp::Word::words_to_bytes(&words),
            &raw mut top_level as usize,
            ContextCall::<T>::trampoline,
            &raw mut restored as usize,
            ContextCall::<R>::trampoline,
        )
    };
    top_level.resume_panic();
    restored.resume_panic();
    if failure.is_empty() {
        Ok(())
    } else {
        Err(failure)
    }
}

/// The process's autogate configuration that [`set_autogates`] made.
///
/// Dropping it deinitializes the configuration, so that the gates follow `WORKERD_ALL_AUTOGATES`
/// again.
#[must_use = "the autogates are reset when this is dropped"]
pub struct Autogates(());

/// Whether an [`Autogates`] guard is alive.
///
/// The guards do not nest: an inner one would replace the outer configuration and its drop would
/// discard it, so `set_autogates` refuses one.
static AUTOGATES_SET: AtomicBool = AtomicBool::new(false);

impl Drop for Autogates {
    fn drop(&mut self) {
        ffi::deinit_autogates_for_test();
        AUTOGATES_SET.store(false, Ordering::SeqCst);
    }
}

/// Configures the process's autogates to exactly `names` for as long as the returned guard lives.
///
/// Each name is in kebab-case without the `workerd-autogate-` prefix (`"test-workerd"` for
/// `AutogateKey::TEST_WORKERD`). An empty slice disables every autogate, whatever
/// `WORKERD_ALL_AUTOGATES` says. Autogates are process-wide and the tests run serially, so a test
/// holds the guard for its duration.
///
/// # Panics
///
/// Panics if another guard is alive; the guards do not nest.
pub fn set_autogates(names: &[&str]) -> Autogates {
    assert!(
        !AUTOGATES_SET.swap(true, Ordering::SeqCst),
        "an Autogates guard is already alive; drop it before configuring the autogates again"
    );
    ffi::set_autogates_for_test(names);
    Autogates(())
}

pub struct EvalContext<'a> {
    inner: &'a ffi::EvalContext,
}

#[derive(Debug)]
pub enum EvalError<'s> {
    UncoercibleResult {
        value: v8::Local<'s, v8::Value>,
        message: String,
    },
    Exception(v8::Local<'s, v8::Value>),
    EvalFailed,
}

impl<'s> EvalError<'s> {
    /// Extracts a `jsg::Error` from an `EvalError::Exception` variant.
    ///
    /// # Panics
    ///
    /// Panics if `self` is not `EvalError::Exception`, or if the value cannot be converted to a
    /// `jsg::Error`.
    pub fn unwrap_jsg_err(&self, lock: &mut jsg::Lock<'s>) -> jsg::Error {
        match self {
            EvalError::Exception(value) => jsg::Error::from_js(lock, *value)
                .expect("Failed to convert exception to jsg::Error"),
            _ => panic!("Unexpected error"),
        }
    }
}

impl EvalContext<'_> {
    /// Evaluates JavaScript code and converts the completion value to `T`.
    pub fn eval<'s, T>(&self, lock: &mut jsg::Lock<'s>, code: &str) -> Result<T, EvalError<'s>>
    where
        T: jsg::FromJS<'s, ResultType = T>,
    {
        let local = self.eval_raw(lock, code)?;
        T::from_js(lock, local).map_err(|e| EvalError::UncoercibleResult {
            value: local,
            message: e.to_string(),
        })
    }

    /// Evaluates JavaScript code and returns the raw `Local<Value>` without conversion.
    ///
    /// Useful for obtaining handles (e.g. functions) that aren't `FromJS` types.
    pub fn eval_raw<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        code: &str,
    ) -> Result<v8::Local<'s, v8::Value>, EvalError<'s>> {
        // SAFETY: self.inner is a valid EvalContext from C++; code is a valid str.
        let result = unsafe { self.inner.eval(code, None.into()) };
        Self::raw_result(lock, result)
    }

    /// Like [`EvalContext::eval_raw`], but compiles the code with a `ScriptOrigin` whose resource
    /// name is `resource_name`.
    pub fn eval_raw_named<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        code: &str,
        resource_name: &str,
    ) -> Result<v8::Local<'s, v8::Value>, EvalError<'s>> {
        // SAFETY: self.inner is a valid EvalContext from C++; code and resource_name are valid strs.
        let result = unsafe { self.inner.eval(code, Some(resource_name).into()) };
        Self::raw_result(lock, result)
    }

    /// Like [`EvalContext::eval_raw`], but first catches an exception with a C++ `v8::TryCatch`,
    /// which still holds it while `code` runs.
    #[expect(clippy::allow_attributes)] // Only used with debug assertions
    #[allow(dead_code)]
    pub fn eval_with_caught_exception<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        code: &str,
    ) -> Result<v8::Local<'s, v8::Value>, EvalError<'s>> {
        // SAFETY: self.inner is a valid EvalContext from C++; code is a valid str.
        let result = unsafe { self.inner.eval_with_caught_exception(code) };
        Self::raw_result(lock, result)
    }

    fn raw_result<'s>(
        _lock: &jsg::Lock<'s>,
        result: ffi::EvalResult,
    ) -> Result<v8::Local<'s, v8::Value>, EvalError<'s>> {
        // SAFETY: the C++ harness evaluates in `lock`'s HandleScope, so the completion value or
        // exception lives in scope `'s`.
        let value = unsafe { v8::Local::from_ffi_maybe(result.value) };
        match (result.success, value) {
            (true, Some(value)) => Ok(value),
            (true, None) => unreachable!(),
            (false, Some(exception)) => Err(EvalError::Exception(exception)),
            (false, None) => Err(EvalError::EvalFailed),
        }
    }

    /// Has `register` add builtin modules with `jsg::modules::add_builtin`, then produces the
    /// exports of the one named `specifier`, as importing it does.
    ///
    /// # Panics
    ///
    /// If `register` adds no module named `specifier`.
    pub fn import_builtin<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        register: fn(Pin<&mut v8::ffi::ModuleRegistry>),
        specifier: &str,
    ) -> Result<v8::Local<'s, v8::Value>, EvalError<'s>> {
        // SAFETY: self.inner is a valid EvalContext, and the callback runs in `lock`'s scope.
        let result = unsafe { self.inner.call_builtin_module(register, specifier) }
            .expect("no such builtin module");
        Self::raw_result(lock, result)
    }

    /// Converts `value` to JavaScript and stores it as the global `name`.
    ///
    /// # Panics
    ///
    /// If the conversion fails.
    pub fn set_global<'s>(&self, lock: &mut jsg::Lock<'s>, name: &str, value: impl jsg::ToJS<'s>) {
        let value = value
            .to_js(lock)
            .expect("converting a global's value failed");
        // SAFETY: self.inner is a valid EvalContext and value is a valid Local handle.
        unsafe { self.inner.set_global(name, value.into_ffi()) }
    }

    /// Makes `exports` the exports of the loaded bootstrap module named `specifier`, among which
    /// Rust JSG's and C++ JSG's deserializers look up classes implemented in JavaScript by their
    /// `deserializeInfo`, `"specifier:Export"`. The harness runs no bootstrap, so this stands in
    /// for its modules until the callback of [`Harness::run_in_context`] returns.
    pub fn set_bootstrap_module<'s>(
        &self,
        _lock: &mut jsg::Lock<'s>,
        specifier: &str,
        exports: v8::Local<'s, v8::Value>,
    ) {
        // SAFETY: self.inner is a valid EvalContext, and `exports` belongs to the lock's scope.
        unsafe {
            self.inner
                .set_bootstrap_module(specifier, exports.into_ffi());
        }
    }
}

impl Harness {
    /// Creates a harness whose compatibility flags are all false.
    pub fn new() -> Self {
        Self::with_flags(|_| {})
    }

    /// Creates a harness whose compatibility flags are set by `set_flags`.
    ///
    /// All flags start false; no compatibility date or flag implications are applied.
    /// The flags are visible through `Lock::feature_flags()` and, as in a real worker, also
    /// configure the JSG isolate through the same flag handling used by workers.
    ///
    /// # Panics
    ///
    /// Panics if the harness cannot be created.
    pub fn with_flags(set_flags: impl FnOnce(compatibility_flags::Builder<'_>)) -> Self {
        Self::create(set_flags, ffi::FastApi::Disabled)
    }

    /// Like [`Harness::new`], with `JsgConfig::fastApiEnabled` set so that resource methods get
    /// V8 Fast API callbacks.
    pub fn with_fast_api() -> Self {
        Self::with_fast_api_and_flags(|_| {})
    }

    /// Like [`Harness::with_flags`], with V8 Fast API callbacks enabled.
    pub fn with_fast_api_and_flags(
        set_flags: impl FnOnce(compatibility_flags::Builder<'_>),
    ) -> Self {
        Self::create(set_flags, ffi::FastApi::Enabled)
    }

    fn create(
        set_flags: impl FnOnce(compatibility_flags::Builder<'_>),
        fast_api: ffi::FastApi,
    ) -> Self {
        register_deserializables();
        let words = flags_words(set_flags);
        let bytes = capnp::Word::words_to_bytes(&words);
        // SAFETY: create_test_harness initializes the V8 platform and returns a valid harness.
        Self(
            unsafe { ffi::create_test_harness(bytes, fast_api) }
                .expect("failed to create test harness"),
        )
    }

    /// Runs a callback within a V8 context.
    ///
    /// The callback is passed through C++ via a data pointer since CXX doesn't support
    /// closures directly. The monomorphized trampoline function receives the pointer
    /// and reconstructs the closure.
    ///
    /// The callback receives a [`jsg::Lock`] for the harness's top-level `HandleScope`;
    /// handles it creates cannot outlive the callback.
    ///
    /// The callback returns `Result<(), jsg::Error>` to allow use of the `?` operator.
    /// If an error is returned, the test will panic. A panic in the callback is caught before
    /// it reaches C++ and resumed once `run_in_context` returns.
    pub fn run_in_context<F>(&self, callback: F)
    where
        F: for<'s> FnOnce(&mut jsg::Lock<'s>, &mut EvalContext<'_>) -> Result<(), jsg::Error>,
    {
        let mut call = ContextCall::new(callback);
        // SAFETY: `call` is valid for the duration of run_in_context, and the trampoline is
        // given its address.
        unsafe {
            self.0
                .run_in_context(&raw mut call as usize, ContextCall::<F>::trampoline);
        }
        call.resume_panic();
    }

    /// Drops the realm, as the isolate's teardown does before it disposes the isolate, then runs
    /// `f` and a full GC, all with the isolate locked but no context or scope. `f` therefore
    /// cannot use any handle. The harness, which cannot run anything without its realm, is
    /// dropped afterwards.
    ///
    /// # Panics
    ///
    /// Panics if `f` panics, once the GC has run.
    pub fn drop_realm_then_gc<F: FnOnce()>(self, f: F) {
        struct Call<F> {
            f: Option<F>,
            panic: Option<Box<dyn std::any::Any + Send>>,
        }

        fn trampoline<F: FnOnce()>(data: usize) {
            // SAFETY: data was cast from &raw mut Call<F> in drop_realm_then_gc below.
            let call = unsafe { &mut *(data as *mut Call<F>) };
            let Some(f) = call.f.take() else {
                return;
            };
            if let Err(payload) = std::panic::catch_unwind(std::panic::AssertUnwindSafe(f)) {
                call.panic = Some(payload);
            }
        }

        let mut call = Call {
            f: Some(f),
            panic: None,
        };
        // SAFETY: `call` is valid for the duration of drop_realm_then_gc.
        unsafe {
            self.0
                .drop_realm_then_gc(&raw mut call as usize, trampoline::<F>);
        }
        if let Some(payload) = call.panic {
            std::panic::resume_unwind(payload);
        }
    }

    /// Takes the realm's cached templates and resets their handles, under the isolate lock, as
    /// the startup snapshot pipeline does before it creates the snapshot.
    pub fn take_realm_templates(&self) {
        // SAFETY: the harness is valid, and no Rust `Lock` is in use outside a callback.
        unsafe { self.0.take_realm_templates() };
    }

    pub fn request_gc(lock: &mut jsg::Lock<'_>) {
        // SAFETY: isolate is valid and locked (guaranteed by Lock).
        unsafe { ffi::request_gc(lock.isolate().as_ffi(), ffi::GcType::Full) };
    }

    /// Runs the pending microtasks, such as promise reactions, as the event loop does after
    /// each task. The isolate's microtask policy is explicit, so nothing else runs them.
    pub fn run_microtasks(lock: &mut jsg::Lock<'_>) {
        // SAFETY: isolate is valid and locked (guaranteed by Lock).
        unsafe { ffi::run_microtasks(lock.isolate().as_ffi()) };
    }

    pub fn request_minor_gc(lock: &mut jsg::Lock<'_>) {
        // SAFETY: isolate is valid and locked (guaranteed by Lock).
        unsafe { ffi::request_gc(lock.isolate().as_ffi(), ffi::GcType::Minor) };
    }

    /// Terminates execution the way running out of CPU time does. On return the termination
    /// exception is pending and `lock.is_execution_terminating()` is true. (`terminate_execution`
    /// only requests a termination; V8 delivers it the next time JavaScript runs.)
    pub fn terminate_and_deliver(lock: &mut jsg::Lock<'_>) {
        // SAFETY: isolate is valid and locked, with a context entered (guaranteed by Lock).
        unsafe { ffi::terminate_and_deliver(lock.isolate().as_ffi()) };
    }

    /// Runs `f` with the isolate unlocked, as code that runs on a thread without the isolate
    /// lock would, and locks it again afterwards. `lock` is borrowed for the duration, so `f`
    /// cannot use any handle; it must not touch the isolate in any other way either.
    ///
    /// # Panics
    ///
    /// Panics if `f` panics, once the isolate is locked again.
    pub fn with_isolate_unlocked<F: FnOnce() -> R, R>(lock: &mut jsg::Lock<'_>, f: F) -> R {
        struct Call<F, R> {
            f: Option<F>,
            result: Option<Result<R, Box<dyn std::any::Any + Send>>>,
        }

        fn trampoline<F: FnOnce() -> R, R>(data: usize) {
            // SAFETY: data was cast from &raw mut Call<F, R> in with_isolate_unlocked below.
            let call = unsafe { &mut *(data as *mut Call<F, R>) };
            let Some(f) = call.f.take() else {
                return;
            };
            // The scopes open on this thread stand for the isolate lock, which `f` runs
            // without, so they are set aside while it runs.
            // SAFETY: `f` has no handle to use, and opens no scope.
            let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| unsafe {
                jsg::allow_scopes_of_another_isolate(f)
            }));
            call.result = Some(result);
        }

        let mut call = Call::<F, R> {
            f: Some(f),
            result: None,
        };
        // SAFETY: the isolate is locked (guaranteed by Lock), and `call` is valid for the
        // duration of run_unlocked.
        unsafe {
            ffi::run_unlocked(
                lock.isolate().as_ffi(),
                &raw mut call as usize,
                trampoline::<F, R>,
            );
        }
        match call.result.expect("the callback ran") {
            Ok(result) => result,
            Err(payload) => std::panic::resume_unwind(payload),
        }
    }

    /// The bytes of the isolate's global and traced handle nodes in use: grows when a `Global`
    /// or `TracedGlobal` is created or GC installs a traced reference, and shrinks when V8 frees
    /// a node.
    ///
    /// Tests compare it with counts taken earlier, which encodes V8's handle accounting: the
    /// sizes of global and traced handle nodes, and the handles V8 itself keeps in use, such as
    /// the one each `run_in_context` call leaves for its context. A comparison that fails after
    /// a V8 update may mean that this accounting changed rather than that a handle leaked.
    #[must_use]
    pub fn used_global_handles_size(lock: &mut jsg::Lock<'_>) -> usize {
        // SAFETY: isolate is valid and locked (guaranteed by Lock).
        unsafe { ffi::used_global_handles_size(lock.isolate().as_ffi()) }
    }

    /// The local handles alive in all of the isolate's open handle scopes. Tests compare it with
    /// counts taken earlier.
    #[must_use]
    pub fn number_of_handles(lock: &mut jsg::Lock<'_>) -> i32 {
        // SAFETY: isolate is valid and locked (guaranteed by Lock).
        unsafe { ffi::number_of_handles(lock.isolate().as_ffi()) }
    }

    /// The external memory that `jsg::ExternalMemoryAdjustment`s, of Rust or C++, have
    /// attributed to the isolate and that has reached V8. Tests compare it with amounts taken
    /// earlier.
    #[must_use]
    pub fn external_memory(lock: &mut jsg::Lock<'_>) -> i64 {
        // SAFETY: isolate is valid and locked (guaranteed by Lock).
        unsafe { ffi::external_memory(lock.isolate().as_ffi()) }
    }

    /// Takes a heap snapshot, as the inspector's `HeapProfiler.takeHeapSnapshot` does, and
    /// returns it in V8's JSON format.
    ///
    /// # Panics
    ///
    /// If V8 fails to take the snapshot.
    pub fn take_heap_snapshot(lock: &mut jsg::Lock<'_>) -> String {
        // SAFETY: isolate is valid and locked (guaranteed by Lock).
        unsafe { ffi::take_heap_snapshot(lock.isolate().as_ffi()) }
            .expect("V8 takes a heap snapshot")
    }

    /// The size of the C++ `Wrappable` of a Rust resource, which the resource's heap snapshot
    /// node adds to the resource's own.
    #[must_use]
    pub fn rust_wrappable_size() -> usize {
        ffi::rust_wrappable_size()
    }

    /// Creates the wrapper of a C++ `Wrappable`, whose `CppHeap` pointer has a C++ tag.
    /// Used to test that Rust unwrap rejects the wrappers of C++ objects.
    pub fn create_cpp_wrapped_object<'s>(lock: &mut jsg::Lock<'s>) -> v8::Local<'s, v8::Value> {
        let isolate = lock.isolate();
        // SAFETY: `lock` proves the isolate is locked and a HandleScope for `'s` is open.
        unsafe {
            let local = ffi::create_cpp_wrapped_object(isolate.as_ffi());
            v8::Local::from_ffi(local)
        }
    }

    /// The key of the V8 private property `name`, as the per-isolate bootstrap's
    /// `nativeOps('util').getPrivateSymbol()` gives it to JavaScript, which can use it as a
    /// property key that no reflection reveals. The names of the serialization protocol's
    /// properties are those of C++ JSG's `JS_SERIALIZE_MODE_KEY`, `JS_CLONEABLE_KEY` and
    /// `DOM_EXCEPTION_PROTOTYPE_KEY`.
    ///
    /// # Panics
    ///
    /// Panics if creating it throws.
    pub fn private_symbol<'s>(lock: &mut jsg::Lock<'s>, name: &str) -> v8::Local<'s, v8::Value> {
        // SAFETY: `lock` proves the isolate is locked, a context is entered and a HandleScope is
        // open, which the result belongs to.
        unsafe {
            v8::Local::from_ffi(
                ffi::private_symbol(lock.isolate().as_ffi(), name)
                    .expect("creating the symbol should not throw"),
            )
        }
    }

    /// Disallows JavaScript execution as JSG code sees it, as `jsg::DisallowJavaScriptScope`
    /// does without V8's own guard, or allows it again.
    ///
    /// # Panics
    ///
    /// Panics if it allows it more often than it disallowed it.
    pub fn set_javascript_execution_disallowed(lock: &mut jsg::Lock<'_>, disallowed: bool) {
        // SAFETY: `lock` proves the isolate is locked.
        unsafe { ffi::set_javascript_execution_disallowed(lock.isolate().as_ffi(), disallowed) }
            .expect("JavaScript execution should have been disallowed");
    }

    /// Allows or disallows dynamic code evaluation (`eval()`, `new Function()` and WebAssembly
    /// compilation), as C++ JSG's `jsg::Lock::setAllowEval()` does. The harness disallows it.
    pub fn set_allow_eval(lock: &mut jsg::Lock<'_>, allow: bool) {
        // SAFETY: `lock` proves the isolate is locked.
        unsafe { ffi::set_allow_eval(lock.isolate().as_ffi(), allow) }
    }

    /// Makes a `WebAssembly.Module` from `module` in C++, without recompiling it, as C++ code
    /// that Rust hands a [`v8::CompiledWasmModule`] to does.
    ///
    /// # Panics
    ///
    /// Panics if V8 creates no module object.
    pub fn wasm_module_object_from_compiled_module<'s>(
        lock: &mut jsg::Lock<'s>,
        module: v8::CompiledWasmModule,
    ) -> v8::Local<'s, v8::WasmModuleObject> {
        // SAFETY: `lock` proves the isolate is locked, a context is entered and a HandleScope is
        // open, which the result belongs to.
        let local = unsafe {
            v8::Local::<v8::Value>::from_ffi(
                ffi::wasm_module_object_from_compiled_module(
                    lock.isolate().as_ffi(),
                    module.into_ffi(),
                )
                .expect("V8 should create the module object"),
            )
        };
        local
            .try_into()
            .expect("the result should be a WebAssembly.Module")
    }

    /// Calls a function that C++ JSG wrapped, whose data is an opaque wrapper like that of a
    /// `v8::Function::new` function, and returns whether the data is taken for a Rust Wrappable.
    pub fn cpp_wrapped_function_data_is_rust_wrappable(lock: &mut jsg::Lock<'_>) -> bool {
        // SAFETY: `lock` proves the isolate is locked, a context is entered and a HandleScope is
        // open.
        unsafe { ffi::cpp_wrapped_function_data_is_rust_wrappable(lock.isolate().as_ffi()) }
    }

    /// Serializes `value` with C++ JSG's `jsg::Serializer`, to compare with
    /// [`jsg::ser::serialize`].
    ///
    /// # Panics
    ///
    /// Panics if serialization throws.
    pub fn cpp_serialize<'s>(lock: &mut jsg::Lock<'s>, value: v8::Local<'s, v8::Value>) -> Vec<u8> {
        Self::cpp_try_serialize(lock, value).expect("C++ JSG should serialize the value")
    }

    /// Serializes `value` with C++ JSG's `jsg::Serializer`, as [`Self::cpp_serialize`] does.
    ///
    /// # Errors
    ///
    /// Fails, leaving the exception pending, if serialization throws.
    ///
    /// # Panics
    ///
    /// Panics if C++ JSG throws a KJ exception.
    pub fn cpp_try_serialize<'s>(
        lock: &mut jsg::Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Vec<u8>, jsg::Error> {
        let mut data = Vec::new();
        // SAFETY: `lock` proves the isolate is locked, a context is entered and a HandleScope is
        // open, which `value` belongs to.
        let ok =
            unsafe { ffi::cpp_serialize(lock.isolate().as_ffi(), value.into_ffi(), &mut data) }
                .expect("C++ JSG should throw only JavaScript exceptions");
        if ok {
            Ok(data)
        } else {
            Err(jsg::Error::pending())
        }
    }

    /// Serializes `value` with C++ JSG's `jsg::Serializer` and an `ExternalHandler` that, as the
    /// RPC one does, serializes every function and Proxy as an external.
    ///
    /// # Errors
    ///
    /// Fails, leaving the exception pending, if serialization throws.
    ///
    /// # Panics
    ///
    /// Panics if C++ JSG throws a KJ exception.
    pub fn cpp_try_serialize_with_external_handler<'s>(
        lock: &mut jsg::Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Vec<u8>, jsg::Error> {
        let mut data = Vec::new();
        // SAFETY: as for `cpp_try_serialize`.
        let ok = unsafe {
            ffi::cpp_serialize_with_external_handler(
                lock.isolate().as_ffi(),
                value.into_ffi(),
                &mut data,
            )
        }
        .expect("C++ JSG should throw only JavaScript exceptions");
        if ok {
            Ok(data)
        } else {
            Err(jsg::Error::pending())
        }
    }

    /// Deserializes `data` with C++ JSG's `jsg::Deserializer`, to compare with
    /// [`jsg::ser::deserialize`].
    ///
    /// # Panics
    ///
    /// Panics if deserialization throws.
    pub fn cpp_deserialize<'s>(lock: &mut jsg::Lock<'s>, data: &[u8]) -> v8::Local<'s, v8::Value> {
        Self::cpp_try_deserialize(lock, data).expect("C++ JSG should deserialize the data")
    }

    /// Deserializes `data` with C++ JSG's `jsg::Deserializer`, as [`Self::cpp_deserialize`]
    /// does.
    ///
    /// # Errors
    ///
    /// Fails, leaving the exception pending, if deserialization throws. A KJ exception, such as
    /// the internal error for a missing header, becomes a JavaScript one, as a JSG method's glue
    /// makes it one.
    ///
    /// # Panics
    ///
    /// Panics if the harness throws anything but a JavaScript exception.
    pub fn cpp_try_deserialize<'s>(
        lock: &mut jsg::Lock<'s>,
        data: &[u8],
    ) -> Result<v8::Local<'s, v8::Value>, jsg::Error> {
        // SAFETY: as for `cpp_serialize`; the result belongs to the lock's scope.
        unsafe {
            v8::Local::from_ffi_maybe(
                ffi::cpp_deserialize(lock.isolate().as_ffi(), data)
                    .expect("the harness should throw only JavaScript exceptions"),
            )
        }
        .ok_or_else(jsg::Error::pending)
    }

    /// The KJ exception C++ JSG's `jsg::Lock::exceptionToKj()` creates for `value`, to compare
    /// with [`jsg::Lock::exception_to_kj`].
    ///
    /// # Errors
    ///
    /// Fails with an error for which [`jsg::Error::is_pending`] is true if creating it threw,
    /// leaving the exception pending.
    pub fn cpp_exception_to_kj<'s>(
        lock: &mut jsg::Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> jsg::Result<cxx::KjError> {
        // SAFETY: as for `cpp_serialize`.
        match unsafe { ffi::cpp_exception_to_kj(lock.isolate().as_ffi(), value.into_ffi()) } {
            Ok(_) => Err(jsg::Error::pending()),
            Err(exception) => Ok(exception.into()),
        }
    }

    /// Converts `exception` to a `kj::Exception` and back with C++ JSG, to compare with
    /// [`jsg::TunneledException`].
    ///
    /// # Errors
    ///
    /// Fails, leaving the exception pending, if converting it throws.
    pub fn cpp_tunnel_exception<'s>(
        lock: &mut jsg::Lock<'s>,
        exception: v8::Local<'s, v8::Value>,
    ) -> Result<v8::Local<'s, v8::Value>, jsg::Error> {
        // SAFETY: as for `cpp_serialize`; the result belongs to the lock's scope.
        unsafe {
            v8::Local::from_ffi_maybe(ffi::cpp_tunnel_exception(
                lock.isolate().as_ffi(),
                exception.into_ffi(),
            ))
        }
        .ok_or_else(jsg::Error::pending)
    }

    /// Holds a value the way C++ code holds one that Rust created. C++ calls `create`, as it
    /// would call a crate's `extern "Rust"` constructor, and keeps the result only in a
    /// `v8::Global` while a full GC runs. It then calls `check` with the value, resets the
    /// `Global` and runs a full GC again.
    ///
    /// `create` and `check` run with the isolate locked, a context entered and a `HandleScope`
    /// open; `lock` is borrowed for the duration, so they open their own scopes on the isolate.
    pub fn hold_across_gc(
        lock: &mut jsg::Lock<'_>,
        create: fn(*mut v8::ffi::Isolate) -> v8::ffi::MaybeLocal,
        check: fn(*mut v8::ffi::Isolate, v8::ffi::Local),
    ) {
        // SAFETY: the isolate is valid and locked with a context entered (guaranteed by Lock).
        unsafe { ffi::hold_across_gc(lock.isolate().as_ffi(), create, check) };
    }

    /// Runs `f` in a new C++ `jsg::AsyncContextFrame` that stores `value` under the tests'
    /// storage key, as `AsyncLocalStorage.run()` does, and makes the previous frame current
    /// again afterwards. [`Harness::async_context_value`] reads the value back.
    ///
    /// # Panics
    ///
    /// Panics if `f` panics, once the previous frame is current again.
    pub fn run_in_async_context<'s, F: FnOnce(&mut jsg::Lock<'s>) -> R, R>(
        lock: &mut jsg::Lock<'s>,
        value: v8::Local<'s, v8::Value>,
        f: F,
    ) -> R {
        struct Call<'a, 's, F, R> {
            lock: &'a mut jsg::Lock<'s>,
            f: Option<F>,
            result: Option<Result<R, Box<dyn std::any::Any + Send>>>,
        }

        fn trampoline<'s, F: FnOnce(&mut jsg::Lock<'s>) -> R, R>(data: usize) {
            // SAFETY: data was cast from &raw mut Call in run_in_async_context below.
            let call = unsafe { &mut *(data as *mut Call<'_, 's, F, R>) };
            let Some(f) = call.f.take() else {
                return;
            };
            let lock = &mut *call.lock;
            call.result = Some(std::panic::catch_unwind(std::panic::AssertUnwindSafe(
                || f(lock),
            )));
        }

        let isolate = lock.isolate().as_ffi();
        // SAFETY: `value` is valid in the lock's scope.
        let value = unsafe { value.into_ffi() };
        let mut call = Call::<F, R> {
            lock,
            f: Some(f),
            result: None,
        };
        // SAFETY: the lock keeps the isolate locked with a context entered and a scope open, and
        // C++ opens no scope around the callback, so the lock stays valid in it; `call` outlives
        // the call.
        unsafe {
            ffi::run_in_async_context(isolate, value, &raw mut call as usize, trampoline::<F, R>);
        }
        match call.result.expect("the callback ran") {
            Ok(result) => result,
            Err(payload) => std::panic::resume_unwind(payload),
        }
    }

    /// The value that the current async context frame stores under the tests' storage key (see
    /// [`Harness::run_in_async_context`]), or `None` in the root frame.
    pub fn async_context_value<'s>(lock: &mut jsg::Lock<'s>) -> Option<v8::Local<'s, v8::Value>> {
        // SAFETY: the lock keeps the isolate locked with a scope open, which the value belongs
        // to.
        unsafe { v8::Local::from_ffi_maybe(ffi::async_context_value(lock.isolate().as_ffi())) }
    }

    /// Whether C++ `jsg::AsyncContextFrame::current()` sees the root frame, to compare with
    /// Rust's [`jsg::AsyncContextFrame::is_root`].
    pub fn cpp_sees_root_frame(lock: &mut jsg::Lock<'_>) -> bool {
        // SAFETY: the lock keeps the isolate locked.
        unsafe { ffi::cpp_sees_root_frame(lock.isolate().as_ffi()) }
    }

    /// Sets `buffer`'s V8 detach key to `key`, so detaching it without a matching key fails.
    pub fn set_array_buffer_detach_key<'s>(
        _lock: &mut jsg::Lock<'s>,
        buffer: v8::Local<'s, v8::ArrayBuffer>,
        key: v8::Local<'s, v8::Value>,
    ) {
        // SAFETY: the lock keeps the isolate locked with a scope open, to which both handles
        // belong.
        unsafe {
            ffi::set_array_buffer_detach_key(buffer.into_ffi(), key.into_ffi());
        }
    }
}

/// A field that adds one to its counter when it is dropped, for a test resource that counts its
/// drops. A resource that holds GC references can't implement `Drop` itself.
#[jsg_macros::jsg_traced]
pub struct DropCounter(pub &'static AtomicUsize);

impl Drop for DropCounter {
    fn drop(&mut self) {
        self.0.fetch_add(1, Ordering::SeqCst);
    }
}

/// Whether `a` and `b` belong to the same `v8::IsolateGroup`.
pub fn isolates_share_group(a: &jsg::Isolate, b: &jsg::Isolate) -> bool {
    // SAFETY: both references keep their isolates alive; reading an isolate's group needs no
    // lock.
    unsafe { ffi::isolates_share_group(a.as_ffi(), b.as_ffi()) }
}

/// Runs `f` and returns what it returns, with what KJ logged on this thread while it ran.
///
/// Every severity from `info` up is captured, each message as `"<severity>: <text>"`, as C++
/// tests observe logging with `KJ_EXPECT_LOG`. What is captured is not written to stderr.
///
/// # Panics
///
/// Panics if `f` panics, once logging is restored.
pub fn capture_kj_logs<F: FnOnce() -> R, R>(f: F) -> (R, Vec<String>) {
    struct Call<F, R> {
        f: Option<F>,
        result: Option<Result<R, Box<dyn std::any::Any + Send>>>,
    }

    fn trampoline<F: FnOnce() -> R, R>(data: usize) {
        // SAFETY: data was cast from &raw mut Call<F, R> in capture_kj_logs below.
        let call = unsafe { &mut *(data as *mut Call<F, R>) };
        let Some(f) = call.f.take() else {
            return;
        };
        // A panic must not unwind into C++.
        call.result = Some(std::panic::catch_unwind(std::panic::AssertUnwindSafe(f)));
    }

    let mut call = Call::<F, R> {
        f: Some(f),
        result: None,
    };
    // SAFETY: `call` is valid for the duration of capture_kj_logs.
    let logs = unsafe { ffi::capture_kj_logs(&raw mut call as usize, trampoline::<F, R>) };
    match call.result.expect("the callback ran") {
        Ok(result) => (result, logs),
        Err(payload) => std::panic::resume_unwind(payload),
    }
}

/// Fails with a `FAILED` KJ exception with `description`, as a C++ function that a cxx bridge
/// calls fails.
///
/// # Errors
///
/// Always.
pub fn fail_with_kj_exception(description: &str) -> Result<(), cxx::KjException> {
    ffi::fail_with_kj_exception(description)
}

impl Default for Harness {
    fn default() -> Self {
        Self::new()
    }
}
