// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! [`Function<S>`], a JavaScript function with a typed signature, as C++ JSG's
//! `jsg::Function<Ret(Args...)>` is.
//!
//! The signature `S` is a Rust function pointer type, so a C++ signature typedef has a direct
//! counterpart:
//!
//! ```ignore
//! // using ScheduledHandler = kj::Promise<void>(jsg::Ref<ScheduledController> controller,
//! //     jsg::Value env, jsg::Optional<jsg::Ref<ExecutionContext>> ctx);
//! type ScheduledHandler = fn(
//!     jsg::Rc<ScheduledController>,
//!     v8::Value,
//!     Option<jsg::Rc<ExecutionContext>>,
//! ) -> TracedPromise<()>;
//!
//! #[jsg_struct]
//! struct ExportedHandler {
//!     pub scheduled: jsg::LenientOption<jsg::Function<ScheduledHandler>>,
//! }
//!
//! if let Some(scheduled) = handler.scheduled.as_ref() {
//!     let promise: jsg::Promise<'s, ()> = scheduled.call(lock, (controller, env, ctx))?;
//! }
//! ```
//!
//! A signature outlives every scope, so it can't name a `Local<'s, T>` or a `Promise<'s, T>`. It
//! names their scope-free forms instead, and [`Function::call`] takes and returns the scoped
//! forms:
//!
//! | In the signature            | `call` takes or returns     | C++ JSG                     |
//! | --------------------------- | --------------------------- | --------------------------- |
//! | `v8::Value`, `v8::Object`,  | `Local<'s, v8::Value>`, ... | `jsg::Value`, `v8::Local`   |
//! | `v8::Function`              |                             |                             |
//! | `TracedPromise<T>` (result) | `Promise<'s, T>`            | `jsg::Promise<T>`           |
//! | `()` (result)               | `()`, the result discarded  | `void`                      |
//! | any other type, such as     | the same type               | the same type               |
//! | `String`, `Rc<R>`, `Option` |                             |                             |
//!
//! A `TracedPromise<T>` result converts what the function returns as a `Promise<'s, T>`
//! argument does: a value that isn't a promise becomes a resolved one, as C++ JSG converts
//! the result of a `jsg::Function` returning `jsg::Promise<T>`. A result that isn't of its type
//! fails as C++ JSG's does, with "Callback returned incorrect type; expected '...'".
//!
//! As C++ JSG's does, a function keeps the object it was converted from as its receiver, which
//! [`Function::call`] passes as `this`: a `#[jsg_struct]`'s object for a field, or a `Dict`'s for
//! a value, and otherwise, as for a method argument, the global object. See
//! `FromJS::try_from_js_in`.

use std::marker::PhantomData;

use crate::Error;
use crate::FromJS;
use crate::Lock;
use crate::PromiseArgument;
use crate::ToJS;
use crate::Traced;
use crate::TracedPromise;
use crate::TypeErrorContext;
use crate::TypeInfo;
use crate::rtti;
use crate::v8;
use crate::v8::Local;

/// A type that a [`Signature`] names as an argument.
///
/// Implemented for every `'static` type that converts to JavaScript, which `call` takes as it is,
/// and for the markers `v8::Value`, `v8::Object` and `v8::Function`, which `call` takes as a
/// `Local` of that type.
#[diagnostic::on_unimplemented(
    message = "`{Self}` can't be an argument of a `jsg::Function` signature",
    note = "a signature names a type that converts to JavaScript and has `TypeInfo`, or a handle \
            marker such as `v8::Value` instead of a `Local`; see the table in `jsg::function`"
)]
pub trait FunctionArgument: 'static {
    /// What [`Function::call`] takes for this argument.
    type Local<'s>;

    #[doc(hidden)]
    fn argument_to_js<'s>(
        lock: &mut Lock<'s>,
        value: Self::Local<'s>,
    ) -> crate::Result<Local<'s, v8::Value>>;

    #[doc(hidden)]
    fn describe_argument(cx: &mut rtti::Context) -> rtti::Type;
}

impl<T> FunctionArgument for T
where
    T: 'static + TypeInfo + for<'s> ToJS<'s>,
{
    type Local<'s> = Self;

    fn argument_to_js<'s>(lock: &mut Lock<'s>, value: Self) -> crate::Result<Local<'s, v8::Value>> {
        value.to_js(lock)
    }

    fn describe_argument(cx: &mut rtti::Context) -> rtti::Type {
        T::describe(cx)
    }
}

