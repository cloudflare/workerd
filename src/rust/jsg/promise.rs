// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! JavaScript promises: the [`Promise`] and [`PromiseResolver`] handles, which `jsg::v8`
//! exports with the other handle types.

#![allow(
    unsafe_code,
    reason = "settles and reacts to promises through the V8 FFI"
)]

use crate::Error;
use crate::FromJS;
use crate::Lock;
use crate::Traced;
use crate::UnitType;
use crate::v8::Function;
use crate::v8::FunctionCallbackInfo;
use crate::v8::Local;
use crate::v8::Object;
use crate::v8::PromiseState;
use crate::v8::Value;
use crate::v8::ffi;

/// Marker for a `v8::Promise` handle.
///
/// A Rust method returns a promise like any other handle, as a `Local<'s, Promise>`, and
/// settles it through a [`PromiseResolver`], now or from a later call that holds the resolver in a
/// [`TracedGlobal`](crate::v8::TracedGlobal). [`Local::then`], [`Local::catch`] and
/// [`Local::then_or_catch`] react to a promise with Rust callbacks, which run as microtasks like
/// the reactions JavaScript registers.
///
/// An operation fails when V8 does and leaves an exception pending: a termination, or an
/// exception that a promise hook threw. It then returns an error for which [`Error::is_pending`]
/// is true, as [`Local::<Function>::call`] does, so that returning it propagates the exception.
///
/// The handles are untyped, like C++ JSG's `JsPromise`: values are JavaScript values, converted
/// with [`ToJS`](crate::ToJS) and [`FromJS`] at the edges. The counterpart of C++ JSG's typed
/// `jsg::Promise<T>`, which carries Rust values, is [`jsg::Promise`](crate::Promise).
pub struct Promise;

/// Marker for a `v8::Promise::Resolver` handle: the capability to settle one promise.
///
/// Unlike a [`Promise`], a resolver does not convert to a JavaScript value, so it cannot reach
/// JavaScript, which only ever sees the promise.
pub struct PromiseResolver;

impl PromiseResolver {
    /// Creates a pending promise and the resolver that settles it.
    ///
    /// # Errors
    ///
    /// Fails, leaving an exception pending, if V8 does; see [`Promise`].
    pub fn new<'s>(lock: &mut Lock<'s>) -> crate::Result<Local<'s, Self>> {
        // SAFETY: lock guarantees the isolate is locked and a HandleScope is active; a
        // non-empty handle is a resolver V8 created in the lock's scope.
        unsafe { Local::from_ffi_maybe(ffi::promise_resolver_new(lock.isolate().as_ffi())) }
            .ok_or_else(Error::pending)
    }
}

