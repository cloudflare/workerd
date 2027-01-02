// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Rust and C++ resources that use each other through `jsg_cpp`, for `tests/cpp_interop.rs`.
//!
//! This is what a crate that ports an API with C++ consumers holds: the bridge declares the C++
//! classes it uses, their per-type and per-method shims (`cpp-interop.h`), and the `extern
//! "Rust"` functions through which C++ creates, checks and calls the Rust resource. `Host` plays
//! the part of `ExecutionContext`: it takes a C++ resource as an argument, returns one from a
//! lazy property that depends on the current request, and is held by a C++ resource.

use std::cell::Cell;

use jsg::ToJS;
use jsg::v8;
use jsg_macros::jsg_method;
use jsg_macros::jsg_oneof;
use jsg_macros::jsg_property;
use jsg_macros::jsg_resource;
use jsg_macros::jsg_struct;
use kj_rs::KjMaybe;
use kj_rs::KjOwn;

// Every function takes the isolate, locked by this thread with a context entered and a
// `HandleScope` open, and handles in that scope.
#[expect(
    clippy::missing_safety_doc,
    reason = "the contract of every function is the one above"
)]
#[cxx::bridge(namespace = "workerd::rust::jsg_test")]
pub mod ffi {
    #[namespace = "workerd::rust::jsg"]
    unsafe extern "C++" {
        include!("workerd/rust/jsg/ffi.h");
        type Isolate = jsg::v8::ffi::Isolate;
        type Local = jsg::v8::ffi::Local;
        type MaybeLocal = jsg::v8::ffi::MaybeLocal;
    }

    #[namespace = "workerd::rust::jsg_cpp"]
    unsafe extern "C++" {
        include!("workerd/rust/jsg-cpp/jsg-cpp.h");
        type CppRef = jsg_cpp::CppRef;
    }

    #[namespace = "workerd::cpp_interop_test"]
    unsafe extern "C++" {
        include!("workerd/rust/jsg-test/cpp-interop.h");
        type TestCppGreeter;
        type TestCppBase;
        type TestCppHolder;
    }

    unsafe extern "C++" {
        include!("workerd/rust/jsg-test/cpp-interop.h");

        // Per-type shims.
        unsafe fn test_cpp_greeter_try_unwrap(
            isolate: *mut Isolate,
            value: Local,
        ) -> Result<KjMaybe<KjOwn<CppRef>>>;
        unsafe fn test_cpp_greeter_wrap(isolate: *mut Isolate, cpp_ref: &CppRef) -> MaybeLocal;
        unsafe fn test_cpp_base_try_unwrap(
            isolate: *mut Isolate,
            value: Local,
        ) -> Result<KjMaybe<KjOwn<CppRef>>>;
        unsafe fn test_cpp_base_wrap(isolate: *mut Isolate, cpp_ref: &CppRef) -> MaybeLocal;
        unsafe fn test_cpp_holder_try_unwrap(
            isolate: *mut Isolate,
            value: Local,
        ) -> Result<KjMaybe<KjOwn<CppRef>>>;
        unsafe fn test_cpp_holder_wrap(isolate: *mut Isolate, cpp_ref: &CppRef) -> MaybeLocal;

        // Per-method shims.
        unsafe fn test_cpp_greeter_greet(
            isolate: *mut Isolate,
            greeter: &TestCppGreeter,
            name: &str,
            result: &mut String,
        ) -> bool;
        unsafe fn test_cpp_greeter_fail_with_type_error(
            isolate: *mut Isolate,
            greeter: &TestCppGreeter,
        ) -> bool;
        unsafe fn test_cpp_greeter_fail_with_quota_exceeded_error(
            isolate: *mut Isolate,
            greeter: &TestCppGreeter,
        ) -> bool;
        unsafe fn test_cpp_greeter_fail_with_dom_syntax_error(
            isolate: *mut Isolate,
            greeter: &TestCppGreeter,
        ) -> bool;
        unsafe fn test_cpp_greeter_fail_with_js_error(
            isolate: *mut Isolate,
            greeter: &TestCppGreeter,
        ) -> bool;
        unsafe fn test_cpp_base_kind(
            isolate: *mut Isolate,
            base: &TestCppBase,
            result: &mut String,
        ) -> bool;
        unsafe fn test_cpp_current_base(
            isolate: *mut Isolate,
            result: &mut KjMaybe<KjOwn<CppRef>>,
        ) -> bool;
        unsafe fn test_cpp_holder_new_unwrapped(
            isolate: *mut Isolate,
            result: &mut KjMaybe<KjOwn<CppRef>>,
        ) -> bool;

        // Test controls and constructors.
        fn test_cpp_set_in_request(in_request: bool);
        fn test_cpp_holders_destroyed() -> u32;
        fn test_cpp_holders_destroyed_on_this_thread() -> u32;
        fn test_cpp_holders_destroyed_on_this_thread_in_an_isolate() -> u32;
        unsafe fn test_cpp_greeter_new(isolate: *mut Isolate, greeting: &str) -> MaybeLocal;
        unsafe fn test_cpp_derived_new(isolate: *mut Isolate) -> MaybeLocal;
        unsafe fn test_cpp_holder_new(isolate: *mut Isolate) -> MaybeLocal;
        unsafe fn test_cpp_finisher_new(isolate: *mut Isolate, value: Local) -> MaybeLocal;
        unsafe fn test_cpp_parity_probe_new(isolate: *mut Isolate) -> MaybeLocal;
        unsafe fn test_cpp_holder_new_holding_host(
            isolate: *mut Isolate,
            label: &str,
        ) -> MaybeLocal;
    }

