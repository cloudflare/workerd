// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#![allow(unsafe_code, reason = "converts values through the V8 FFI")]
#![allow(
    clippy::allow_attributes,
    reason = "`impl_integer!` uses `allow`, since its cast lints fire for only some integer types"
)]

//! Traits for converting between Rust and JavaScript values.
//!
//! # Supported Types
//!
//! ## Primitive Types
//!
//! | Rust Type | JavaScript Type |
//! |-----------|-----------------|
//! | `()` | `undefined` |
//! | `String` | `string` |
//! | `JsString<'s>` | `string` (coerces without copying out of the V8 heap) |
//! | `&str` | `string` |
//! | `bool` | `boolean` |
//! | `f64` | `number`; from any value, with `ToNumber` |
//! | `f32` | `number` (to JavaScript only) |
//! | `u8`, `u16`, `u32`, `i8`, `i16`, `i32` | `number` |
//! | `i64`, `u64` | `bigint`; from a `bigint` or a `number` |
//! | `SystemTime` | `Date`; from a `Date` or `number` of milliseconds |
//! | `Option<T>` | `T` or `undefined` |
//! | `Nullable<T>` | `T` or `null` (`undefined` coerces to `null` on input) |
//! | `NullOrUndefined<T>` | `T`, `null`, or `undefined` |
//! | `LenientOption<T>` | `T` or `undefined` (`null` goes to `T`; shallow type mismatches become `undefined`) |
//! | `Result<T, E>` | `T` or throws |
//! | `NonCoercible<T>` | `T` (strict type checking) |
//! | `T: Struct` | `object` |
//! | `#[jsg_oneof]` enum | any of its variants' types (see `src/rust/jsg/README.md`) |
//! | `jsg::Rc<R>` | the resource's JavaScript object |
//! | `Vec<T>` | `Array<T>` |
//! | `&[T]` | `Array<T>` (parameter only) |
//! | `Dict<V>` | `Record<string, V>`: an object other than an array |
//! | `v8::Local<'s, M>` | the value itself, of `M`'s type |
//! | `v8::TracedGlobal<M>` | as `v8::Local<'s, M>`, held past the scope (C++ JSG's `jsg::JsRef<T>`) |
//!
//! [`Option`], [`NullOrUndefined`], and [`LenientOption`] method arguments may be omitted.
//! [`Nullable`] arguments remain required even though explicitly passing `undefined` converts to `Null`.
//! Prefer [`NullOrUndefined<T>`] to `Option<Nullable<T>>` to preserve all three states.
//!
//! ## Arrays, Typed Arrays and `ArrayBuffer`s
//!
//! A `Vec<T>` converts to an `Array` of the converted elements, numbers included:
//! `vec![1u8, 2, 3]` becomes `[1, 2, 3]`, and a `Vec<i64>` an `Array` of `BigInt`s. A typed array
//! or an `ArrayBuffer` is an explicit conversion of a slice:
//!
//! | Call | JavaScript Type |
//! |------|-----------------|
//! | `numbers.to_js_typed_array(lock)` ([`ToJsTypedArray`](crate::ToJsTypedArray)) | the typed array of the element type: `Uint8Array` for `[u8]`, `Float64Array` for `[f64]`, `BigInt64Array` for `[i64]`, ... |
//! | `bytes.to_js_array_buffer(lock)` ([`ToJsArrayBuffer`](crate::ToJsArrayBuffer)) | `ArrayBuffer` holding the bytes; `[u8]` only |
//!
//! From JavaScript, a `Vec<T>` or `&[T]` parameter reads an `Array` whose elements convert to
//! `T`. A typed array parameter is a handle, `v8::Local<'s, v8::Uint8Array>` and so on, which
//! reads its memory in place with `as_slice(lock)`; for one over a `SharedArrayBuffer`, convert
//! it into a `Local<ArrayBufferView>` and copy its bytes with `to_vec()` instead. An
//! `ArrayBuffer` is a `v8::Local<'s, v8::ArrayBuffer>`, and `v8::Local<'s, v8::ArrayBufferView>`
//! accepts any view.
//!
//! ## Integers
//!
//! The integer types (`u8`, `u16`, `u32`, `i8`, `i16`, `i32`) convert to a `number` with
//! `Integer::New`, as C++ JSG's do, and from JavaScript like C++ JSG's integers:
//!
//! - Non-finite values are a `TypeError`, except that `i32` reads them as `0`
//! - Other values are truncated toward zero (e.g., `3.7` → `3`, `-2.9` → `-2`)
//! - Values out of the type's range after truncation are a `TypeError` (e.g., `256` for `u8`)
//!
//! Truncating before the range check is what Web IDL's `[EnforceRange]` and V8's
//! `kEnforceRangeBit` fast API arguments do, so a fraction just past a range limit converts:
//! `255.5` is `255` and `-0.5` is `0` for `u8`.
//!
//! For strict validation, wrap parameters in `NonCoercible<T>` or validate manually.
//!
//! `i64` and `u64` convert to a `BigInt`, and from JavaScript like C++ JSG's `int64_t` and
//! `uint64_t`: a `BigInt` that does not fit is a `TypeError`, and any other value converts as
//! above, except that the range check sees the untruncated value.

use crate::Coercible;
use crate::Dict;
use crate::DictKey;
use crate::Error;
use crate::LenientOption;
use crate::Lock;
use crate::NonCoercible;
use crate::NullOrUndefined;
use crate::Nullable;
use crate::Type;
use crate::TypeErrorContext;
use crate::UnionMember;
use crate::UnionTypes;
use crate::v8;

// =============================================================================
// Traced trait — GC tracing for field types
// =============================================================================

/// Trait for types that can be visited during V8 garbage collection tracing.
///
/// Every type that can appear as a field in a `#[jsg_resource]` struct must
/// implement `Traced`. The generated `Traced::trace` body calls
/// `Traced::trace` on every field — types with no GC-visible references
/// use a no-op implementation, such as the one `#[jsg_traced]` generates.
///
/// `Traced` requires `Send`, which keeps resources free of data races. Resources, function data
/// and reaction data, including the values of typed promises, hold only `Traced` types, and the
/// isolate lock is their mutex: one thread uses them at a time, but the lock passes between
/// threads, and a thread that holds it can move a value out and keep it after releasing the lock.
/// So they must be `Send`, for the reason `Mutex<T>: Sync` needs `T: Send`, but need not be
/// `Sync`. [`jsg::Rc`](crate::Rc) and [`jsg::Weak`](crate::Weak) are `Send` because they touch
/// their counts and their resource only under the lock of its isolate. `std::rc::Rc` is not
/// `Send`, so it has no `Traced` impl. See `src/rust/jsg/README.md`, safety rule 5.
///
/// A hand-written impl must also visit every GC reference the value holds, keep traced state with
/// its one GC owner, hold no [`v8::Global`] (safety rule 2), and change nothing but through the
/// visitor. Breaking those leaks, panics or aborts, but can't cause undefined behaviour, so the
/// trait is safe.
///
/// # Built-in implementations
///
/// - **Primitives** (`bool`, `String`, `str`, integers, floats, atomics, `()`) — no-op.
/// - **`&'static T`** — only for `T: HoldsNoGcReferences + Sync`; no-op.
/// - **`Option<T>`**, **`Nullable<T>`**, **`NullOrUndefined<T>`** — delegates to the inner value if present.
/// - **Collections** (`Vec<T>`, `Dict<V>`, `HashMap<K,V>`, `BTreeMap<K,V>`, `HashSet<T>`,
///   `BTreeSet<T>`) — iterates elements/values and traces each. Map keys are not visited, so
///   they must be [`HoldsNoGcReferences`].
/// - **`std::cell::Cell<T>`**, **`std::cell::RefCell<T>`**, **`std::sync::Mutex<T>`**,
///   **`std::sync::Arc<T>`** — only for `T: HoldsNoGcReferences` (and `Sync`, for `Arc`), so
///   there is nothing in them to visit; see [`HoldsNoGcReferences`].
/// - **[`jsg::Cell`](crate::Cell)**, **[`jsg::RefCell`](crate::RefCell)** — delegate to the
///   value, and detach it from the cell's owner as it leaves the cell; see
///   [`GcVisitor::is_detaching`](crate::v8::GcVisitor::is_detaching).
/// - **`jsg::Rc<T>`** — visits the reference via `GcVisitor::visit_rc`.
/// - **`jsg::Weak<T>`** — no-op (weak refs don't keep targets alive).
/// - **`jsg::v8::TracedGlobal<T>`** — visits via `GcVisitor::visit_traced_global`.
pub trait Traced: Send {
    /// Visit GC-visible references held by this value.
    ///
    /// It has no default, so that an impl can't skip a field by leaving it out. A type with no
    /// GC-visible references (primitives, plain data structs and enums, etc.) uses
    /// `#[jsg_traced]`, which checks that each field holds none, or `jsg_traced_unchecked!`, which
    /// doesn't and is for types from outside JSG; both generate a no-op `trace` and implement
    /// [`HoldsNoGcReferences`].
    ///
    /// A hand-written implementation must visit every field that can hold a GC reference
    /// (`TracedGlobal`, `jsg::Rc`, and types holding them). Nothing checks this. The type must
    /// not hold a [`v8::Global`](crate::v8::Global), which is always strong, so a cycle through
    /// it is never collected. Other than through `visitor`, it must not change the value or
    /// anything that holds it: a [`crate::Cell`] visits its value in place, so writing into any
    /// `jsg::Cell` during a visit panics.
    fn trace(&self, visitor: &mut crate::v8::GcVisitor);