impl<'s> Local<'s, PromiseResolver> {
    /// The promise this resolver settles.
    pub fn promise(self) -> Local<'s, Promise> {
        // SAFETY: self is a valid resolver handle; the promise lives in the same scope.
        unsafe { Local::from_ffi(ffi::local_promise_resolver_promise(self.raw())) }
    }

    /// Resolves the promise with `value`, like the `resolve` function of `new Promise()`: a
    /// thenable `value` is followed, and settling an already-settled promise does nothing.
    ///
    /// Following a thenable reads its `then` property, which can run JavaScript. If that
    /// throws, the promise is rejected with the exception.
    ///
    /// # Errors
    ///
    /// Fails, leaving an exception pending, if V8 does; see [`Promise`].
    pub fn resolve(self, lock: &mut Lock<'s>, value: Local<'s, Value>) -> crate::Result<()> {
        self.debug_assert_isolate(lock);
        value.debug_assert_isolate(lock);
        // SAFETY: lock guarantees the isolate is locked and a HandleScope is active; self and
        // value are valid handles.
        unsafe {
            ffi::local_promise_resolver_resolve(lock.isolate().as_ffi(), self.raw(), value.raw())
        }
        .then_some(())
        .ok_or_else(Error::pending)
    }

    /// Rejects the promise with `reason`. Settling an already-settled promise does nothing.
    ///
    /// # Errors
    ///
    /// Fails, leaving an exception pending, if V8 does; see [`Promise`].
    pub fn reject(self, lock: &mut Lock<'s>, reason: Local<'s, Value>) -> crate::Result<()> {
        self.debug_assert_isolate(lock);
        reason.debug_assert_isolate(lock);
        // SAFETY: lock guarantees the isolate is locked and a HandleScope is active; self and
        // reason are valid handles.
        unsafe {
            ffi::local_promise_resolver_reject(lock.isolate().as_ffi(), self.raw(), reason.raw())
        }
        .then_some(())
        .ok_or_else(Error::pending)
    }

    /// Rejects the promise with the exception that throwing `err` would throw; see
    /// [`Lock::exception`].
    ///
    /// # Errors
    ///
    /// Fails, leaving an exception pending, if V8 does; see [`Promise`]. Returns
    /// `err` itself, rejecting nothing, if [`Error::is_pending`] is true for it.
    pub fn reject_with_error(self, lock: &mut Lock<'s>, err: &Error) -> crate::Result<()> {
        let reason = lock.exception(err)?;
        self.reject(lock, reason)
    }
}

impl Promise {
    /// A promise resolved with `value`, like `Promise.resolve(value)`: a promise is returned
    /// unchanged and a thenable is followed.
    ///
    /// Unlike `Promise.resolve(value)`, which returns a promise unchanged only if its
    /// `constructor` is the current realm's `Promise`, this returns any promise unchanged,
    /// including an instance of a subclass and a promise from another context, as C++ JSG does
    /// for its promise arguments.
    ///
    /// # Errors
    ///
    /// Fails, leaving an exception pending, if V8 does; see [`Promise`].
    pub fn resolved<'s>(
        lock: &mut Lock<'s>,
        value: Local<'s, Value>,
    ) -> crate::Result<Local<'s, Self>> {
        if let Ok(promise) = Local::<Self>::try_from(value) {
            return Ok(promise);
        }
        Self::new_resolved(lock, value)
    }

    /// A new promise resolved with `value`, even if `value` is a promise, which it then follows.
    /// The same as resolving a new [`PromiseResolver`] with `value`, in one call to C++.
    pub(crate) fn new_resolved<'s>(
        lock: &Lock<'s>,
        value: Local<'s, Value>,
    ) -> crate::Result<Local<'s, Self>> {
        value.debug_assert_isolate(lock);
        // SAFETY: lock guarantees the isolate is locked, with a context entered and a HandleScope
        // open; `value` is a handle in the lock's scope, and a non-empty result is a promise in
        // that scope.
        unsafe {
            Local::from_ffi_maybe(ffi::promise_resolved(lock.isolate().as_ffi(), value.raw()))
        }
        .ok_or_else(Error::pending)
    }

    /// A promise rejected with `reason`, like `Promise.reject(reason)`.
    ///
    /// # Errors
    ///
    /// Fails, leaving an exception pending, if V8 does; see [`Promise`].
    pub fn rejected<'s>(
        lock: &mut Lock<'s>,
        reason: Local<'s, Value>,
    ) -> crate::Result<Local<'s, Self>> {
        let resolver = PromiseResolver::new(lock)?;
        resolver.reject(lock, reason)?;
        Ok(resolver.promise())
    }

    /// A promise rejected with the exception that throwing `err` would throw; see
    /// [`Lock::exception`].
    ///
    /// # Errors
    ///
    /// Fails, leaving an exception pending, if V8 does; see [`Promise`]. Returns
    /// `err` itself if [`Error::is_pending`] is true for it.
    pub fn rejected_with_error<'s>(
        lock: &mut Lock<'s>,
        err: &Error,
    ) -> crate::Result<Local<'s, Self>> {
        let reason = lock.exception(err)?;
        Self::rejected(lock, reason)
    }
}