/// A type that a [`Signature`] names as its result.
///
/// Implemented for `()`, which discards the result, for every `'static` type that converts from
/// JavaScript to itself, for the markers `v8::Value`, `v8::Object` and `v8::Function`, which
/// `call` returns as a `Local` of that type, and for `TracedPromise<T>`, which `call` returns as
/// a `Promise<'s, T>`.
#[diagnostic::on_unimplemented(
    message = "`{Self}` can't be the result of a `jsg::Function` signature",
    note = "a signature names `()`, a type that converts from JavaScript to itself and has \
            `TypeInfo`, a handle marker such as `v8::Value` instead of a `Local`, or \
            `TracedPromise<T>` instead of a `Promise`; see the table in `jsg::function`"
)]
pub trait FunctionResult: 'static {
    /// What [`Function::call`] returns.
    type Local<'s>;

    #[doc(hidden)]
    fn result_from_js<'s>(
        lock: &mut Lock<'s>,
        value: Local<'s, v8::Value>,
    ) -> crate::Result<Self::Local<'s>>;

    #[doc(hidden)]
    fn describe_result(cx: &mut rtti::Context) -> rtti::Type;
}

/// Coexists with the impl for every type that converts from JavaScript only because `()` does
/// not convert from JavaScript.
impl FunctionResult for () {
    type Local<'s> = ();

    fn result_from_js<'s>(_lock: &mut Lock<'s>, _value: Local<'s, v8::Value>) -> crate::Result<()> {
        Ok(())
    }

    fn describe_result(_cx: &mut rtti::Context) -> rtti::Type {
        rtti::Type::Void
    }
}

impl<T> FunctionResult for T
where
    T: 'static + TypeInfo + for<'s> FromJS<'s, ResultType = T>,
{
    type Local<'s> = Self;

    fn result_from_js<'s>(lock: &mut Lock<'s>, value: Local<'s, v8::Value>) -> crate::Result<Self> {
        callback_result::<T>(lock, value)
    }

    fn describe_result(cx: &mut rtti::Context) -> rtti::Type {
        T::describe(cx)
    }
}

/// Coexists with the impl for every type that converts from JavaScript only because
/// `TracedPromise<T>` does not convert from JavaScript.
impl<T: PromiseArgument + TypeInfo> FunctionResult for TracedPromise<T> {
    type Local<'s> = crate::Promise<'s, T>;

    fn result_from_js<'s>(
        lock: &mut Lock<'s>,
        value: Local<'s, v8::Value>,
    ) -> crate::Result<crate::Promise<'s, T>> {
        callback_result::<crate::Promise<'s, T>>(lock, value)
    }

    fn describe_result(cx: &mut rtti::Context) -> rtti::Type {
        rtti::Type::Promise(Box::new(T::describe(cx)))
    }
}

/// Converts what a function returned to `T`, as C++ JSG unwraps the result of a `jsg::Function`:
/// a value that isn't a `T` fails with the callback-return message, while an error from
/// converting one passes through.
fn callback_result<'s, T: FromJS<'s>>(
    lock: &mut Lock<'s>,
    value: Local<'s, v8::Value>,
) -> crate::Result<T::ResultType> {
    T::try_from_js(lock, value)?
        .ok_or_else(|| Error::new_incorrect_type(TypeErrorContext::CallbackReturn, &T::type_name()))
}

/// Implements [`FunctionArgument`] and [`FunctionResult`] for markers of handles that convert
/// to and from a `Local` of the marker. These coexist with the blanket impls only because the
/// markers convert neither way themselves; their `Local`s do.
macro_rules! impl_handle_marker {
    ($($marker:ident),*) => {
        $(
            impl FunctionArgument for v8::$marker {
                type Local<'s> = Local<'s, v8::$marker>;

                fn argument_to_js<'s>(
                    _lock: &mut Lock<'s>,
                    value: Local<'s, v8::$marker>,
                ) -> crate::Result<Local<'s, v8::Value>> {
                    Ok(value.into())
                }

                fn describe_argument(cx: &mut rtti::Context) -> rtti::Type {
                    <v8::$marker as TypeInfo>::describe(cx)
                }
            }

            impl FunctionResult for v8::$marker {
                type Local<'s> = Local<'s, v8::$marker>;

                fn result_from_js<'s>(
                    lock: &mut Lock<'s>,
                    value: Local<'s, v8::Value>,
                ) -> crate::Result<Local<'s, v8::$marker>> {
                    callback_result::<Local<'s, v8::$marker>>(lock, value)
                }

                fn describe_result(cx: &mut rtti::Context) -> rtti::Type {
                    <v8::$marker as TypeInfo>::describe(cx)
                }
            }
        )*
    };
}

// The handle markers a signature can name. Rust can't tell a marker from a blanket-impl type
// (a generic impl would overlap those), so this list is kept by hand: a marker added to
// `impl_handle_from_js!` in `wrappable.rs` can be named in a signature only once it is
// added here too, and a promise result of one also needs a `PromiseValue` impl in
// `typed_promise.rs`.
impl_handle_marker!(Value, Object, Function);