    /// Whether a value of the type may hold a GC reference: false only if no value does, as for
    /// a [`HoldsNoGcReferences`] type, which generic code can't ask for as a bound.
    ///
    /// The macros that implement [`NoGcReferences`] for a `Traced` type answer it, and the
    /// containers forward it. A hand-written `Traced` type that implements [`NoGcReferences`]
    /// should override it to return false too, or an opaque wrapper of the type takes a strong
    /// reference it doesn't need; the default, true, is always correct. (A method, since an
    /// associated const would keep `dyn GarbageCollected` from being a type.)
    #[doc(hidden)]
    fn holds_gc_references() -> bool
    where
        Self: Sized,
    {
        true
    }
}

/// Marks a `Traced` type that holds no GC references: no `jsg::Rc` and no `TracedGlobal` that
/// its `trace` visits, directly or inside another type. (The keys of a map are not visited.)
///
/// `std::cell::Cell<T>` and `std::cell::RefCell<T>` are `Traced` only for
/// `T: HoldsNoGcReferences`. A reference that GC has visited in a field is weak and depends on
/// the field's owner to trace it, and a move out of a std cell is bitwise and leaves it that
/// way. A resource is reached only through `&self`, except in its `Drop` impl, so a cell is the
/// only way to move a reference out of a field of a live resource. With the std cells closed to
/// them, every `jsg::Rc` and `TracedGlobal` that leaves a traced field of a live resource is
/// strong, unless a hand-written `impl Traced` reaches it through a std cell. A field that holds one and changes
/// after construction is a [`crate::Cell`] or [`crate::RefCell`], which take any `Traced` type.
///
/// It is implemented, for every type, as exactly `Traced` + [`NoGcReferences`], and can't be
/// implemented by hand: a type gets it by implementing [`NoGcReferences`], which says the same of
/// a type whether or not GC traces it.
///
/// Every built-in `Traced` type implements it, except those that can hold GC references:
/// `jsg::Rc`, `TracedGlobal`, `TracedPromise`, `TracedPromiseResolver` and
/// `TracedAsyncContextFrame`. Wrappers and collections implement it when their contents do.
/// `jsg_traced_unchecked!` implements it for the types it covers, and `#[jsg_traced]`,
/// `#[jsg_struct]` and `#[jsg_oneof]` implement it when every field or variant does, so for those
/// types it is derived rather than claimed, and an impl of [`NoGcReferences`] by hand conflicts
/// with it. Implement [`NoGcReferences`] for a hand-written `Traced` type only if its `trace`
/// visits nothing, and then also override [`Traced::holds_gc_references`] to return false, as the
/// macros do.
pub trait HoldsNoGcReferences: Traced + NoGcReferences {}

impl<T: ?Sized + Traced + NoGcReferences> HoldsNoGcReferences for T {}

/// Marks a type that holds no GC references, `Traced` or not: no `jsg::Rc` and no `TracedGlobal`,
/// directly or inside another type. [`HoldsNoGcReferences`] is this for a `Traced` type.
///
/// A value GC never reaches, such as one an `IoContext` owns, needs this and not `Traced`: a type
/// can hold no GC references and still be unfit for a place GC drops, as a
/// [`kj_rs::LoopChecked`] is, which aborts if dropped where asynchronous destructors are
/// forbidden. Such a type implements this and not `Traced`, so that it can go into an
/// `IoContext`'s `IoOwned`, which is `Traced`, but not directly into a resource or a reaction's
/// data.
///
/// The containers and wrappers that implement [`HoldsNoGcReferences`] implement this when their
/// contents do. `#[jsg_no_gc_references]` derives it for a struct or enum from its fields, as
/// `#[jsg_traced]` derives [`HoldsNoGcReferences`], without implementing `Traced`. Implement it
/// by hand only for a type that holds no GC references; nothing checks the claim.
pub trait NoGcReferences {}

// Not `Traced`: GC must not drop a `LoopChecked`. Holds no GC references when its value holds none.
impl<T: NoGcReferences> NoGcReferences for kj_rs::LoopChecked<T> {}

// Neither is `Traced`: a `WeakOwner` owns its value and a `WeakRef` can reach it, so each holds no
// GC references when the value holds none.
impl<T: NoGcReferences> NoGcReferences for kj_rs::WeakOwner<T> {}
impl<T: NoGcReferences> NoGcReferences for kj_rs::WeakRef<T> {}

/// What `#[jsg_resource]`'s compile-time check that a resource holding GC references has no
/// `Drop` impl asks about a type `T`. An inherent associated const whose impl's bound holds is
/// picked over the one of [`DropCheckFallback`], which must be in scope, so each const is true
/// exactly when its bound holds.
#[doc(hidden)]
pub struct DropCheck<T>(std::marker::PhantomData<T>);

/// The answers of [`DropCheck`] for a type that doesn't meet a bound.
#[doc(hidden)]
pub trait DropCheckFallback {
    const HAS_DROP: bool = false;
    const HOLDS_NO_GC_REFERENCES: bool = false;
}

impl<T> DropCheckFallback for DropCheck<T> {}

#[allow(drop_bounds, reason = "detects an explicit `Drop` impl")]
impl<T: Drop> DropCheck<T> {
    pub const HAS_DROP: bool = true;
}

impl<T: HoldsNoGcReferences> DropCheck<T> {
    pub const HOLDS_NO_GC_REFERENCES: bool = true;
}

/// Generates no-op `Traced` implementations for types with no GC-visible references.
macro_rules! impl_traced_noop {
    ($($t:ty),* $(,)?) => {
        $(impl Traced for $t {
            fn trace(&self, _visitor: &mut crate::v8::GcVisitor) {}

            fn holds_gc_references() -> bool { false }
        }

        impl NoGcReferences for $t {})*
    };
}

impl_traced_noop!(
    (),
    bool,
    String,
    crate::Wtf8String,
    crate::Error,
    u8,
    u16,
    u32,
    u64,
    usize,
    i8,
    i16,
    i32,
    i64,
    isize,
    f32,
    f64,
    std::sync::atomic::AtomicBool,
    std::sync::atomic::AtomicU8,
    std::sync::atomic::AtomicU16,
    std::sync::atomic::AtomicU32,
    std::sync::atomic::AtomicU64,
    std::sync::atomic::AtomicUsize,
    std::sync::atomic::AtomicI8,
    std::sync::atomic::AtomicI16,
    std::sync::atomic::AtomicI32,
    std::sync::atomic::AtomicI64,
    std::sync::atomic::AtomicIsize,
    std::time::SystemTime,
    crate::v8::BackingStore,
    crate::v8::CompiledWasmModule,
);

// Unsized, so without `holds_gc_references`, which only a sized type has.
impl Traced for str {
    fn trace(&self, _visitor: &mut crate::v8::GcVisitor) {}
}

impl NoGcReferences for str {}

impl<T: Traced> Traced for Option<T> {
    fn trace(&self, visitor: &mut crate::v8::GcVisitor) {
        if let Some(inner) = self {
            inner.trace(visitor);
        }
    }

    fn holds_gc_references() -> bool {
        T::holds_gc_references()
    }
}

impl<T: NoGcReferences> NoGcReferences for Option<T> {}

impl<T: Traced> Traced for LenientOption<T> {
    fn trace(&self, visitor: &mut crate::v8::GcVisitor) {
        self.0.trace(visitor);
    }

    fn holds_gc_references() -> bool {
        T::holds_gc_references()
    }
}

impl<T: NoGcReferences> NoGcReferences for LenientOption<T> {}

impl<T: Traced> Traced for Nullable<T> {
    fn trace(&self, visitor: &mut crate::v8::GcVisitor) {
        if let Self::Some(inner) = self {
            inner.trace(visitor);
        }
    }

    fn holds_gc_references() -> bool {
        T::holds_gc_references()
    }
}

impl<T: NoGcReferences> NoGcReferences for Nullable<T> {}

impl<T: Traced> Traced for NullOrUndefined<T> {
    fn trace(&self, visitor: &mut crate::v8::GcVisitor) {
        if let Self::Some(inner) = self {
            inner.trace(visitor);
        }
    }