/// The data of a promise's reactions, which the first of them to run drops once it returns, as
/// C++ JSG drops a `ThenCatchPair`: a promise settles once, so the other can no longer run. Until
/// then, the garbage collector traces it through the reactions.
struct ReactionData<T>(crate::RefCell<Option<T>>);

impl<T: Traced> Traced for ReactionData<T> {
    fn trace(&self, visitor: &mut crate::GcVisitor) {
        self.0.trace(visitor);
    }
}

/// The callback of a reaction that [`Local::then`], [`Local::catch`] or
/// [`Local::then_or_catch`] registers: calls `F` with the reaction's data and its argument, the
/// fulfillment value or rejection reason, then drops the data.
fn react<'a, T, F>(
    lock: &mut Lock<'a>,
    data: &ReactionData<T>,
    args: &mut FunctionCallbackInfo<'a>,
) -> Result<Local<'a, Value>, Error>
where
    T: Traced + 'static,
    F: UnitType
        + 'static
        + for<'b> Fn(&mut Lock<'b>, &T, Local<'b, Value>) -> Result<Local<'b, Value>, Error>,
{
    // SAFETY: `then`, `catch` and `then_or_catch` were handed a value of `F`.
    let f = unsafe { crate::scope::unit_value::<F>() };
    // The data stays in the cell, where the garbage collector traces it, while `f` runs.
    let result = match data.0.borrow().as_ref() {
        Some(data) => f(lock, data, args.get(0)),
        // Only one of the reactions sharing the data ever runs, and only once: V8 never exposes
        // the reaction functions to JavaScript, and a promise settles once.
        None => unreachable!("a promise reaction ran after another reaction to the promise"),
    };
    // Dropped after the borrow ends, so that what its drop does cannot find the cell borrowed.
    let data = data.0.borrow_mut(lock).take();
    drop(data);
    result
}

/// The callback of a function created with reaction data `T` that calls the reaction `F`.
fn reaction<T, F>() -> crate::RawFunctionCallback
where
    T: Traced + 'static,
    F: UnitType
        + 'static
        + for<'b> Fn(&mut Lock<'b>, &T, Local<'b, Value>) -> Result<Local<'b, Value>, Error>,
{
    Function::callback::<ReactionData<T>, _>(react::<T, F>)
}

/// The reaction [`Local::catch`] registers for a fulfillment: resolves the derived promise with
/// it, as C++ JSG's `identityPromiseContinuation()` does.
#[expect(
    clippy::unnecessary_wraps,
    reason = "has the signature of a reaction, which can fail"
)]
fn pass_fulfillment<'a, T>(
    _lock: &mut Lock<'a>,
    _data: &T,
    value: Local<'a, Value>,
) -> Result<Local<'a, Value>, Error> {
    Ok(value)
}

/// The reaction [`Local::then`] registers for a rejection: passes it through.
fn pass_rejection<'a, T>(
    lock: &mut Lock<'a>,
    _data: &T,
    reason: Local<'a, Value>,
) -> Result<Local<'a, Value>, Error> {
    // SAFETY: `lock` guarantees the isolate is locked; `reason` is a handle in its scope.
    unsafe { ffi::isolate_throw_exception(lock.isolate().as_ffi(), reason.into_ffi()) };
    Err(Error::pending())
}

/// The callback of a reaction that [`Local::then_conversion`] registers: calls `F` with the
/// fulfillment value.
fn conversion_reaction<'a, F>(lock: &mut Lock<'a>, args: &mut FunctionCallbackInfo<'a>)
where
    F: UnitType
        + 'static
        + for<'b> Fn(&mut Lock<'b>, Local<'b, Value>) -> Result<Local<'b, Value>, Error>,
{
    // SAFETY: `then_conversion` was handed a value of `F`.
    let f = unsafe { crate::scope::unit_value::<F>() };
    match f(lock, args.get(0)) {
        Ok(value) => args.set_return_value(value),
        Err(err) => lock.throw_exception(&err),
    }
}