    extern "Rust" {
        /// Creates a `Host`, as C++ creates an `ExecutionContext` for a request.
        unsafe fn host_new(isolate: *mut Isolate, label: &str) -> MaybeLocal;
        /// `jsg::resource::ffi_is::<Host>`, for `HostTag::isInstance`.
        unsafe fn host_is(isolate: *mut Isolate, value: Local) -> KjMaybe<bool>;
        /// A method of `Host` that C++ calls, given the wrapper.
        unsafe fn host_describe(isolate: *mut Isolate, host: Local) -> MaybeLocal;
    }
}

// SAFETY: the shims instantiate cppRefTryUnwrap and cppRefWrap with TestCppGreeter.
unsafe impl jsg_cpp::CppResource for ffi::TestCppGreeter {
    const FULLY_QUALIFIED_NAME: &'static str = "workerd::cpp_interop_test::TestCppGreeter";
    fn class_name() -> &'static str {
        "TestCppGreeter"
    }
    unsafe fn try_unwrap(
        isolate: *mut v8::ffi::Isolate,
        value: v8::ffi::Local,
    ) -> Result<KjMaybe<KjOwn<jsg_cpp::CppRef>>, cxx::KjException> {
        // SAFETY: forwarded from the caller.
        unsafe { ffi::test_cpp_greeter_try_unwrap(isolate, value) }
    }
    unsafe fn wrap(
        isolate: *mut v8::ffi::Isolate,
        cpp_ref: &jsg_cpp::CppRef,
    ) -> v8::ffi::MaybeLocal {
        // SAFETY: forwarded from the caller.
        unsafe { ffi::test_cpp_greeter_wrap(isolate, cpp_ref) }
    }
}

// SAFETY: the shims instantiate cppRefTryUnwrap and cppRefWrap with TestCppBase.
unsafe impl jsg_cpp::CppResource for ffi::TestCppBase {
    const FULLY_QUALIFIED_NAME: &'static str = "workerd::cpp_interop_test::TestCppBase";
    fn class_name() -> &'static str {
        "TestCppBase"
    }
    unsafe fn try_unwrap(
        isolate: *mut v8::ffi::Isolate,
        value: v8::ffi::Local,
    ) -> Result<KjMaybe<KjOwn<jsg_cpp::CppRef>>, cxx::KjException> {
        // SAFETY: forwarded from the caller.
        unsafe { ffi::test_cpp_base_try_unwrap(isolate, value) }
    }
    unsafe fn wrap(
        isolate: *mut v8::ffi::Isolate,
        cpp_ref: &jsg_cpp::CppRef,
    ) -> v8::ffi::MaybeLocal {
        // SAFETY: forwarded from the caller.
        unsafe { ffi::test_cpp_base_wrap(isolate, cpp_ref) }
    }
}

// SAFETY: the shims instantiate cppRefTryUnwrap and cppRefWrap with TestCppHolder.
unsafe impl jsg_cpp::CppResource for ffi::TestCppHolder {
    const FULLY_QUALIFIED_NAME: &'static str = "workerd::cpp_interop_test::TestCppHolder";
    fn class_name() -> &'static str {
        "TestCppHolder"
    }
    unsafe fn try_unwrap(
        isolate: *mut v8::ffi::Isolate,
        value: v8::ffi::Local,
    ) -> Result<KjMaybe<KjOwn<jsg_cpp::CppRef>>, cxx::KjException> {
        // SAFETY: forwarded from the caller.
        unsafe { ffi::test_cpp_holder_try_unwrap(isolate, value) }
    }
    unsafe fn wrap(
        isolate: *mut v8::ffi::Isolate,
        cpp_ref: &jsg_cpp::CppRef,
    ) -> v8::ffi::MaybeLocal {
        // SAFETY: forwarded from the caller.
        unsafe { ffi::test_cpp_holder_wrap(isolate, cpp_ref) }
    }
}