    fn holds_gc_references() -> bool {
        T::holds_gc_references()
    }
}

impl<T: NoGcReferences> NoGcReferences for NullOrUndefined<T> {}

impl<T: Traced> Traced for NonCoercible<T> {
    fn trace(&self, visitor: &mut crate::v8::GcVisitor) {
        self.as_ref().trace(visitor);
    }

    fn holds_gc_references() -> bool {
        T::holds_gc_references()
    }
}

impl<T: NoGcReferences> NoGcReferences for NonCoercible<T> {}

impl<T: Traced> Traced for Vec<T> {
    fn trace(&self, visitor: &mut crate::v8::GcVisitor) {
        for item in self {
            item.trace(visitor);
        }
    }

    fn holds_gc_references() -> bool {
        T::holds_gc_references()
    }
}

impl<T: NoGcReferences> NoGcReferences for Vec<T> {}

impl<V: Traced, K: DictKey> Traced for Dict<V, K> {
    fn trace(&self, visitor: &mut crate::v8::GcVisitor) {
        for (_, value) in self.entries() {
            value.trace(visitor);
        }
    }

    fn holds_gc_references() -> bool {
        V::holds_gc_references()
    }
}

impl<V: NoGcReferences, K: DictKey> NoGcReferences for Dict<V, K> {}

impl<K: HoldsNoGcReferences, V: Traced, S: std::hash::BuildHasher + Send> Traced
    for std::collections::HashMap<K, V, S>
{
    fn trace(&self, visitor: &mut crate::v8::GcVisitor) {
        for value in self.values() {
            value.trace(visitor);
        }
    }

    fn holds_gc_references() -> bool {
        V::holds_gc_references()
    }
}

impl<K: NoGcReferences, V: NoGcReferences, S> NoGcReferences
    for std::collections::HashMap<K, V, S>
{
}

impl<K: HoldsNoGcReferences, V: Traced> Traced for std::collections::BTreeMap<K, V> {
    fn trace(&self, visitor: &mut crate::v8::GcVisitor) {
        for value in self.values() {
            value.trace(visitor);
        }
    }

    fn holds_gc_references() -> bool {
        V::holds_gc_references()
    }
}

impl<K: NoGcReferences, V: NoGcReferences> NoGcReferences for std::collections::BTreeMap<K, V> {}

impl<T: Traced, S: std::hash::BuildHasher + Send> Traced for std::collections::HashSet<T, S> {
    fn trace(&self, visitor: &mut crate::v8::GcVisitor) {
        for item in self {
            item.trace(visitor);
        }
    }

    fn holds_gc_references() -> bool {
        T::holds_gc_references()
    }
}

impl<T: NoGcReferences, S> NoGcReferences for std::collections::HashSet<T, S> {}

impl<T: Traced> Traced for std::collections::BTreeSet<T> {
    fn trace(&self, visitor: &mut crate::v8::GcVisitor) {
        for item in self {
            item.trace(visitor);
        }
    }

    fn holds_gc_references() -> bool {
        T::holds_gc_references()
    }
}

impl<T: NoGcReferences> NoGcReferences for std::collections::BTreeSet<T> {}

/// Only for `T: HoldsNoGcReferences`: a `jsg::Rc` or `TracedGlobal` taken out of a std `Cell`
/// would be neither strong nor traced. A cell that holds one is a [`crate::Cell`]. So there is
/// nothing in it to visit.
impl<T: HoldsNoGcReferences> Traced for std::cell::Cell<T> {
    fn trace(&self, _visitor: &mut crate::v8::GcVisitor) {}

    fn holds_gc_references() -> bool {
        false
    }
}

impl<T: NoGcReferences> NoGcReferences for std::cell::Cell<T> {}

/// Only for `T: HoldsNoGcReferences`: a `jsg::Rc` or `TracedGlobal` moved out through a std
/// `RefCell`'s mutable borrow would be neither strong nor traced. A cell that holds one is a
/// [`crate::RefCell`]. So there is nothing in it to visit.
impl<T: HoldsNoGcReferences> Traced for std::cell::RefCell<T> {
    fn trace(&self, _visitor: &mut crate::v8::GcVisitor) {}

    fn holds_gc_references() -> bool {
        false
    }
}

impl<T: NoGcReferences> NoGcReferences for std::cell::RefCell<T> {}

/// Only for `T: HoldsNoGcReferences`: every owner of a shared `Arc` would trace what it holds,
/// though a GC reference has a single parent. Share a resource through a `jsg::Rc` or
/// `jsg::Weak` to it instead.
impl<T: HoldsNoGcReferences + Sync> Traced for std::sync::Arc<T> {
    fn trace(&self, _visitor: &mut crate::v8::GcVisitor) {}

    fn holds_gc_references() -> bool {
        false
    }
}

impl<T: NoGcReferences> NoGcReferences for std::sync::Arc<T> {}

/// Only for `T: HoldsNoGcReferences`, as for `std::cell::RefCell`.
impl<T: HoldsNoGcReferences> Traced for std::sync::Mutex<T> {
    fn trace(&self, _visitor: &mut crate::v8::GcVisitor) {}

    fn holds_gc_references() -> bool {
        false
    }
}

impl<T: NoGcReferences> NoGcReferences for std::sync::Mutex<T> {}

/// Only for `T: HoldsNoGcReferences`, so there is nothing behind the reference to visit. `Sync`
/// makes the reference `Send`.
impl<T: ?Sized + HoldsNoGcReferences + Sync> Traced for &'static T {
    fn trace(&self, _visitor: &mut crate::v8::GcVisitor) {}

    fn holds_gc_references() -> bool {
        false
    }
}

impl<T: ?Sized + NoGcReferences> NoGcReferences for &'static T {}

// =============================================================================
// ToJS trait (Rust → JavaScript)
// =============================================================================

/// Trait for converting Rust values to JavaScript.
///
/// As C++ JSG's `wrap()` can throw, a conversion can fail. Pass its error on with `?`; see the
/// README's safety rules.
///
/// # Errors
///
/// A `&str` or `String` longer than [`v8::String::MAX_LENGTH`] bytes fails with
/// [`Error::invalid_string_length`], a `RangeError` that is not pending. Every other conversion
/// of a single value in this crate fails only with an error for which [`Error::is_pending`] is
/// true: creating a `Date` or a resource's wrapper fails, leaving the exception pending, when
/// V8 throws or an exception or a termination is already pending. A container passes on the
/// first error from converting an element, whichever kind it is. A conversion implemented
/// elsewhere may return any `Error`.
///
/// A `#[jsg_method]`, property getter or wildcard property throws an error from converting its
/// return value with [`Lock::throw_exception`], as it throws an `Err` the method returns. The
/// method has already run by then, so only its return value is lost. JavaScript sees:
///
/// - for a pending error, the exception V8 left pending, unchanged. While execution is
///   terminating, nothing is thrown, and the termination keeps propagating.
/// - for an internal error, an internal error with its message redacted.
/// - for any other error, a new JavaScript error of its type, with its message.
pub trait ToJS<'s>: Sized {
    /// Converts this Rust value into a JavaScript value in the scope of `lock`.
    fn to_js(self, lock: &mut Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error>;

    /// Converts this Rust value into a JavaScript value for `creator`, the object whose method or
    /// property returned it, as C++ JSG's `wrap()` takes the `creator` of a value: a value that
    /// stays pending, such as a [`Promise`](crate::Promise), keeps `creator` alive until it
    /// settles, as C++ JSG's promises do. A `#[jsg_method]` or property of a resource passes the
    /// resource's wrapper, and a static one `None`. A container passes `creator` on to what it
    /// holds; any other type converts as [`ToJS::to_js`] does, which is the default.
    fn to_js_with_creator(
        self,
        lock: &mut Lock<'s>,
        creator: Option<v8::Local<'s, v8::Object>>,
    ) -> Result<v8::Local<'s, v8::Value>, Error> {
        let _ = creator;
        self.to_js(lock)
    }

    /// Whether this is an absent optional value, such as `None`, which a `#[jsg_struct]` leaves
    /// out of the object it converts to, as C++ JSG's `JSG_STRUCT` leaves out an absent
    /// `jsg::Optional<T>`. A type that overrides it also overrides [`FromJS::is_optional`].
    #[doc(hidden)]
    fn is_absent(&self) -> bool {
        false
    }
}

// =============================================================================
// FromJS trait (JavaScript → Rust)
// =============================================================================