impl<'s> Local<'s, Promise> {
    /// The promise's state.
    pub fn state(self) -> PromiseState {
        // SAFETY: self is a valid promise handle.
        unsafe { ffi::local_promise_state(self.raw()) }
    }

    /// The fulfillment value or rejection reason, or `None` while the promise is pending.
    pub fn result(self, _lock: &mut Lock<'s>) -> Option<Local<'s, Value>> {
        if self.state() == PromiseState::Pending {
            return None;
        }
        // SAFETY: self is a valid promise handle, which is not pending, and the result is a
        // handle in the lock's scope.
        Some(unsafe { Local::from_ffi(ffi::local_promise_result(self.raw())) })
    }

    /// Marks the promise as handled, so that its rejection is not reported as unhandled.
    pub fn mark_as_handled(self) {
        // SAFETY: self is a valid promise handle.
        unsafe { ffi::local_promise_mark_as_handled(self.raw()) }
    }

    /// Whether the promise has a reaction or was marked as handled, so that its rejection is not
    /// reported as unhandled.
    pub fn has_handler(self) -> bool {
        // SAFETY: self is a valid promise handle.
        unsafe { ffi::local_promise_has_handler(self.raw()) }
    }

    /// Registers `on_fulfilled` to run when the promise is fulfilled, like
    /// `promise.then(onFulfilled)`, and returns the promise for its result. A rejection passes
    /// through to the returned promise unchanged.
    ///
    /// The callback runs as a microtask, with `data` and the fulfillment value. An `Ok` value
    /// resolves the returned promise (a promise or thenable is followed) and an `Err` rejects it
    /// with the exception that throwing it would throw. A panic throws an internal error and
    /// terminates execution, as in a `#[jsg_method]`.
    ///
    /// Unlike `promise.then()`, this neither looks up `then` nor reads `promise.constructor`, so
    /// no JavaScript runs until the promise settles.
    ///
    /// As with [`Function::new`], the callback must capture nothing, which a compile-time
    /// assertion checks, and whatever it needs comes from `data`. As in C++ JSG, `data` is
    /// dropped once a reaction to the promise has run: after the callback returns, or once a
    /// rejection has passed through. The callback can rely on `data` being traced while it runs.
    /// If no reaction ever runs, as when the promise never settles, execution is terminated or
    /// the isolate is torn down, or if the callback panics, the garbage collector drops `data`
    /// once the reactions are unreachable, or the teardown does. Until then the garbage collector
    /// traces `data`, so it may hold `TracedGlobal`s and `jsg::Rc`s, including ones that lead
    /// back to the promise. It must be their only owner that the garbage collector traces: to
    /// share a resource's state, hold a `jsg::Rc` or `jsg::Weak` to the resource.
    ///
    /// # Errors
    ///
    /// Fails, leaving an exception pending, if V8 does; see [`Promise`].
    pub fn then<T, F>(self, lock: &mut Lock<'s>, data: T, on_fulfilled: F) -> crate::Result<Self>
    where
        T: Traced + 'static,
        F: UnitType
            + 'static
            + for<'a> Fn(&mut Lock<'a>, &T, Local<'a, Value>) -> Result<Local<'a, Value>, Error>,
    {
        // As C++ JSG does, a rejection passes through a reaction of its own, so that `data` is
        // dropped then too.
        self.then_or_catch(lock, data, on_fulfilled, pass_rejection::<T>)
    }

    /// Registers `on_rejected` to run when the promise is rejected, like
    /// `promise.catch(onRejected)`, and returns the promise for its result. A fulfillment
    /// resolves the returned promise.
    ///
    /// Like [`Local::then`] otherwise, with the rejection reason as the callback's argument, and
    /// `data` dropped once a fulfillment has passed through. Unlike `promise.catch()`, this does
    /// not call `promise.then`. Registering `on_rejected` marks the promise as handled, as in
    /// JavaScript.
    ///
    /// As with C++ JSG's `catch_()`, the fulfillment passes through a reaction that returns it,
    /// so the returned promise is resolved with the value rather than fulfilled with it: if the
    /// value is an object, its `then` is read, and a thenable is followed. A getter or Proxy can
    /// therefore run JavaScript then, and even reject the returned promise.
    ///
    /// # Errors
    ///
    /// Fails, leaving an exception pending, if V8 does; see [`Promise`].
    pub fn catch<T, R>(self, lock: &mut Lock<'s>, data: T, on_rejected: R) -> crate::Result<Self>
    where
        T: Traced + 'static,
        R: UnitType
            + 'static
            + for<'a> Fn(&mut Lock<'a>, &T, Local<'a, Value>) -> Result<Local<'a, Value>, Error>,
    {
        // As C++ JSG does, a fulfillment passes through a reaction of its own, so that `data` is
        // dropped then too.
        self.then_or_catch(lock, data, pass_fulfillment::<T>, on_rejected)
    }

    /// Registers `on_fulfilled` to run with the fulfillment value, and returns the promise for
    /// what it returns, as C++ JSG's `PromiseWrapper` adds the reactions that convert a promise's
    /// value (`thenWrap()`, `thenUnwrap()`): one function, with `data` as its V8 data, which it
    /// keeps alive until the promise settles, and no reaction for a rejection, which passes
    /// through. `on_fulfilled` doesn't see `data`, and must capture nothing.
    pub(crate) fn then_conversion<F>(
        self,
        lock: &Lock<'s>,
        data: Local<'s, Value>,
        on_fulfilled: F,
    ) -> crate::Result<Self>
    where
        F: UnitType
            + 'static
            + for<'a> Fn(&mut Lock<'a>, Local<'a, Value>) -> Result<Local<'a, Value>, Error>,
    {
        self.debug_assert_isolate(lock);
        let _ = on_fulfilled;
        let callback = crate::function_callback(conversion_reaction::<F>);
        // SAFETY: lock guarantees the isolate is locked, with a context entered and a HandleScope
        // open; `callback` is a V8 function callback, `data` and `self` are handles in the lock's
        // scope, and a non-empty result is a promise in that scope.
        unsafe {
            Local::from_ffi_maybe(ffi::local_promise_then_callback(
                lock.isolate().as_ffi(),
                self.raw(),
                callback as usize,
                data.raw(),
            ))
        }
        .ok_or_else(Error::pending)
    }

    /// A promise that follows this one through a reaction that passes on its value, as C++ JSG
    /// follows a promise that a method returns: it settles one microtask after this one, with
    /// the same value or reason. Unlike [`Local::then`], it allocates no data and registers no
    /// rejection reaction.
    ///
    /// # Errors
    ///
    /// Fails, leaving an exception pending, if V8 does; see [`Promise`].
    pub fn pass_through(self, lock: &mut Lock<'s>) -> crate::Result<Self> {
        let undefined = lock.undefined();
        self.then_conversion(lock, undefined, |_, value| Ok(value))
    }

    /// Registers `on_fulfilled` and `on_rejected` to run when the promise settles, like
    /// `promise.then(onFulfilled, onRejected)`, and returns the promise for the result of
    /// whichever runs.
    ///
    /// Like [`Local::then`] and [`Local::catch`] otherwise. The two callbacks share `data`: one
    /// owner holds it for both, and the garbage collector traces it once.
    ///
    /// # Errors
    ///
    /// Fails, leaving an exception pending, if V8 does; see [`Promise`].
    pub fn then_or_catch<T, F, R>(
        self,
        lock: &mut Lock<'s>,
        data: T,
        on_fulfilled: F,
        on_rejected: R,
    ) -> crate::Result<Self>
    where
        T: Traced + 'static,
        F: UnitType
            + 'static
            + for<'a> Fn(&mut Lock<'a>, &T, Local<'a, Value>) -> Result<Local<'a, Value>, Error>,
        R: UnitType
            + 'static
            + for<'a> Fn(&mut Lock<'a>, &T, Local<'a, Value>) -> Result<Local<'a, Value>, Error>,
    {
        self.debug_assert_isolate(lock);
        let _ = (on_fulfilled, on_rejected);
        let data = ReactionData(crate::RefCell::new(Some(data)));
        let [on_fulfilled, on_rejected] = Function::new_sharing_data(
            lock,
            data,
            [reaction::<T, F>(), reaction::<T, R>()],
            ffi::ConstructorBehavior::Throw,
        )?;
        // SAFETY: lock guarantees the isolate is locked and a HandleScope is active; all three
        // are valid handles, and a non-empty result is a promise in the lock's scope.
        unsafe {
            Local::from_ffi_maybe(ffi::local_promise_then_or_catch(
                lock.isolate().as_ffi(),
                self.raw(),
                on_fulfilled.raw(),
                on_rejected.raw(),
            ))
        }
        .ok_or_else(Error::pending)
    }
}

impl<'s> FromJS<'s> for Local<'s, Promise> {
    type ResultType = Self;

    /// Like C++ JSG's promise arguments: a promise is taken as is, and any other value becomes
    /// a promise resolved with it; see [`Promise::resolved`].
    fn from_js(lock: &mut Lock<'s>, value: Local<'s, Value>) -> Result<Self, Error> {
        Promise::resolved(lock, value)
    }

    fn type_name() -> String {
        "Promise".to_owned()
    }
}

/// A promise for nothing, which converts from JavaScript as C++ JSG converts a
/// `jsg::Promise<void>` argument. A `kj::Promise<void>` argument, such as `ctx.waitUntil()`
/// takes, converts the same way.
///
/// A promise is taken as is. A thenable (an object with a `then` property) is followed, as
/// [`Promise::resolved`] follows it, only if the `unwrap_custom_thenables` compatibility flag is
/// on. Any other value, including a thenable when the flag is off, becomes a promise resolved
/// with `undefined`; the value is ignored.
///
/// [`FromJS`] for `Local<Promise>` instead follows every thenable, whatever the flag, keeping
/// the value, as C++ JSG does for other promise types. As in C++ JSG, a `VoidPromise` argument
/// may not be omitted, but may be `undefined`, and is called `Promise` in argument errors.
#[derive(Clone, Copy)]
pub struct VoidPromise<'s>(Local<'s, Promise>);

impl<'s> From<VoidPromise<'s>> for Local<'s, Promise> {
    fn from(promise: VoidPromise<'s>) -> Self {
        promise.0
    }
}

impl<'s> FromJS<'s> for VoidPromise<'s> {
    type ResultType = Self;

    /// Checks for a thenable's `then` with `in` before following it, as C++ JSG does, which a
    /// Proxy's `has` trap can observe.
    ///
    /// # Errors
    ///
    /// If a Proxy's `has` trap throws, or V8 fails (see [`Promise`]), the exception stays
    /// pending and the error is one for which [`Error::is_pending`] is true. A `then` getter
    /// that throws rejects the promise instead, as for [`Local::resolve`].
    fn from_js(lock: &mut Lock<'s>, value: Local<'s, Value>) -> Result<Self, Error> {
        if let Ok(promise) = Local::<Promise>::try_from(value) {
            return Ok(Self(promise));
        }
        if lock.feature_flags().get_unwrap_custom_thenables()
            && let Ok(object) = Local::<Object>::try_from(value)
            && object.has(lock, "then")?
        {
            return Promise::resolved(lock, value).map(Self);
        }
        let undefined = lock.undefined();
        Promise::resolved(lock, undefined).map(Self)
    }

    fn type_name() -> String {
        "Promise".to_owned()
    }
}