// Typed methods over the per-method shims, as a binding crate writes them.
impl ffi::TestCppGreeter {
    pub fn greet(&self, lock: &mut jsg::Lock<'_>, name: &str) -> Result<String, jsg::Error> {
        let mut result = String::new();
        // SAFETY: `call_cpp` calls the shim with the lock's isolate.
        jsg_cpp::call_cpp(lock, |isolate| unsafe {
            ffi::test_cpp_greeter_greet(isolate, self, name, &mut result)
        })?;
        Ok(result)
    }

    pub fn fail_with_type_error(&self, lock: &mut jsg::Lock<'_>) -> Result<(), jsg::Error> {
        // SAFETY: as in `greet`.
        jsg_cpp::call_cpp(lock, |isolate| unsafe {
            ffi::test_cpp_greeter_fail_with_type_error(isolate, self)
        })
    }

    pub fn fail_with_quota_exceeded_error(
        &self,
        lock: &mut jsg::Lock<'_>,
    ) -> Result<(), jsg::Error> {
        // SAFETY: as in `greet`.
        jsg_cpp::call_cpp(lock, |isolate| unsafe {
            ffi::test_cpp_greeter_fail_with_quota_exceeded_error(isolate, self)
        })
    }

    pub fn fail_with_dom_syntax_error(&self, lock: &mut jsg::Lock<'_>) -> Result<(), jsg::Error> {
        // SAFETY: as in `greet`.
        jsg_cpp::call_cpp(lock, |isolate| unsafe {
            ffi::test_cpp_greeter_fail_with_dom_syntax_error(isolate, self)
        })
    }

    pub fn fail_with_js_error(&self, lock: &mut jsg::Lock<'_>) -> Result<(), jsg::Error> {
        // SAFETY: as in `greet`.
        jsg_cpp::call_cpp(lock, |isolate| unsafe {
            ffi::test_cpp_greeter_fail_with_js_error(isolate, self)
        })
    }
}

impl ffi::TestCppBase {
    pub fn kind(&self, lock: &mut jsg::Lock<'_>) -> Result<String, jsg::Error> {
        let mut result = String::new();
        // SAFETY: as in `TestCppGreeter::greet`.
        jsg_cpp::call_cpp(lock, |isolate| unsafe {
            ffi::test_cpp_base_kind(isolate, self, &mut result)
        })?;
        Ok(result)
    }

    /// A new `TestCppDerived`, as its base class, during a simulated request, otherwise `None`.
    pub fn current(lock: &mut jsg::Lock<'_>) -> Result<Option<jsg_cpp::Ref<Self>>, jsg::Error> {
        // SAFETY: the shim instantiates callCppForRef with TestCppBase.
        unsafe {
            jsg_cpp::call_cpp_for_ref(lock, |isolate, result| {
                ffi::test_cpp_current_base(isolate, result)
            })
        }
    }
}

impl ffi::TestCppHolder {
    /// A new holder with no wrapper, as C++ code that allocates a resource and returns its
    /// `jsg::Ref` makes one.
    pub fn new_unwrapped(
        lock: &mut jsg::Lock<'_>,
    ) -> Result<Option<jsg_cpp::Ref<Self>>, jsg::Error> {
        // SAFETY: the shim instantiates callCppForRef with TestCppHolder.
        unsafe {
            jsg_cpp::call_cpp_for_ref(lock, |isolate, result| {
                ffi::test_cpp_holder_new_unwrapped(isolate, result)
            })
        }
    }
}

thread_local! {
    pub static HOST_DROPS: Cell<u32> = const { Cell::new(0) };
}

/// Counts in `HOST_DROPS` the `Host`s dropped. `Host` holds GC references, so it can't implement
/// `Drop` itself. The count is per thread, as tests that make a `Host` run in parallel.
#[jsg_macros::jsg_traced]
pub struct HostDropCounter;

impl Drop for HostDropCounter {
    fn drop(&mut self) {
        HOST_DROPS.with(|drops| drops.set(drops.get() + 1));
    }
}