/// Trait for converting JavaScript values to Rust.
///
/// `from_js()` is the normal, required conversion path. `try_from_js()` is an
/// internal shallow-probing path used by [`LenientOption`] and by `#[jsg_oneof]`
/// unions. Implementations only need to override `try_from_js()` when their
/// top-level type can fail to match, and the override must return `Ok(None)`
/// rather than an error for a value of the wrong type, so that a union can go
/// on to its other variants.
pub trait FromJS<'s>: Sized {
    type ResultType;

    /// Converts a JavaScript value into this Rust type.
    fn from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Self::ResultType, Error>;

    /// The type's name in argument errors, as C++ JSG's `getName()` reports
    /// it. Defaults to the Rust type's name without its path or generics.
    #[doc(hidden)]
    fn type_name() -> String {
        let name = std::any::type_name::<Self>();
        let name = name.split('<').next().unwrap_or(name);
        name.rsplit("::").next().unwrap_or(name).to_owned()
    }

    /// Whether a method may omit this argument, like C++ JSG's optional types. It also makes a
    /// `#[jsg_struct]` field optional; a type that overrides it also overrides
    /// [`ToJS::is_absent`].
    #[doc(hidden)]
    fn is_optional() -> bool {
        false
    }

    /// Performs a shallow conversion probe.
    ///
    /// `Ok(None)` indicates a top-level type mismatch: the value is not of this type at all. Once
    /// the top-level type matches, a malformed nested value is an error, not `Ok(None)`. A
    /// container converts each nested value with `try_from_js()` and turns its `Ok(None)` into
    /// the error that names where it was (see [`Error::new_incorrect_type`]).
    #[doc(hidden)]
    fn try_from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Option<Self::ResultType>, Error> {
        Self::from_js(lock, value).map(Some)
    }

    /// As [`FromJS::try_from_js`], for a value read from `parent`: C++ JSG's `parentObject`,
    /// which a converted function keeps as its receiver. A `#[jsg_struct]` passes its object
    /// to each field's conversion; `Option`, `LenientOption`, `Nullable`, `NullOrUndefined` and
    /// `NonCoercible` pass `parent` on to `T`, as does a `Promise` to a value that isn't a
    /// promise, and a `Dict` passes its object to each value's, as C++ JSG's wrappers do. Anything else, including `Vec` and `#[jsg_oneof]` unions, as
    /// in C++, ignores it.
    #[doc(hidden)]
    fn try_from_js_in(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
        parent: Option<v8::Local<'s, v8::Object>>,
    ) -> Result<Option<Self::ResultType>, Error> {
        let _ = parent;
        Self::try_from_js(lock, value)
    }

    /// The type's kind in the union conversion algorithm; see [`UnionMember`].
    #[doc(hidden)]
    const UNION_MEMBER: UnionMember = UnionMember::Fallible;

    /// Converts `value` during `pass` of a union conversion, or returns
    /// `Ok(None)` if this type does not take part in `pass` or does not match.
    /// A union overrides this to try its own variants, which flattens nested
    /// unions into the enclosing union's passes.
    #[doc(hidden)]
    fn try_from_js_in_union_pass(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
        pass: UnionMember,
    ) -> Result<Option<Self::ResultType>, Error> {
        if Self::UNION_MEMBER.takes_part_in(pass) {
            Self::try_from_js(lock, value)
        } else {
            Ok(None)
        }
    }
}

// =============================================================================
// Primitive type implementations
// =============================================================================

// Boolean implementation for JavaScript booleans.
impl Type for bool {
    const UNION_TYPES: UnionTypes = UnionTypes::BOOLEAN;

    fn class_name() -> &'static str {
        "boolean"
    }
}

impl<'s> ToJS<'s> for bool {
    #[inline]
    fn to_js(self, lock: &mut Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error> {
        let isolate = lock.isolate();
        // SAFETY: `lock` proves the isolate is locked and a HandleScope for `'s` is open.
        Ok(unsafe { v8::Local::from_ffi(v8::ffi::local_new_boolean(isolate.as_ffi(), self)) })
    }
}

impl<'s> FromJS<'s> for bool {
    type ResultType = Self;

    const UNION_MEMBER: UnionMember = UnionMember::Boolean;
    fn type_name() -> String {
        "boolean".to_owned()
    }

    fn from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Self::ResultType, Error> {
        // SAFETY: The isolate is locked and value is a valid V8 local handle.
        Ok(unsafe { v8::ffi::unwrap_boolean(lock.isolate().as_ffi(), value.into_ffi()) })
    }
}

impl Type for std::string::String {
    const UNION_TYPES: UnionTypes = UnionTypes::STRING;

    fn class_name() -> &'static str {
        "string"
    }
}

impl<'s> ToJS<'s> for std::string::String {
    #[inline]
    fn to_js(self, lock: &mut Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error> {
        self.as_str().to_js(lock)
    }
}

impl<'s> ToJS<'s> for &str {
    /// Fails with [`Error::invalid_string_length`] if the string is longer than
    /// [`v8::String::MAX_LENGTH`] bytes.
    #[inline]
    fn to_js(self, lock: &mut Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error> {
        v8::String::new_from_str(lock, self)
            .map(Into::into)
            .ok_or_else(Error::invalid_string_length)
    }
}

impl<'s> FromJS<'s> for std::string::String {
    type ResultType = Self;

    const UNION_MEMBER: UnionMember = UnionMember::String;

    fn type_name() -> String {
        "string".to_owned()
    }

    fn from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Self::ResultType, Error> {
        unwrap_string(lock, value)
    }
}

// Like C++ JSG's double, an f64 is a number. From JavaScript, any value converts with `ToNumber`.
impl Type for f64 {
    const UNION_TYPES: UnionTypes = UnionTypes::NUMERIC;

    fn class_name() -> &'static str {
        "number"
    }
}

impl<'s> ToJS<'s> for f64 {
    #[inline]
    fn to_js(self, lock: &mut Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error> {
        Ok(v8::Number::new(lock, self).into())
    }
}

impl<'s> FromJS<'s> for f64 {
    type ResultType = Self;

    const UNION_MEMBER: UnionMember = UnionMember::Numeric;

    fn type_name() -> String {
        "number".to_owned()
    }

    fn from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Self::ResultType, Error> {
        unwrap_number(lock, value)
    }
}

// An f32 is a number too, but only to JavaScript.
impl<'s> ToJS<'s> for f32 {
    #[inline]
    fn to_js(self, lock: &mut Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error> {
        f64::from(self).to_js(lock)
    }
}

// Special implementation for &str - allows functions to accept &str parameters
// by converting JavaScript strings to owned Strings, then borrowing.
// The macro handles passing &arg instead of arg for reference types.
impl Type for &str {
    const UNION_TYPES: UnionTypes = UnionTypes::STRING;

    fn class_name() -> &'static str {
        "string"
    }
}

impl<'s> FromJS<'s> for &str {
    type ResultType = String;

    const UNION_MEMBER: UnionMember = UnionMember::String;

    fn type_name() -> String {
        "string".to_owned()
    }

    fn from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Self::ResultType, Error> {
        unwrap_string(lock, value)
    }
}

impl<'s, T: FromJS<'s, ResultType = T>> FromJS<'s> for &T {
    type ResultType = T;

    const UNION_MEMBER: UnionMember = T::UNION_MEMBER;
    fn type_name() -> String {
        T::type_name()
    }

    fn from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Self::ResultType, Error> {
        T::from_js(lock, value)
    }

    fn try_from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Option<Self::ResultType>, Error> {
        T::try_from_js(lock, value)
    }

    fn try_from_js_in_union_pass(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
        pass: UnionMember,
    ) -> Result<Option<Self::ResultType>, Error> {
        T::try_from_js_in_union_pass(lock, value, pass)
    }
}

// Slice type - allows functions to accept &[T] parameters.
// JavaScript arrays are converted to Vec<T>, then borrowed as &[T] by the macro.
impl<T: Type> Type for &[T] {
    const UNION_TYPES: UnionTypes = UnionTypes::SEQUENCE_LIKE;

    fn class_name() -> &'static str {
        "Array"
    }
}

impl<'s, T: Type + FromJS<'s, ResultType = T>> FromJS<'s> for &[T] {
    type ResultType = Vec<T>;

    fn type_name() -> String {
        "Array".to_owned()
    }

    fn from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Self::ResultType, Error> {
        Vec::<T>::from_js(lock, value)
    }

    fn try_from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Option<Self::ResultType>, Error> {
        Vec::<T>::try_from_js(lock, value)
    }
}

// Integer types follow C++ JSG (jsg/value.h). To JavaScript, an integer of up
// to 32 bits is a number, made with `Integer::New` as in C++ JSG, and an i64 or
// u64 is a BigInt. From JavaScript, a non-finite value is a TypeError, except
// that i32 reads it as 0, and so is a value out of the type's range. Finite
// values truncate toward zero, before the range check for the types of up to 32
// bits and after it for the 64-bit types.
/// Converts a JavaScript number to an integer type. Fast callbacks use it too, so that both paths
/// convert alike.
pub trait FromNumber: Sized {
    fn from_number(num: f64) -> Result<Self, Error>;
}

