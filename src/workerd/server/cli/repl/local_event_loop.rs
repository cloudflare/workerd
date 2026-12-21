// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The REPL's values that belong to its event loop, such as its config servers and environments,
//! which are `Rc`-based, made `Send` for the `IoContext` APIs: [`await_io`] waits for a future of
//! them, and [`LoopOwned`] holds one in an `IoContext` for a resource.
//!
//! They are `Send` through [`kj_rs::LoopChecked`], which an embedder whose event loops move
//! between OS threads makes sound for values that keep no state tied to their thread. These
//! values do: they are kj-rs-tokio's (src/workerd/util/setup-async-io.c++), whose tasks live on a
//! `LocalSet` of the thread that made the loop. That loop runs on that thread until it is
//! destroyed, as every event loop of the workerd binary does, so the values never leave it.

#![expect(
    unsafe_code,
    reason = "wraps the REPL's values in LoopChecked; see the SAFETY comment of `loop_checked`"
)]

use io_context::IoContextRef;
use io_context::IoOwned;
use jsg::v8;
use kj_rs::LoopChecked;

/// `value`, which belongs to the current event loop, checked against it.
fn loop_checked<T>(value: T) -> LoopChecked<T> {
    // SAFETY: `value` belongs to the current event loop, the REPL's, and every value it shares
    // state with, such as the other clones of an `Rc`, is the REPL's too, which uses and drops
    // them only on that loop. The loop is the workerd binary's, which stays on this OS thread until
    // it is destroyed (module docs), so what `value` ties to the thread stays valid wherever the
    // `LoopChecked` reaches it.
    unsafe { LoopChecked::new(value) }
}

/// [`IoContext::await_io`] for a future, and an output, of the event loop: waits for `future`,
/// and runs `callback` with its output, for the promise it returns.
///
/// # Errors
/// As for [`IoContext::await_io`].
pub fn await_io<'s, T, F, C>(
    context: &IoContextRef<'s>,
    lock: &mut jsg::Lock<'s>,
    future: F,
    callback: C,
) -> jsg::Result<v8::Local<'s, v8::Promise>>
where
    T: 'static,
    F: Future<Output = T> + 'static,
    C: for<'t> FnOnce(&mut jsg::Lock<'t>, T) -> jsg::Result<v8::Local<'t, v8::Value>>
        + Send
        + 'static,
{
    // The output is wrapped as the future makes it, on the loop that polls it.
    let future = loop_checked(async move { loop_checked(future.await) });
    context.await_io(lock, future, move |lock, output| {
        let output = output.into_inner().map_err(|_| {
            jsg::Error::new_internal_error("the REPL's I/O finished on another event loop")
        })?;
        callback(lock, output)
    })
}

/// A value of the event loop that an `IoContext` owns, from [`LoopOwned::new`]: an [`IoOwned`] of
/// it in a [`LoopChecked`], for a resource to hold.
pub struct LoopOwned<T: 'static>(IoOwned<Checked<T>>);

impl<T: Clone + 'static> LoopOwned<T> {
    /// Gives `context` ownership of `value`, as [`IoContextRef::add_object`] does.
    ///
    /// # Errors
    /// As for [`IoContextRef::add_object`].
    pub fn new(context: &IoContextRef<'_>, value: T) -> jsg::Result<Self> {
        Ok(Self(context.add_object(Checked(loop_checked(value)))?))
    }

    /// A clone of the value, or `None` if the `IoContext` has dropped it.
    ///
    /// # Errors
    /// As for [`IoOwned::with`], and fails off the value's event loop.
    pub fn get(&self, lock: &mut jsg::Lock<'_>) -> jsg::Result<Option<T>> {
        self.0
            .with(lock, |value| value.0.with(T::clone))?
            .transpose()
            .map_err(jsg::Error::from)
    }
}

// The handle holds no JavaScript handles, and the value is not traced: a `jsg::Rc` in it is a
// strong reference, held until the `IoContext` drops it, as one that C++ `IoOwn` holds is.
// Written out rather than with `jsg_traced_unchecked!`, which would bound `T`.
impl<T: 'static> jsg::Traced for LoopOwned<T> {
    fn trace(&self, _visitor: &mut v8::GcVisitor) {}
}

impl<T: 'static> jsg::NoGcReferences for LoopOwned<T> {}

/// The value of a [`LoopOwned`].
struct Checked<T>(LoopChecked<T>);

// A deliberate, unchecked claim for every `T`, not a precedent: the values are the REPL's
// event-loop values (`std::rc::Rc`-based config servers and environments), which don't implement
// `NoGcReferences`, so `T` can't be bound by it. Unlike what `NoGcReferences` promises, a `jsg::Rc`
// in one would be a strong reference that nothing traces, held until the `IoContext` drops it, as
// in C++ `IoOwn` (see `LoopOwned`). Bound `T` once those types implement `NoGcReferences`. Not
// `Traced`: GC must not drop the `LoopChecked`, which only the `IoOwned` holds.
impl<T> jsg::NoGcReferences for Checked<T> {}