/// Options that take any object, as a `JSG_STRUCT` whose fields are all optional does.
#[jsg_struct]
pub struct GreetOptions {
    pub name: Option<String>,
}

/// `kj::OneOf<GreetOptions, jsg::Ref<TestCppGreeter>>`, with the struct first.
#[jsg_oneof]
pub enum OptionsOrGreeter {
    Options(GreetOptions),
    Greeter(jsg_cpp::Ref<ffi::TestCppGreeter>),
}

/// A Rust resource that uses C++ resources, as a ported `ExecutionContext` would.
#[jsg_resource(memory_info)]
pub struct Host {
    pub label: String,
    /// A C++ resource, traced as a `jsg::Ref` field of a C++ resource is.
    pub held: jsg::RefCell<Option<jsg_cpp::Ref<ffi::TestCppHolder>>>,
    #[jsg_memory_info(skip)]
    pub drops: HostDropCounter,
}

#[jsg_resource]
impl Host {
    /// Takes a C++ resource and calls one of its methods, as `mapVirtualHost(fetcher, port)` does.
    #[jsg_method]
    pub fn greet_with<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        greeter: jsg_cpp::Ref<ffi::TestCppGreeter>,
        name: String,
    ) -> Result<String, jsg::Error> {
        greeter.get(lock).greet(lock, &name)
    }

    /// Takes a C++ resource of a class with a subclass, and calls a virtual method.
    #[jsg_method]
    pub fn kind_of<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        base: jsg_cpp::Ref<ffi::TestCppBase>,
    ) -> Result<String, jsg::Error> {
        base.get(lock).kind(lock)
    }

    /// Returns the C++ resource of the current simulated request, or `undefined` outside one.
    #[jsg_property(lazy_instance, readonly)]
    pub fn get_current<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
    ) -> Result<Option<jsg_cpp::Ref<ffi::TestCppBase>>, jsg::Error> {
        ffi::TestCppBase::current(lock)
    }

    #[jsg_method]
    pub fn fail_with_type_error<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        greeter: jsg_cpp::Ref<ffi::TestCppGreeter>,
    ) -> Result<(), jsg::Error> {
        greeter.get(lock).fail_with_type_error(lock)
    }

    #[jsg_method]
    pub fn fail_with_quota_exceeded_error<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        greeter: jsg_cpp::Ref<ffi::TestCppGreeter>,
    ) -> Result<(), jsg::Error> {
        greeter.get(lock).fail_with_quota_exceeded_error(lock)
    }

    #[jsg_method]
    pub fn fail_with_dom_syntax_error<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        greeter: jsg_cpp::Ref<ffi::TestCppGreeter>,
    ) -> Result<(), jsg::Error> {
        greeter.get(lock).fail_with_dom_syntax_error(lock)
    }

    #[jsg_method]
    pub fn fail_with_js_error<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        greeter: jsg_cpp::Ref<ffi::TestCppGreeter>,
    ) -> Result<(), jsg::Error> {
        greeter.get(lock).fail_with_js_error(lock)
    }

    /// Greets with a C++ resource or describes options, as the union takes the value.
    #[jsg_method]
    pub fn greet_or_describe<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        value: OptionsOrGreeter,
    ) -> Result<String, jsg::Error> {
        match value {
            OptionsOrGreeter::Options(options) => {
                Ok(format!("options:{}", options.name.unwrap_or_default()))
            }
            OptionsOrGreeter::Greeter(greeter) => greeter.get(lock).greet(lock, "union"),
        }
    }

    /// Keeps a C++ resource in a traced field.
    #[jsg_method]
    pub fn hold(&self, lock: &mut jsg::Lock<'_>, holder: jsg_cpp::Ref<ffi::TestCppHolder>) {
        *self.held.borrow_mut(lock) = Some(holder);
    }

    /// The label, as a method and as a prototype property, for the parity suite's receivers.
    #[jsg_method]
    pub fn describe(&self) -> String {
        self.label.clone()
    }

    #[jsg_property(prototype, readonly)]
    pub fn get_label(&self) -> String {
        self.label.clone()
    }

    /// The held C++ resource, the same JavaScript object `hold()` was given.
    #[jsg_method]
    pub fn held(&self, lock: &mut jsg::Lock<'_>) -> Option<jsg_cpp::Ref<ffi::TestCppHolder>> {
        self.held.borrow().as_ref().map(|holder| holder.clone(lock))
    }
}