macro_rules! impl_integer {
    ($($type:ty => $name:literal, $new:ident, $non_finite:expr, $range:expr);* $(;)?) => {
        $(
            impl Type for $type {
                const UNION_TYPES: UnionTypes = UnionTypes::NUMERIC;

                fn class_name() -> &'static str {
                    "number"
                }
            }

            impl<'s> ToJS<'s> for $type {
                #[inline]
                fn to_js(self, lock: &mut Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error> {
                    Ok(v8::Integer::$new(lock, self.into()).into())
                }
            }

            impl FromNumber for $type {
                #[allow(clippy::cast_possible_truncation, clippy::cast_sign_loss, clippy::cast_lossless, reason = "range is checked first")]
                fn from_number(num: f64) -> Result<Self, Error> {
                    if !num.is_finite() {
                        return $non_finite;
                    }
                    let num = num.trunc();
                    if <$type>::MIN == 0 && num < 0.0 {
                        return Err(Error::new_type_error(
                            "The value cannot be converted because it is negative and this API \
                             expects a positive number.",
                        ));
                    }
                    if num < <$type>::MIN as f64 || num > <$type>::MAX as f64 {
                        return Err(Error::new_type_error($range));
                    }
                    Ok(num as $type)
                }
            }

            impl<'s> FromJS<'s> for $type {
                type ResultType = Self;

                const UNION_MEMBER: UnionMember = UnionMember::Numeric;

                fn type_name() -> String {
                    $name.to_owned()
                }

                fn from_js(lock: &mut Lock<'s>, value: v8::Local<'s, v8::Value>) -> Result<Self::ResultType, Error> {
                    let num = unwrap_number(lock, value)?;
                    Self::from_number(num)
                }
            }
        )*
    };
}

/// Converts `value` with V8's `ToString` (which, unlike JavaScript's `String()`, rejects a
/// Symbol). If the coercion throws, or an exception or a termination is already pending, fails
/// with an error for which [`Error::is_pending`] is true.
fn unwrap_string<'s>(
    lock: &mut Lock<'s>,
    value: v8::Local<'s, v8::Value>,
) -> Result<String, Error> {
    v8::call_into_js(lock, |lock| {
        let mut result = String::new();
        // SAFETY: The isolate is locked and value is a valid V8 local handle.
        let ok = unsafe {
            v8::ffi::unwrap_string(lock.isolate().as_ffi(), value.into_ffi(), &mut result)
        }?;
        Ok(ok.then_some(result))
    })
}

/// Converts `value` with JavaScript's `ToString`, as [`unwrap_string`] does, to UTF-8 in which a
/// lone surrogate is WTF-8, as C++ JSG converts a `kj::String`.
pub fn unwrap_string_wtf8<'s>(
    lock: &mut Lock<'s>,
    value: v8::Local<'s, v8::Value>,
) -> Result<Vec<u8>, Error> {
    v8::call_into_js(lock, |lock| {
        let mut bytes = Vec::new();
        let mut written = 0;
        // SAFETY: The isolate is locked and value is a valid V8 local handle.
        let ok = unsafe {
            v8::ffi::unwrap_string_wtf8(
                lock.isolate().as_ffi(),
                value.into_ffi(),
                &mut bytes,
                &mut written,
            )
        }?;
        if !ok {
            return Ok(None);
        }
        assert!(
            written <= bytes.capacity(),
            "unwrap_string_wtf8: V8 wrote past the reserved capacity"
        );
        // SAFETY: the shim reserved room for `written` bytes, and V8 initialized them.
        unsafe { bytes.set_len(written) };
        Ok(Some(bytes))
    })
}

/// Converts `value` with V8's `ToNumber` (which, unlike JavaScript's `Number()`, rejects a
/// `BigInt`). If the coercion throws, or an exception or a termination is already pending, fails
/// with an error for which [`Error::is_pending`] is true.
fn unwrap_number<'s>(lock: &mut Lock<'s>, value: v8::Local<'s, v8::Value>) -> Result<f64, Error> {
    v8::call_into_js(lock, |lock| {
        let mut result = 0.0;
        // SAFETY: The isolate is locked and value is a valid V8 local handle.
        let ok = unsafe {
            v8::ffi::unwrap_number(lock.isolate().as_ffi(), value.into_ffi(), &mut result)
        };
        Ok(ok.then_some(result))
    })
}

fn not_an_integer<T>() -> Result<T, Error> {
    Err(Error::new_type_error(
        "The value cannot be converted because it is not an integer.",
    ))
}

fn unsigned_range<T: std::fmt::Display>(max: T) -> String {
    format!("Value out of range. Must be less than or equal to {max}.")
}

fn signed_range<T: std::fmt::Display>(min: T, max: T) -> String {
    format!("Value out of range. Must be between {min} and {max} (inclusive).")
}

/// 2^63, the smallest `f64` above `i64::MAX`, which rounds up to it as an `f64`.
const TWO_POW_63: f64 = 9_223_372_036_854_775_808.0;
/// 2^64, the smallest `f64` above `u64::MAX`, which rounds up to it as an `f64`.
const TWO_POW_64: f64 = 18_446_744_073_709_551_616.0;

impl_integer!(
    u8 => "octet", new_from_unsigned, not_an_integer(), unsigned_range(u8::MAX);
    u16 => "unsigned short integer", new_from_unsigned, not_an_integer(), unsigned_range(u16::MAX);
    u32 => "unsigned integer", new_from_unsigned, not_an_integer(), unsigned_range(u32::MAX);
    i8 => "byte", new, not_an_integer(), signed_range(i8::MIN, i8::MAX);
    i16 => "short integer", new, not_an_integer(), signed_range(i16::MIN, i16::MAX);
    i32 => "integer", new, Ok(0), signed_range(i32::MIN, i32::MAX);
);

impl Type for i64 {
    const UNION_TYPES: UnionTypes = UnionTypes::NUMERIC;

    fn class_name() -> &'static str {
        "bigint"
    }
}

// Like C++ JSG's int64_t (jsg/value.h), an i64 is a BigInt.
impl<'s> ToJS<'s> for i64 {
    #[inline]
    fn to_js(self, lock: &mut Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error> {
        Ok(v8::BigInt::new(lock, self).into())
    }
}

// Like C++ JSG's int64_t (jsg/value.h), a BigInt must fit, and any other value is coerced to a
// number, which must be finite and in range, and truncates toward zero.
impl<'s> FromJS<'s> for i64 {
    type ResultType = Self;

    const UNION_MEMBER: UnionMember = UnionMember::Numeric;

    fn type_name() -> String {
        "bigint".to_owned()
    }

    #[expect(
        clippy::cast_possible_truncation,
        reason = "the number is checked to be in range, and truncates toward zero"
    )]
    fn from_js(lock: &mut Lock<'s>, value: v8::Local<'s, v8::Value>) -> Result<Self, Error> {
        if let Ok(big_int) = v8::Local::<v8::BigInt>::try_from(value) {
            return big_int.int64_value().ok_or_else(|| {
                Error::new_type_error(
                    "The value cannot be converted because it would be truncated.",
                )
            });
        }
        let num = unwrap_number(lock, value)?;
        if !num.is_finite() {
            return not_an_integer();
        }
        if !(-TWO_POW_63..TWO_POW_63).contains(&num) {
            return Err(Error::new_type_error(signed_range(Self::MIN, Self::MAX)));
        }
        Ok(num as Self)
    }
}

impl Type for u64 {
    const UNION_TYPES: UnionTypes = UnionTypes::NUMERIC;

    fn class_name() -> &'static str {
        "bigint"
    }
}

// Like C++ JSG's uint64_t (jsg/value.h), a u64 is a BigInt.
impl<'s> ToJS<'s> for u64 {
    #[inline]
    fn to_js(self, lock: &mut Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error> {
        Ok(v8::BigInt::from_unsigned(lock, self).into())
    }
}

// Like C++ JSG's uint64_t (jsg/value.h), a BigInt must fit, and any other value is coerced to a
// number, which must be finite, not negative and in range, and truncates toward zero.
impl<'s> FromJS<'s> for u64 {
    type ResultType = Self;

    const UNION_MEMBER: UnionMember = UnionMember::Numeric;

    fn type_name() -> String {
        "bigint".to_owned()
    }

    #[expect(
        clippy::cast_possible_truncation,
        clippy::cast_sign_loss,
        reason = "the number is checked to be in range, and truncates toward zero"
    )]
    fn from_js(lock: &mut Lock<'s>, value: v8::Local<'s, v8::Value>) -> Result<Self, Error> {
        if let Ok(big_int) = v8::Local::<v8::BigInt>::try_from(value) {
            return big_int.uint64_value().ok_or_else(|| {
                Error::new_type_error(
                    "The value cannot be converted because it is either negative and this API \
                     expects a positive bigint, or the value would be truncated.",
                )
            });
        }
        let num = unwrap_number(lock, value)?;
        if !num.is_finite() {
            return not_an_integer();
        }
        if num < 0.0 {
            return Err(Error::new_type_error(
                "The value cannot be converted because it is negative and this API expects a \
                 positive bigint.",
            ));
        }
        if num >= TWO_POW_64 {
            return Err(Error::new_type_error(unsigned_range(Self::MAX)));
        }
        Ok(num as Self)
    }
}