/// The signature of a [`Function`]: a function pointer type `fn(A, B, ...) -> R`, whose
/// arguments are [`FunctionArgument`]s and whose result is a [`FunctionResult`].
#[diagnostic::on_unimplemented(
    message = "`{Self}` is not a `jsg::Function` signature",
    note = "a signature is a function pointer type `fn(A, B, ...) -> R` of at most six \
            arguments, each a `FunctionArgument`, and a `FunctionResult`; see the table in \
            `jsg::function`"
)]
pub trait Signature: 'static {
    /// What [`Function::call`] takes: a tuple of each argument's
    /// [`FunctionArgument::Local`].
    type Args<'s>;

    /// What [`Function::call`] returns.
    type Result<'s>;

    #[doc(hidden)]
    fn call<'s>(
        lock: &mut Lock<'s>,
        function: Local<'s, v8::Function>,
        receiver: Option<Local<'s, v8::Value>>,
        args: Self::Args<'s>,
    ) -> crate::Result<Self::Result<'s>>;

    #[doc(hidden)]
    fn describe_signature(cx: &mut rtti::Context) -> rtti::Type;
}

macro_rules! impl_signature {
    ($($arg:ident $value:ident),*) => {
        impl<$($arg: FunctionArgument,)* R: FunctionResult> Signature for fn($($arg),*) -> R {
            type Args<'s> = ($($arg::Local<'s>,)*);
            type Result<'s> = R::Local<'s>;

            fn call<'s>(
                lock: &mut Lock<'s>,
                function: Local<'s, v8::Function>,
                receiver: Option<Local<'s, v8::Value>>,
                ($($value,)*): Self::Args<'s>,
            ) -> crate::Result<R::Local<'s>> {
                // V8 can't be entered while an exception or a termination is pending, so the
                // call would fail with a pending error (see `v8::call_into_js`). Fail before
                // converting the arguments, so that an error from a conversion, such as a
                // string too long for V8, can't take the place of the pending exception.
                if lock.is_execution_terminating() || lock.has_pending_exception() {
                    return Err(Error::pending());
                }
                // Converted in order, as C++ JSG converts the arguments of a `jsg::Function`.
                let argv = [$($arg::argument_to_js(lock, $value)?),*];
                let result = function.call(lock, receiver, &argv)?;
                R::result_from_js(lock, result)
            }

            fn describe_signature(cx: &mut rtti::Context) -> rtti::Type {
                rtti::Type::Function {
                    args: vec![$($arg::describe_argument(cx)),*],
                    result: Box::new(R::describe_result(cx)),
                }
            }
        }
    };
}

impl_signature!();
impl_signature!(A1 a1);
impl_signature!(A1 a1, A2 a2);
impl_signature!(A1 a1, A2 a2, A3 a3);
impl_signature!(A1 a1, A2 a2, A3 a3, A4 a4);
impl_signature!(A1 a1, A2 a2, A3 a3, A4 a4, A5 a5);
impl_signature!(A1 a1, A2 a2, A3 a3, A4 a4, A5 a5, A6 a6);

/// A persistent handle to a JavaScript function with the typed signature `S`, as C++ JSG's
/// `jsg::Function<Ret(Args...)>` is; see the [module docs](self).
///
/// It converts from a JavaScript function and nothing else, failing with a `TypeError`, so a
/// `LenientOption<Function<S>>` field ignores a value that isn't a function. It keeps the object
/// it was converted from as its receiver (see the [module docs](self)). The GC traces both, so
/// it can be a field of a resource or a `#[jsg_struct]`.
///
/// [`Function::call`] runs JavaScript while it borrows the function, so a resource that keeps one
/// in a `RefCell` takes a [`Function::clone`] out of the cell and calls that: the JavaScript may
/// call back into the resource and borrow the cell mutably. Each call leaves its argument and
/// result handles in the caller's `HandleScope`, as the result's `Local` must; a caller that calls
/// in a loop opens a scope for each call.
pub struct Function<S: Signature> {
    handle: v8::TracedGlobal<v8::Function>,
    receiver: v8::TracedGlobal<v8::Object>,
    _signature: PhantomData<fn() -> S>,
}

impl<S: Signature> Function<S> {
    /// Takes `function` as a function of signature `S`, with the global object as its receiver,
    /// as a method argument is. Nothing checks that it is one: the arguments and result are
    /// converted at each call.
    pub fn new(lock: &mut Lock<'_>, function: Local<'_, v8::Function>) -> Self {
        let receiver = lock.global_object();
        Self::with_receiver(lock, function, receiver)
    }

    /// Takes `function` as a function of signature `S`, with `receiver` as its receiver, as a
    /// function read from `receiver` is.
    pub fn with_receiver(
        lock: &mut Lock<'_>,
        function: Local<'_, v8::Function>,
        receiver: Local<'_, v8::Object>,
    ) -> Self {
        Self {
            handle: v8::TracedGlobal::new(lock, function),
            receiver: v8::TracedGlobal::new(lock, receiver),
            _signature: PhantomData,
        }
    }