/// The Rust JSG side of the parity suite (`tests/parity.rs`), mirroring C++'s `ParityCppProbe`.
///
/// The `take` methods return what they unwrapped, so JavaScript can tell which object or value
/// that was. The `pick` methods take a union and return `[variant, payload]`: the name of the
/// variant that took the value, and what it holds as a JavaScript value.
#[jsg_resource]
pub struct ParityRustProbe;

/// The unions of `ParityRustProbe`'s `pick` methods, each with the variants of its C++
/// counterpart, in the same order.
///
/// A string variant is a `jsg::Wtf8String`, the counterpart of
/// C++'s `kj::String`, so that the union suite compares only which variant takes a value; the
/// strings suite compares `String` with `kj::String`.
#[jsg_oneof]
pub enum StringNumberBoolean {
    String(jsg::Wtf8String),
    Number(f64),
    Boolean(bool),
}

#[jsg_oneof]
pub enum NumberBoolean {
    Number(f64),
    Boolean(bool),
}

#[jsg_oneof]
pub enum GreeterOrString {
    Greeter(jsg_cpp::Ref<ffi::TestCppGreeter>),
    String(jsg::Wtf8String),
}

#[jsg_oneof]
pub enum HostOrString {
    Host(jsg::Rc<Host>),
    String(jsg::Wtf8String),
}

/// C++'s `ParityName`. Its field is a `jsg::Wtf8String`, `kj::String`'s counterpart, as are the
/// other string types the parity probes convert, but for the strings suite's `String` subjects.
#[jsg_struct]
pub struct ParityName {
    pub name: Option<jsg::Wtf8String>,
}

/// C++'s `ParityFields`: `type` is a Rust keyword, and `class` a C++ one.
#[jsg_struct]
pub struct ParityFields {
    pub r#type: Option<jsg::Wtf8String>,
    pub class: Option<jsg::Wtf8String>,
    pub two_words: Option<jsg::Wtf8String>,
}

/// C++'s `ParityCallbackHolder`.
#[jsg_struct]
pub struct ParityCallbackHolder {
    pub callback: jsg::Function<fn() -> v8::Value>,
}

#[jsg_oneof]
pub enum StructOrString {
    Struct(ParityName),
    String(jsg::Wtf8String),
}

#[jsg_oneof]
pub enum ArrayOrString {
    Array(Vec<jsg::Wtf8String>),
    String(jsg::Wtf8String),
}

#[jsg_oneof]
pub enum BytesOrString {
    Bytes(jsg::Bytes),
    String(jsg::Wtf8String),
}

/// What a `pick` method returns: `[variant, payload]`.
fn pick<'s>(
    lock: &mut jsg::Lock<'s>,
    variant: &str,
    payload: impl ToJS<'s>,
) -> Result<Vec<v8::Local<'s, v8::Value>>, jsg::Error> {
    Ok(vec![variant.to_js(lock)?, payload.to_js(lock)?])
}

#[jsg_resource]
impl ParityRustProbe {
    #[jsg_method]
    pub fn new_host(&self, lock: &mut jsg::Lock<'_>, label: String) -> jsg::Rc<Host> {
        jsg::Rc::new(
            lock,
            Host {
                label,
                held: jsg::RefCell::new(None),
                drops: HostDropCounter,
            },
        )
    }

    #[jsg_method]
    pub fn take_host(&self, host: jsg::Rc<Host>) -> jsg::Rc<Host> {
        host
    }

    #[jsg_method]
    pub fn take_greeter(
        &self,
        greeter: jsg_cpp::Ref<ffi::TestCppGreeter>,
    ) -> jsg_cpp::Ref<ffi::TestCppGreeter> {
        greeter
    }

    #[jsg_method]
    pub fn take_strings(&self, values: Vec<jsg::Wtf8String>) -> Vec<jsg::Wtf8String> {
        values
    }

    #[jsg_method]
    pub fn take_numbers(&self, values: Vec<f64>) -> Vec<f64> {
        values
    }

    #[jsg_method]
    pub fn take_string(&self, value: String) -> String {
        value
    }

    #[jsg_method]
    pub fn take_wtf8_string(&self, value: jsg::Wtf8String) -> jsg::Wtf8String {
        value
    }

    #[jsg_method]
    pub fn take_fields(&self, fields: ParityFields) -> ParityFields {
        fields
    }