// Like C++ JSG's `kj::Date`, which is in none of Web IDL's categories, so a union tries it in
// the pass for types that aren't strings, numbers or booleans, where it also takes a number.
impl Type for std::time::SystemTime {
    const UNION_NAMES: &'static [&'static str] = &["SystemTime"];

    fn class_name() -> &'static str {
        "Date"
    }
}

// Like C++ JSG's kj::Date (jsg/value.h), a Date or a number of milliseconds since the epoch, which
// must be finite and within the range of `kj::Date`, `i64` nanoseconds either side of the epoch.
// Fractions of a millisecond are dropped.
impl<'s> FromJS<'s> for std::time::SystemTime {
    type ResultType = Self;

    fn type_name() -> String {
        "date".to_owned()
    }

    fn from_js(lock: &mut Lock<'s>, value: v8::Local<'s, v8::Value>) -> Result<Self, Error> {
        let type_name = value.type_of(lock);
        Self::try_from_js(lock, value)?
            .ok_or_else(|| Error::new_type_error(format!("Expected date but got {type_name}")))
    }

    #[expect(
        clippy::cast_possible_truncation,
        clippy::cast_precision_loss,
        reason = "the bounds are compared in doubles as in C++ JSG, and the milliseconds are then \
                  in range"
    )]
    fn try_from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Option<Self>, Error> {
        let millis = if let Ok(date) = v8::Local::<v8::Date>::try_from(value) {
            date.value_of()
        } else if value.is_number() {
            f64::from_js(lock, value)?
        } else {
            return Ok(None);
        };
        if !millis.is_finite() {
            return Err(Error::new_type_error(
                "The value cannot be converted because it is not a valid Date.",
            ));
        }
        let nanos = millis * 1_000_000.0;
        if nanos >= i64::MAX as f64 {
            return Err(Error::new_type_error(
                "This API doesn't support dates after 2189.",
            ));
        }
        if nanos <= i64::MIN as f64 {
            return Err(Error::new_type_error(
                "This API doesn't support dates before 1687.",
            ));
        }
        let millis = millis as i64;
        let offset = std::time::Duration::from_millis(millis.unsigned_abs());
        Ok(Some(if millis < 0 {
            std::time::UNIX_EPOCH - offset
        } else {
            std::time::UNIX_EPOCH + offset
        }))
    }
}

// Like C++ JSG's kj::Date (jsg/value.h), a time converts to a Date of the milliseconds since the
// epoch, truncated toward zero. A time beyond the range of JavaScript dates, which `kj::Date`
// cannot hold, gives an invalid date.
impl<'s> ToJS<'s> for std::time::SystemTime {
    #[expect(
        clippy::cast_precision_loss,
        reason = "a time of more than 2^53 milliseconds is beyond the range of JavaScript dates \
                  either way"
    )]
    #[inline]
    fn to_js(self, lock: &mut Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error> {
        let millis = match self.duration_since(std::time::UNIX_EPOCH) {
            Ok(after) => after.as_millis() as f64,
            Err(before) => -(before.duration().as_millis() as f64),
        };
        Ok(v8::Date::new(lock, millis)?.into())
    }
}

// =============================================================================
// Wrapper type implementations
// =============================================================================

impl<'s> ToJS<'s> for () {
    #[inline]
    fn to_js(self, lock: &mut Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error> {
        Ok(lock.undefined())
    }
}

impl<'s, T: ToJS<'s>> ToJS<'s> for Option<T> {
    fn to_js(self, lock: &mut Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error> {
        self.to_js_with_creator(lock, None)
    }

    fn to_js_with_creator(
        self,
        lock: &mut Lock<'s>,
        creator: Option<v8::Local<'s, v8::Object>>,
    ) -> Result<v8::Local<'s, v8::Value>, Error> {
        match self {
            Some(value) => value.to_js_with_creator(lock, creator),
            None => Ok(lock.undefined()),
        }
    }

    fn is_absent(&self) -> bool {
        self.is_none()
    }
}

impl<'s, T: Coercible + ToJS<'s>> ToJS<'s> for NonCoercible<T> {
    fn to_js(self, lock: &mut Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error> {
        self.to_js_with_creator(lock, None)
    }

    fn to_js_with_creator(
        self,
        lock: &mut Lock<'s>,
        creator: Option<v8::Local<'s, v8::Object>>,
    ) -> Result<v8::Local<'s, v8::Value>, Error> {
        self.into_inner().to_js_with_creator(lock, creator)
    }
}

impl<'s, T: ToJS<'s>> ToJS<'s> for Nullable<T> {
    fn to_js(self, lock: &mut Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error> {
        self.to_js_with_creator(lock, None)
    }

    fn to_js_with_creator(
        self,
        lock: &mut Lock<'s>,
        creator: Option<v8::Local<'s, v8::Object>>,
    ) -> Result<v8::Local<'s, v8::Value>, Error> {
        match self {
            Self::Some(value) => value.to_js_with_creator(lock, creator),
            Self::Null => Ok(lock.null()),
        }
    }
}

impl<'s, T: ToJS<'s>> ToJS<'s> for NullOrUndefined<T> {
    fn to_js(self, lock: &mut Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error> {
        self.to_js_with_creator(lock, None)
    }

    fn to_js_with_creator(
        self,
        lock: &mut Lock<'s>,
        creator: Option<v8::Local<'s, v8::Object>>,
    ) -> Result<v8::Local<'s, v8::Value>, Error> {
        match self {
            Self::Some(value) => value.to_js_with_creator(lock, creator),
            Self::Null => Ok(lock.null()),
            Self::Undefined => Ok(lock.undefined()),
        }
    }

    fn is_absent(&self) -> bool {
        self.is_undefined()
    }
}

impl<'s, T: ToJS<'s>> ToJS<'s> for LenientOption<T> {
    fn to_js(self, lock: &mut Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error> {
        self.to_js_with_creator(lock, None)
    }

    fn to_js_with_creator(
        self,
        lock: &mut Lock<'s>,
        creator: Option<v8::Local<'s, v8::Object>>,
    ) -> Result<v8::Local<'s, v8::Value>, Error> {
        self.0.to_js_with_creator(lock, creator)
    }

    fn is_absent(&self) -> bool {
        self.is_none()
    }
}

// Like C++ `jsg::Optional<T>`, only `undefined` is absent; `null` goes to `T`.
impl<'s, T: FromJS<'s>> FromJS<'s> for Option<T> {
    type ResultType = Option<T::ResultType>;

    fn type_name() -> String {
        T::type_name()
    }

    fn is_optional() -> bool {
        true
    }

    fn from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Self::ResultType, Error> {
        if value.is_undefined() {
            return Ok(None);
        }
        Ok(Some(T::from_js(lock, value)?))
    }

    fn try_from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Option<Self::ResultType>, Error> {
        Self::try_from_js_in(lock, value, None)
    }

    fn try_from_js_in(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
        parent: Option<v8::Local<'s, v8::Object>>,
    ) -> Result<Option<Self::ResultType>, Error> {
        if value.is_undefined() {
            return Ok(Some(None));
        }
        Ok(T::try_from_js_in(lock, value, parent)?.map(Some))
    }
}

impl<T: Coercible> Type for NonCoercible<T> {
    const UNION_TYPES: UnionTypes = T::UNION_TYPES;

    fn class_name() -> &'static str {
        T::class_name()
    }
}

// Like C++ `NonCoercible<T>` (jsg/web-idl.h), this is the same kind of union
// member as `T`, but converts only a value of exactly that type.
impl<'s, T: Coercible + FromJS<'s>> FromJS<'s> for NonCoercible<T> {
    type ResultType = NonCoercible<T::ResultType>;

    const UNION_MEMBER: UnionMember = T::UNION_MEMBER;

    fn type_name() -> String {
        T::type_name()
    }

    fn from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Self::ResultType, Error> {
        if !T::is_exact(value) {
            let error_msg = format!(
                "Expected a {} value but got {}",
                T::class_name(),
                value.type_of(lock)
            );
            return Err(Error::new_type_error(error_msg));
        }
        Ok(<Self::ResultType>::new(T::from_js(lock, value)?))
    }

    fn try_from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Option<Self::ResultType>, Error> {
        Self::try_from_js_in(lock, value, None)
    }

    fn try_from_js_in(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
        parent: Option<v8::Local<'s, v8::Object>>,
    ) -> Result<Option<Self::ResultType>, Error> {
        if !T::is_exact(value) {
            return Ok(None);
        }
        Ok(T::try_from_js_in(lock, value, parent)?.map(<Self::ResultType>::new))
    }
}