    /// The function, in the scope of `lock`.
    pub fn as_local<'s>(&self, lock: &mut Lock<'s>) -> Local<'s, v8::Function> {
        self.handle.as_local(lock)
    }

    /// Calls the function with its receiver as `this`, as C++ JSG calls a `jsg::Function`.
    ///
    /// # Errors
    ///
    /// As [`Local<Function>::call`](v8::Local::call) fails, or if converting an argument or the
    /// result fails.
    pub fn call<'s>(&self, lock: &mut Lock<'s>, args: S::Args<'s>) -> crate::Result<S::Result<'s>> {
        let function = self.as_local(lock);
        let receiver = self.receiver.as_local(lock);
        S::call(lock, function, Some(receiver.into()), args)
    }

    /// Calls the function with `this` set to `receiver` instead of its own receiver.
    ///
    /// # Errors
    ///
    /// As for [`Function::call`].
    pub fn call_with_receiver<'s>(
        &self,
        lock: &mut Lock<'s>,
        receiver: Local<'s, v8::Value>,
        args: S::Args<'s>,
    ) -> crate::Result<S::Result<'s>> {
        let function = self.as_local(lock);
        S::call(lock, function, Some(receiver), args)
    }

    /// Another handle to the same function.
    #[must_use]
    pub fn clone(&self, lock: &mut Lock<'_>) -> Self {
        Self {
            handle: self.handle.clone(lock),
            receiver: self.receiver.clone(lock),
            _signature: PhantomData,
        }
    }
}

impl<S: Signature> Traced for Function<S> {
    fn trace(&self, visitor: &mut crate::GcVisitor) {
        self.handle.trace(visitor);
        self.receiver.trace(visitor);
    }
}

/// Edges to the function and its receiver in the V8 heap, as C++ reports a `jsg::Function`.
impl<S: Signature> crate::MemoryInfo for Function<S> {
    fn track_as_field(
        &self,
        tracker: &mut crate::MemoryTracker<'_>,
        edge_name: Option<&'static std::ffi::CStr>,
    ) {
        self.handle.track_as_field(tracker, edge_name);
        self.receiver.track_as_field(tracker, edge_name);
    }
}

impl<S: Signature> crate::Type for Function<S> {
    const UNION_TYPES: crate::UnionTypes = <v8::Function as crate::Type>::UNION_TYPES;
    const UNION_NAMES: &'static [&'static str] = <v8::Function as crate::Type>::UNION_NAMES;

    fn class_name() -> &'static str {
        <v8::Function as crate::Type>::class_name()
    }
}

impl<'s, S: Signature> ToJS<'s> for Function<S> {
    fn to_js(self, lock: &mut Lock<'s>) -> crate::Result<Local<'s, v8::Value>> {
        Ok(self.as_local(lock).into())
    }
}

impl<'s, S: Signature> FromJS<'s> for Function<S> {
    type ResultType = Self;

    const UNION_MEMBER: crate::UnionMember = <Local<'s, v8::Function> as FromJS<'s>>::UNION_MEMBER;

    // The name C++ JSG gives `jsg::Function` in its errors, unlike a bare `v8::Function`'s
    // "Function".
    fn type_name() -> String {
        "function".to_owned()
    }

    fn from_js(lock: &mut Lock<'s>, value: Local<'s, v8::Value>) -> crate::Result<Self> {
        let type_of = value.type_of(lock);
        Self::try_from_js(lock, value)?.ok_or_else(|| {
            Error::new_type_error(format!(
                "Expected {} but got {type_of}",
                <Self as FromJS<'s>>::type_name()
            ))
        })
    }

    fn try_from_js(
        lock: &mut Lock<'s>,
        value: Local<'s, v8::Value>,
    ) -> crate::Result<Option<Self>> {
        Self::try_from_js_in(lock, value, None)
    }

    // As C++ JSG's FunctionWrapper does, keeps `parent` as the receiver, or the global object.
    fn try_from_js_in(
        lock: &mut Lock<'s>,
        value: Local<'s, v8::Value>,
        parent: Option<Local<'s, v8::Object>>,
    ) -> crate::Result<Option<Self>> {
        let Ok(function) = Local::<v8::Function>::try_from(value) else {
            return Ok(None);
        };
        let receiver = parent.unwrap_or_else(|| lock.global_object());
        Ok(Some(Self::with_receiver(lock, function, receiver)))
    }
}

/// As C++ describes a `jsg::Function<Ret(Args...)>`: by its argument and result types.
impl<S: Signature> TypeInfo for Function<S> {
    fn describe(cx: &mut rtti::Context) -> rtti::Type {
        S::describe_signature(cx)
    }
}