    /// Calls the function with no arguments and returns what it returned.
    #[jsg_method]
    pub fn call_function<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        function: jsg::Function<fn() -> v8::Value>,
    ) -> Result<v8::Local<'s, v8::Value>, jsg::Error> {
        function.call(lock, ())
    }

    #[jsg_method]
    pub fn call_field<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        holder: ParityCallbackHolder,
    ) -> Result<v8::Local<'s, v8::Value>, jsg::Error> {
        holder.callback.call(lock, ())
    }

    #[jsg_method]
    pub fn pick_string_number_boolean<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        value: StringNumberBoolean,
    ) -> Result<Vec<v8::Local<'s, v8::Value>>, jsg::Error> {
        match value {
            StringNumberBoolean::String(s) => pick(lock, "string", s),
            StringNumberBoolean::Number(n) => pick(lock, "number", n),
            StringNumberBoolean::Boolean(b) => pick(lock, "boolean", b),
        }
    }

    #[jsg_method]
    pub fn pick_number_boolean<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        value: NumberBoolean,
    ) -> Result<Vec<v8::Local<'s, v8::Value>>, jsg::Error> {
        match value {
            NumberBoolean::Number(n) => pick(lock, "number", n),
            NumberBoolean::Boolean(b) => pick(lock, "boolean", b),
        }
    }

    #[jsg_method]
    pub fn pick_greeter_or_string<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        value: GreeterOrString,
    ) -> Result<Vec<v8::Local<'s, v8::Value>>, jsg::Error> {
        match value {
            GreeterOrString::Greeter(greeter) => pick(lock, "resource", greeter),
            GreeterOrString::String(s) => pick(lock, "string", s),
        }
    }

    #[jsg_method]
    pub fn pick_host_or_string<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        value: HostOrString,
    ) -> Result<Vec<v8::Local<'s, v8::Value>>, jsg::Error> {
        match value {
            HostOrString::Host(host) => pick(lock, "resource", host),
            HostOrString::String(s) => pick(lock, "string", s),
        }
    }

    #[jsg_method]
    pub fn pick_struct_or_string<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        value: StructOrString,
    ) -> Result<Vec<v8::Local<'s, v8::Value>>, jsg::Error> {
        match value {
            StructOrString::Struct(name) => pick(lock, "struct", name.name),
            StructOrString::String(s) => pick(lock, "string", s),
        }
    }

    #[jsg_method]
    pub fn pick_array_or_string<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        value: ArrayOrString,
    ) -> Result<Vec<v8::Local<'s, v8::Value>>, jsg::Error> {
        match value {
            ArrayOrString::Array(strings) => pick(lock, "array", strings),
            ArrayOrString::String(s) => pick(lock, "string", s),
        }
    }

    #[jsg_method]
    pub fn pick_bytes_or_string<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        value: BytesOrString,
    ) -> Result<Vec<v8::Local<'s, v8::Value>>, jsg::Error> {
        match value {
            BytesOrString::Bytes(bytes) => {
                let values: Vec<f64> = bytes.to_vec(lock).into_iter().map(f64::from).collect();
                pick(lock, "bytes", values)
            }
            BytesOrString::String(s) => pick(lock, "string", s),
        }
    }
}

/// # Safety
/// C++ calls this with the isolate locked, a context entered and a `HandleScope` open.
unsafe fn host_new(isolate: *mut ffi::Isolate, label: &str) -> ffi::MaybeLocal {
    // SAFETY: forwarded from the caller.
    unsafe {
        v8::run_ffi_callback(isolate, |lock| {
            jsg::Rc::new(
                lock,
                Host {
                    label: label.to_owned(),
                    held: jsg::RefCell::new(None),
                    drops: HostDropCounter,
                },
            )
            .to_js(lock)
        })
    }
}

/// # Safety
/// As for `host_new`, and `value` is a handle in the caller's scope.
unsafe fn host_is(isolate: *mut ffi::Isolate, value: ffi::Local) -> KjMaybe<bool> {
    // SAFETY: forwarded from the caller.
    unsafe { jsg::resource::ffi_is::<Host>(isolate, value) }
}

/// # Safety
/// As for `host_is`.
unsafe fn host_describe(isolate: *mut ffi::Isolate, host: ffi::Local) -> ffi::MaybeLocal {
    // SAFETY: forwarded from the caller.
    unsafe {
        v8::run_ffi_callback(isolate, |lock| {
            // SAFETY: `host` is a handle in the caller's scope, which `lock` stands for.
            let host = v8::Local::<v8::Value>::from_ffi(host);
            let host = <jsg::Rc<Host> as jsg::FromJS>::from_js(lock, host)?;
            format!("Host({})", host.get(lock).label).to_js(lock)
        })
    }
}