// Like C++ JSG's `kj::Maybe<T>`: a union with it as a variant counts it as nullable, and as `T`.
impl<T: Type> Type for Nullable<T> {
    const UNION_TYPES: UnionTypes = T::UNION_TYPES.nullable();
    const UNION_NAMES: &'static [&'static str] = T::UNION_NAMES;

    fn class_name() -> &'static str {
        T::class_name()
    }
}

// Like C++ `kj::Maybe<T>`, Web IDL nullable conversion reads `undefined` as `null`, and a value
// that `T` does not take is `null` unless the worker has `dont_substitute_null_on_type_error`.
// Nullable arguments remain required; use `NullOrUndefined` to permit omission.
impl<'s, T: FromJS<'s>> FromJS<'s> for Nullable<T> {
    type ResultType = Nullable<T::ResultType>;

    fn type_name() -> String {
        T::type_name()
    }

    fn from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Self::ResultType, Error> {
        match Self::try_from_js(lock, value)? {
            Some(nullable) => Ok(nullable),
            // `T`'s own conversion gives the error.
            None => Ok(Nullable::Some(T::from_js(lock, value)?)),
        }
    }

    fn try_from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Option<Self::ResultType>, Error> {
        Self::try_from_js_in(lock, value, None)
    }

    fn try_from_js_in(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
        parent: Option<v8::Local<'s, v8::Object>>,
    ) -> Result<Option<Self::ResultType>, Error> {
        if value.is_null_or_undefined() {
            return Ok(Some(Nullable::Null));
        }
        // The flag is read only on a mismatch.
        match T::try_from_js_in(lock, value, parent)? {
            Some(value) => Ok(Some(Nullable::Some(value))),
            None if !lock.feature_flags().get_no_substitute_null() => Ok(Some(Nullable::Null)),
            None => Ok(None),
        }
    }
}

// Like C++ `jsg::Optional<kj::Maybe<T>>`: `undefined` is `Undefined`, and any other value
// converts as for `Nullable<T>`.
impl<'s, T: FromJS<'s>> FromJS<'s> for NullOrUndefined<T> {
    type ResultType = NullOrUndefined<T::ResultType>;

    fn type_name() -> String {
        T::type_name()
    }

    fn is_optional() -> bool {
        true
    }

    fn from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Self::ResultType, Error> {
        if value.is_undefined() {
            return Ok(NullOrUndefined::Undefined);
        }
        Ok(Nullable::<T>::from_js(lock, value)?.into())
    }

    fn try_from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Option<Self::ResultType>, Error> {
        Self::try_from_js_in(lock, value, None)
    }

    fn try_from_js_in(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
        parent: Option<v8::Local<'s, v8::Object>>,
    ) -> Result<Option<Self::ResultType>, Error> {
        if value.is_undefined() {
            return Ok(Some(NullOrUndefined::Undefined));
        }
        Ok(Nullable::<T>::try_from_js_in(lock, value, parent)?.map(NullOrUndefined::from))
    }
}

// Like C++ `jsg::LenientOptional<T>`, only `undefined` and a top-level type mismatch are absent;
// `null` goes to `T`.
impl<'s, T: FromJS<'s>> FromJS<'s> for LenientOption<T> {
    type ResultType = LenientOption<T::ResultType>;

    fn type_name() -> String {
        T::type_name()
    }

    fn is_optional() -> bool {
        true
    }

    fn from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Self::ResultType, Error> {
        Ok(Self::try_from_js_in(lock, value, None)?.unwrap_or(LenientOption(None)))
    }

    fn try_from_js_in(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
        parent: Option<v8::Local<'s, v8::Object>>,
    ) -> Result<Option<Self::ResultType>, Error> {
        if value.is_undefined() {
            Ok(Some(LenientOption(None)))
        } else {
            Ok(Some(LenientOption(T::try_from_js_in(lock, value, parent)?)))
        }
    }
}

// =============================================================================
// Array type implementations (Vec<T>)
// =============================================================================

impl<T: Type> Type for Vec<T> {
    const UNION_TYPES: UnionTypes = UnionTypes::SEQUENCE_LIKE;

    fn class_name() -> &'static str {
        "Array"
    }
}

impl<'s, T: ToJS<'s>> ToJS<'s> for Vec<T> {
    fn to_js(self, lock: &mut Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error> {
        self.to_js_with_creator(lock, None)
    }

    fn to_js_with_creator(
        self,
        lock: &mut Lock<'s>,
        creator: Option<v8::Local<'s, v8::Object>>,
    ) -> Result<v8::Local<'s, v8::Value>, Error> {
        // As C++ JSG does, this builds the array from its elements instead of setting them
        // one by one, so no setter a script put on Array.prototype runs. Converting stops at
        // the first element that fails.
        let elements = self
            .into_iter()
            .map(|item| item.to_js_with_creator(lock, creator))
            .collect::<Result<Vec<_>, _>>()?;
        Ok(v8::Array::with_elements(lock, &elements).into())
    }
}

impl<'s, T: Type + FromJS<'s, ResultType = T>> FromJS<'s> for Vec<T> {
    type ResultType = Self;

    fn type_name() -> String {
        "Array".to_owned()
    }

    fn from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Self::ResultType, Error> {
        Self::try_from_js(lock, value)?.ok_or_else(|| {
            Error::new_type_error(format!("Expected Array but got {}", value.type_of(lock)))
        })
    }

    fn try_from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Option<Self::ResultType>, Error> {
        let Ok(array) = v8::Local::<v8::Array>::try_from(value) else {
            return Ok(None);
        };

        // As C++ JSG converts a `kj::Array<T>`: reads the length once, then reads each element
        // with `Get()`, through the prototype chain for a hole, only after the one before it
        // converts. So when an element fails to convert, the getters of later elements haven't
        // run, and an element that a conversion appends past the length isn't converted, while
        // one it removes converts as `undefined`.
        let length = array.len();
        let mut result = Self::new();
        // A sparse array's length can be up to 2^32 - 1 with no elements, so a failure to
        // allocate is an error, not an abort.
        result.try_reserve_exact(length).map_err(|_| {
            Error::new_range_error(format!("Array of length {length} is too large to convert"))
        })?;
        for index in 0..length {
            let Ok(raw_index) = u32::try_from(index) else {
                unreachable!("an array's length is a u32");
            };
            let element = array.get(lock, raw_index)?;
            // As C++ JSG does, reports an element that is not a `T` as that element, while an
            // error from converting one passes through.
            let element = T::try_from_js(lock, element)?.ok_or_else(|| {
                Error::new_incorrect_type(TypeErrorContext::ArrayElement(index), &T::type_name())
            })?;
            result.push(element);
        }
        Ok(Some(result))
    }
}

// =============================================================================
// Record type implementations (Dict<V>)
// =============================================================================

// Like C++ JSG's DictWrapper (jsg/value.h): any object other than an array.
impl<V, K: DictKey> Type for Dict<V, K> {
    const UNION_TYPES: UnionTypes = UnionTypes::RECORD;

    fn class_name() -> &'static str {
        "object"
    }
}

impl<'s, V: ToJS<'s>, K: DictKey> ToJS<'s> for Dict<V, K> {
    fn to_js(self, lock: &mut Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error> {
        self.to_js_with_creator(lock, None)
    }

    fn to_js_with_creator(
        self,
        lock: &mut Lock<'s>,
        creator: Option<v8::Local<'s, v8::Object>>,
    ) -> Result<v8::Local<'s, v8::Value>, Error> {
        let entries = self
            .into_iter()
            .map(|(key, value)| Ok((key, value.to_js_with_creator(lock, creator)?)))
            .collect::<Result<Vec<_>, Error>>()?;
        // The names are the keys' bytes, which V8 decodes as C++ JSG's are.
        let properties: Vec<(&[u8], v8::Local<'s, v8::Value>)> = entries
            .iter()
            .map(|(key, value)| (key.name_bytes(), *value))
            .collect();
        // As Web IDL does for a record, defines each entry as an own data property, unlike C++
        // JSG's DictWrapper, which sets it: no setter on `Object.prototype` runs, and a
        // `__proto__` entry is an own property rather than replacing the prototype.
        Ok(v8::Object::with_data_properties(lock, &properties)?.into())
    }
}

impl<'s, V: FromJS<'s, ResultType = V>, K: DictKey + FromJS<'s, ResultType = K>> FromJS<'s>
    for Dict<V, K>
{
    type ResultType = Self;

    fn type_name() -> String {
        "object".to_owned()
    }

    fn from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Self::ResultType, Error> {
        if let Some(dict) = Self::try_from_js(lock, value)? {
            return Ok(dict);
        }
        let type_name = if value.is_array() {
            "array".to_owned()
        } else {
            value.type_of(lock)
        };
        Err(Error::new_type_error(format!(
            "Expected object but got {type_name}"
        )))
    }

    // As C++ JSG's DictWrapper does, reads and converts the values one at a time, and reports
    // a value that is not a `V` as the value of its entry, while an error from converting one
    // passes through.
    fn try_from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Option<Self::ResultType>, Error> {
        let Ok(object) = v8::Local::<v8::Object>::try_from(value) else {
            return Ok(None);
        };
        if value.is_array() {
            return Ok(None);
        }
        let keys = object.keys(lock)?;
        let mut entries = Vec::with_capacity(keys.len());
        for key in keys {
            let value = object.get_by_name(lock, key.into())?;
            // Like a string argument: the name is a string, so this runs no JavaScript.
            let name = K::from_js(lock, key.into())?;
            // As C++ JSG's DictWrapper does, passes the dictionary on as the value's parent.
            let Some(value) = V::try_from_js_in(lock, value, Some(object))? else {
                // C++ JSG names the entry by the key's WTF-8, as a C string, whatever the key
                // type: a lone surrogate reads as three U+FFFD, and the name ends at a NUL.
                let name = crate::Wtf8String::from_js(lock, key.into())?;
                let name = name.to_string_lossy();
                let name = name.split('\0').next().unwrap_or_default();
                return Err(Error::new_incorrect_type(
                    TypeErrorContext::DictField(name),
                    &V::type_name(),
                ));
            };
            entries.push((name, value));
        }
        Ok(Some(Self::from(entries)))
    }
}

// =============================================================================
// TypedArray implementations
// =============================================================================
//
// The conversions of typed arrays are those of their handles, `Local<'s, T>`, in `v8.rs`. The
// marker types implement `Type`, which names their JavaScript class.

macro_rules! impl_typed_array_type {
    ($($marker:ident),* $(,)?) => {
        $(
            impl Type for v8::$marker {
                const UNION_NAMES: &'static [&'static str] = &[concat!("v8::", stringify!($marker))];

                fn class_name() -> &'static str {
                    stringify!($marker)
                }
            }
        )*
    };
}

impl_typed_array_type!(
    Uint8Array,
    Uint8ClampedArray,
    Uint16Array,
    Uint32Array,
    Int8Array,
    Int16Array,
    Int32Array,
    Float32Array,
    Float64Array,
    BigInt64Array,
    BigUint64Array,
);

// =============================================================================
// ArrayBuffer, ArrayBufferView, SharedArrayBuffer
// =============================================================================
//
// These markers implement `Type` so that their handles can be `#[jsg_oneof]` variants; their
// conversions are those of their handles, in `v8.rs`.

impl Type for v8::ArrayBuffer {
    const UNION_NAMES: &'static [&'static str] = &["v8::ArrayBuffer"];

    fn class_name() -> &'static str {
        "ArrayBuffer"
    }
}

impl Type for v8::ArrayBufferView {
    const UNION_NAMES: &'static [&'static str] = &["v8::ArrayBufferView"];

    fn class_name() -> &'static str {
        "ArrayBufferView"
    }
}

// =============================================================================
// Handle pass-through
// =============================================================================

impl<'s, T> ToJS<'s> for v8::Local<'s, T>
where
    Self: Into<v8::Local<'s, v8::Value>>,
{
    fn to_js(self, _lock: &mut Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error> {
        Ok(self.into())
    }
}

impl<'s> FromJS<'s> for v8::Local<'s, v8::Value> {
    type ResultType = Self;

    fn type_name() -> String {
        // C++ JSG names `v8::Local<v8::Value>` after `v8::Value`.
        "Value".to_owned()
    }

    fn from_js(_lock: &mut Lock<'s>, value: Self) -> Result<Self, Error> {
        Ok(value)
    }
}

// A handle is the type its marker is, as C++ JSG's `v8::Local<T>` is.
impl<M: Type> Type for v8::Local<'_, M> {
    const UNION_TYPES: UnionTypes = M::UNION_TYPES;
    const UNION_NAMES: &'static [&'static str] = M::UNION_NAMES;

    fn class_name() -> &'static str {
        M::class_name()
    }
}

/// Implements `Type` for handle markers. Their Web IDL categories are those that C++ JSG's
/// `webidl` traits (jsg/web-idl.h) give the corresponding `v8::Local<T>`.
macro_rules! impl_marker_type {
    ($($marker:ident: $name:literal, $types:expr;)*) => {
        $(impl Type for v8::$marker {
            const UNION_TYPES: UnionTypes = $types;
            const UNION_NAMES: &'static [&'static str] = &[concat!("v8::", stringify!($marker))];

            fn class_name() -> &'static str {
                $name
            }
        })*
    };
}

impl_marker_type! {
    String: "String", UnionTypes::STRING;
    BigInt: "BigInt", UnionTypes::NUMERIC;
    Object: "Object", UnionTypes::OBJECT;
    Function: "Function", UnionTypes::OTHER;
    Promise: "Promise", UnionTypes::OTHER;
    TypedArray: "TypedArray", UnionTypes::OTHER;
    WasmModuleObject: "WasmModuleObject", UnionTypes::OTHER;
}

// Any value is a `v8::Value`.
impl Type for v8::Value {
    const UNION_NAMES: &'static [&'static str] = &["v8::Value"];

    fn class_name() -> &'static str {
        "Value"
    }
}

/// Implements `FromJS` for handles of markers that C++ JSG converts a value to without coercion
/// (`V8HandleWrapper` in jsg/type-wrapper.h): a value of the marker's type, and nothing else.
macro_rules! impl_handle_from_js {
    ($($marker:ident: $member:expr;)*) => {
        $(impl<'s> FromJS<'s> for v8::Local<'s, v8::$marker> {
            type ResultType = Self;

            const UNION_MEMBER: UnionMember = $member;
            fn type_name() -> String {
                // C++ JSG names `v8::Local<T>` after `T`.
                <v8::$marker as Type>::class_name().to_owned()
            }

            fn from_js(lock: &mut Lock<'s>, value: v8::Local<'s, v8::Value>) -> Result<Self, Error> {
                let type_name = value.type_of(lock);
                Self::try_from_js(lock, value)?.ok_or_else(|| {
                    Error::new_type_error(format!(
                        "Expected {} but got {type_name}",
                        <Self as FromJS<'s>>::type_name()
                    ))
                })
            }

            fn try_from_js(
                _lock: &mut Lock<'s>,
                value: v8::Local<'s, v8::Value>,
            ) -> Result<Option<Self>, Error> {
                Ok(Self::try_from(value).ok())
            }
        })*
    };
}

impl_handle_from_js! {
    String: UnionMember::String;
    BigInt: UnionMember::Numeric;
    Object: UnionMember::Fallible;
    Function: UnionMember::Fallible;
    TypedArray: UnionMember::Fallible;
    WasmModuleObject: UnionMember::Fallible;
}

// =============================================================================
// Persistent handles
// =============================================================================

// A `TracedGlobal<M>` is C++ JSG's `jsg::JsRef<T>` / `jsg::V8Ref<T>`: it converts as a
// `Local<'s, M>` does, and outlives the scope, so it can be a field of a `#[jsg_struct]` that
// a resource keeps or a typed promise carries.

impl<M: Type> Type for v8::TracedGlobal<M> {
    const UNION_TYPES: UnionTypes = M::UNION_TYPES;
    const UNION_NAMES: &'static [&'static str] = M::UNION_NAMES;

    fn class_name() -> &'static str {
        M::class_name()
    }
}

impl<'s, M> ToJS<'s> for v8::TracedGlobal<M>
where
    v8::Local<'s, M>: Into<v8::Local<'s, v8::Value>>,
{
    fn to_js(self, lock: &mut Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error> {
        Ok(self.as_local(lock).into())
    }
}

impl<'s, M> FromJS<'s> for v8::TracedGlobal<M>
where
    v8::Local<'s, M>: FromJS<'s, ResultType = v8::Local<'s, M>>,
{
    type ResultType = Self;

    const UNION_MEMBER: UnionMember = <v8::Local<'s, M> as FromJS<'s>>::UNION_MEMBER;

    fn type_name() -> String {
        <v8::Local<'s, M> as FromJS<'s>>::type_name()
    }

    fn from_js(lock: &mut Lock<'s>, value: v8::Local<'s, v8::Value>) -> Result<Self, Error> {
        let local = <v8::Local<'s, M> as FromJS<'s>>::from_js(lock, value)?;
        Ok(Self::new(lock, local))
    }

    fn try_from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<Option<Self>, Error> {
        Ok(<v8::Local<'s, M> as FromJS<'s>>::try_from_js(lock, value)?
            .map(|local| Self::new(lock, local)))
    }
}

#[cfg(test)]
#[path = "wrappable-test.rs"]
mod tests;
