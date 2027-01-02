// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#![allow(unsafe_code, reason = "creates typed arrays through the V8 FFI")]

//! Typed arrays and `ArrayBuffer`s from Rust sequences.
//!
//! A `Vec` converts to a JavaScript `Array` through [`ToJS`](crate::ToJS). A typed array or an
//! `ArrayBuffer` is an explicit conversion of a slice:
//! [`to_js_typed_array`](ToJsTypedArray::to_js_typed_array) makes the typed array of the element
//! type, and [`to_js_array_buffer`](ToJsArrayBuffer::to_js_array_buffer) makes an `ArrayBuffer` of
//! bytes, which is what C++ JSG makes of a `kj::Array<kj::byte>`.
//!
//! A typed array that comes from JavaScript is a handle, such as `v8::Local<'s, v8::Uint8Array>`,
//! whose `as_slice(lock)` reads its memory in place. For an owned copy, call `to_vec()` on the
//! slice.

use std::sync::Arc;

use crate::Lock;
use crate::isolate_state::IsolateState;
use crate::v8;

/// Converts a slice of numbers to the typed array of its element type: `[u8]` to a
/// `Uint8Array`, `[f64]` to a `Float64Array`, `[i64]` to a `BigInt64Array`, and so on.
///
/// The typed array views a new `ArrayBuffer` that holds the elements. The slice is not borrowed
/// afterwards.
///
/// A `Vec<T>` or an array `[T; N]` calls these through auto-deref:
///
/// ```ignore
/// let bytes: Vec<u8> = encode(input);
/// let typed: v8::Local<v8::Uint8Array> = bytes.to_js_typed_array(lock);
/// ```
pub trait ToJsTypedArray {
    /// The typed array type of the element type, such as [`v8::Uint8Array`] for `u8`.
    type TypedArray;

    /// Creates the typed array holding the elements of `self`.
    #[must_use]
    fn to_js_typed_array<'s>(&self, lock: &mut Lock<'s>) -> v8::Local<'s, Self::TypedArray>;
}

macro_rules! impl_to_js_typed_array {
    ($($elem:ty => $marker:ident, $new_fn:ident;)*) => {
        $(
            impl ToJsTypedArray for [$elem] {
                type TypedArray = v8::$marker;

                fn to_js_typed_array<'s>(&self, lock: &mut Lock<'s>) -> v8::Local<'s, v8::$marker> {
                    let isolate = lock.isolate();
                    // SAFETY: Lock guarantees the isolate is locked and a HandleScope is active.
                    // The C++ side reads `self.len()` elements from `self.as_ptr()` before it
                    // returns, keeps no pointer into `self`, and returns a handle to a new
                    // typed array of the marker's type.
                    unsafe {
                        v8::Local::from_ffi(v8::ffi::$new_fn(
                            isolate.as_ffi(),
                            self.as_ptr(),
                            self.len(),
                        ))
                    }
                }
            }
        )*
    };
}

impl_to_js_typed_array! {
    u8 => Uint8Array, local_new_uint8_array;
    u16 => Uint16Array, local_new_uint16_array;
    u32 => Uint32Array, local_new_uint32_array;
    i8 => Int8Array, local_new_int8_array;
    i16 => Int16Array, local_new_int16_array;
    i32 => Int32Array, local_new_int32_array;
    f32 => Float32Array, local_new_float32_array;
    f64 => Float64Array, local_new_float64_array;
    i64 => BigInt64Array, local_new_bigint64_array;
    u64 => BigUint64Array, local_new_biguint64_array;
}

/// Converts a byte slice to a JavaScript `ArrayBuffer` holding its bytes.
///
/// This is the shape C++ JSG gives a returned `kj::Array<kj::byte>`. For a `Uint8Array`, use
/// [`to_js_typed_array`](ToJsTypedArray::to_js_typed_array). Only `[u8]` implements this, as
/// only `kj::byte` does in C++ JSG: the bytes of wider numbers are in the platform's byte order,
/// and a caller that wants them can take the `buffer` of their typed array.
///
/// The slice is not borrowed afterwards. A `Vec<u8>` or an array `[u8; N]` calls this through
/// auto-deref:
///
/// ```ignore
/// let bytes: Vec<u8> = encode(input);
/// let buffer: v8::Local<v8::ArrayBuffer> = bytes.to_js_array_buffer(lock);
/// ```
pub trait ToJsArrayBuffer {
    /// Creates an `ArrayBuffer` holding the bytes of `self`.
    #[must_use]
    fn to_js_array_buffer<'s>(&self, lock: &mut Lock<'s>) -> v8::Local<'s, v8::ArrayBuffer>;
}

impl ToJsArrayBuffer for [u8] {
    fn to_js_array_buffer<'s>(&self, lock: &mut Lock<'s>) -> v8::Local<'s, v8::ArrayBuffer> {
        v8::ArrayBuffer::new(lock, self)
    }
}

/// The bytes of an `ArrayBuffer`, an `ArrayBufferView` or a `SharedArrayBuffer`, as C++ JSG
/// takes a `kj::Array<kj::byte>` or a `kj::Array<const kj::byte>`, a method parameter or struct
/// field, with `jsg::asBytes()`.
///
/// Anything else is a type error naming `ArrayBuffer or ArrayBufferView`, as in C++.
///
/// Like `asBytes()`, which views the buffer's memory, it keeps the range of the buffer's backing
/// store that the value covers at conversion, and the bytes are read when Rust reads them, with
/// [`to_vec`](Self::to_vec) or [`into_vec`](Self::into_vec), which take the lock, as reading the
/// isolate's memory needs it, however long `Bytes` lives. So a write made in between, by the
/// conversion of a later argument or field, say, is in what Rust reads, as it is in what C++
/// reads. C++ copies the range into a new `Vec`, so Rust never borrows memory that JavaScript or
/// another agent may write. A resizable buffer can decommit its memory, and an immutable one must
/// not be written through what Rust returns, so their bytes are copied at conversion, as
/// `asBytes()` copies them.
///
/// RTTI describes it as C++ describes `kj::Array<kj::byte>`, so TypeScript declares it as
/// `ArrayBuffer | ArrayBufferView` for a parameter. As a return value it converts to a new
/// `ArrayBuffer`, as C++ wraps a `kj::Array<kj::byte>`: one taken from a fixed-length buffer
/// shares that buffer's memory, as the array `asBytes()` returns views it, so a write to either
/// is in both, and bytes copied at conversion or made in Rust are copied into a new buffer. So
/// are the bytes of memory that became immutable after conversion, as `transferToImmutable()`
/// makes a buffer's memory, which C++ would share: JavaScript must not be able to write it. The
/// returned buffer keeps sharing the memory once JavaScript has it, as C++'s does, so if
/// JavaScript later makes the source buffer's memory immutable, the returned buffer can still
/// write it.
///
/// The bytes of a buffer are the memory of the isolate it was converted in, so reading them under
/// the lock of another isolate panics, and returning them there is an internal error. Bytes
/// copied at conversion or made in Rust belong to no isolate.
pub struct Bytes(Content);

/// Where the bytes of a [`Bytes`] are.
enum Content {
    Copied(Vec<u8>),
    /// `length` bytes from `offset` in `store`, a buffer's memory in the isolate whose state is
    /// `isolate`.
    Range {
        store: v8::BackingStore,
        offset: usize,
        length: usize,
        isolate: Arc<IsolateState>,
    },
}

crate::jsg_traced_unchecked!(Bytes);

impl Bytes {
    const TYPE_NAME: &'static str = "ArrayBuffer or ArrayBufferView";

    /// The bytes of `value`, or `None` if it is not a buffer source, in C++'s order: a view,
    /// then an `ArrayBuffer`, then a `SharedArrayBuffer`.
    ///
    /// # Errors
    ///
    /// `RangeError: Failed to allocate memory` if bytes it copies cannot be allocated.
    fn of<'s>(lock: &mut Lock<'s>, value: v8::Local<'s, v8::Value>) -> crate::Result<Option<Self>> {
        if let Ok(view) = v8::Local::<v8::ArrayBufferView>::try_from(value) {
            let (offset, length) = (view.byte_offset(), view.byte_length());
            let buffer = view.buffer(lock);
            if buffer.is_resizable_by_user_javascript() || buffer.is_immutable() {
                return Ok(Some(Self(Content::Copied(view.try_to_vec()?))));
            }
            return Ok(Some(Self::range(
                lock,
                buffer.backing_store(),
                offset,
                length,
            )));
        }
        if let Ok(buffer) = v8::Local::<v8::ArrayBuffer>::try_from(value) {
            if buffer.is_resizable_by_user_javascript() || buffer.is_immutable() {
                return Ok(Some(Self(Content::Copied(buffer.try_to_vec()?))));
            }
            let store = buffer.backing_store();
            let length = store.byte_length();
            return Ok(Some(Self::range(lock, store, 0, length)));
        }
        if let Ok(buffer) = v8::Local::<v8::SharedArrayBuffer>::try_from(value) {
            let store = buffer.backing_store();
            let length = store.byte_length();
            return Ok(Some(Self::range(lock, store, 0, length)));
        }
        Ok(None)
    }

    fn range(lock: &mut Lock<'_>, store: v8::BackingStore, offset: usize, length: usize) -> Self {
        Self(Content::Range {
            store,
            offset,
            length,
            isolate: Arc::clone(lock.isolate_state()),
        })
    }

    /// The number of bytes.
    #[must_use]
    pub fn len(&self) -> usize {
        match &self.0 {
            Content::Copied(bytes) => bytes.len(),
            Content::Range { length, .. } => *length,
        }
    }

    /// Returns `true` if there are no bytes.
    #[must_use]
    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }

    /// A copy of the bytes as they are now.
    ///
    /// # Panics
    /// Panics if `lock` belongs to an isolate other than the one the bytes were converted in.
    #[must_use]
    #[track_caller]
    pub fn to_vec(&self, lock: &Lock<'_>) -> Vec<u8> {
        match &self.0 {
            Content::Copied(bytes) => bytes.clone(),
            Content::Range {
                store,
                offset,
                length,
                isolate,
            } => {
                assert_in_isolate_of(lock, isolate);
                store.copy_range(lock, *offset, *length)
            }
        }
    }

    /// Like [`Self::to_vec`], but fails rather than aborting when the copy cannot be allocated.
    ///
    /// # Errors
    ///
    /// `RangeError: Failed to allocate memory`.
    ///
    /// # Panics
    /// Panics if `lock` belongs to an isolate other than the one the bytes were converted in.
    #[track_caller]
    pub fn try_to_vec(&self, lock: &Lock<'_>) -> crate::Result<Vec<u8>> {
        match &self.0 {
            Content::Copied(bytes) => {
                let mut copy = Vec::new();
                copy.try_reserve_exact(bytes.len())
                    .map_err(|_| crate::Error::new_range_error("Failed to allocate memory"))?;
                copy.extend_from_slice(bytes);
                Ok(copy)
            }
            Content::Range {
                store,
                offset,
                length,
                isolate,
            } => {
                assert_in_isolate_of(lock, isolate);
                store.try_copy_range(lock, *offset, *length)
            }
        }
    }

    /// Like [`Self::into_vec`], but fails rather than aborting when the copy cannot be
    /// allocated.
    ///
    /// # Errors
    ///
    /// `RangeError: Failed to allocate memory`.
    ///
    /// # Panics
    /// Panics if `lock` belongs to an isolate other than the one the bytes were converted in.
    #[track_caller]
    pub fn try_into_vec(self, lock: &Lock<'_>) -> crate::Result<Vec<u8>> {
        match self.0 {
            Content::Copied(bytes) => Ok(bytes),
            Content::Range { .. } => self.try_to_vec(lock),
        }
    }

    /// The bytes as they are now, copied unless conversion already copied them.
    ///
    /// # Panics
    /// Panics if `lock` belongs to an isolate other than the one the bytes were converted in.
    #[must_use]
    #[track_caller]
    pub fn into_vec(self, lock: &Lock<'_>) -> Vec<u8> {
        match self.0 {
            Content::Copied(bytes) => bytes,
            Content::Range {
                store,
                offset,
                length,
                isolate,
            } => {
                assert_in_isolate_of(lock, &isolate);
                store.copy_range(lock, offset, length)
            }
        }
    }
}

const OTHER_ISOLATE: &str =
    "attempt to use a jsg::Bytes in an isolate other than the one it was created in";

/// Returns `true` if `lock` belongs to the isolate of `isolate`, whose memory the bytes are:
/// another isolate's lock does not keep that isolate's JavaScript from writing them, nor give the
/// thread access to its memory.
fn in_isolate_of(lock: &Lock<'_>, isolate: &IsolateState) -> bool {
    !isolate.is_closed() && isolate.belongs_to(lock.isolate().as_ffi())
}

/// Panics unless [`in_isolate_of`].
#[track_caller]
fn assert_in_isolate_of(lock: &Lock<'_>, isolate: &IsolateState) {
    assert!(in_isolate_of(lock, isolate), "{OTHER_ISOLATE}");
}

impl From<Vec<u8>> for Bytes {
    fn from(bytes: Vec<u8>) -> Self {
        Self(Content::Copied(bytes))
    }
}

/// An `ArrayBuffer` or a view of one, borrowed: C++ `jsg::JsBufferSource`. Unlike [`Bytes`], it
/// is never copied at conversion, and it rejects a `SharedArrayBuffer` itself (but not a view of
/// one), as C++ does.
pub enum BufferSource<'s> {
    Buffer(v8::Local<'s, v8::ArrayBuffer>),
    View(v8::Local<'s, v8::ArrayBufferView>),
}

impl<'s> BufferSource<'s> {
    /// Whether the bytes are shared memory, which another agent may write at any time.
    #[must_use]
    pub fn is_shared(&self) -> bool {
        match self {
            Self::Buffer(buffer) => buffer.is_shared(),
            Self::View(view) => view.as_unshared_raw_slice().is_none(),
        }
    }

    /// Whether the bytes are immutable, as `transferToImmutable()` makes them, which C++
    /// `JsBufferSource::isImmutable()` reports. C++'s writable accessors refuse such bytes.
    #[must_use]
    pub fn is_immutable(&self, lock: &mut Lock<'s>) -> bool {
        match self {
            Self::Buffer(buffer) => buffer.is_immutable(),
            Self::View(view) => view.buffer(lock).is_immutable(),
        }
    }

    /// The bytes, unborrowed, under the rules of the handle's `as_raw_slice()`.
    #[must_use]
    pub fn as_raw_slice(&self) -> *mut [u8] {
        match self {
            Self::Buffer(buffer) => buffer.as_raw_slice(),
            Self::View(view) => view.as_raw_slice(),
        }
    }

    /// Runs `f` on the bytes: borrowed, or copied first if they are shared memory, which Rust
    /// must not borrow.
    ///
    /// # Errors
    ///
    /// A `RangeError` if the copy of shared memory could not be allocated.
    pub fn with_bytes<R>(&self, lock: &Lock<'s>, f: impl FnOnce(&[u8]) -> R) -> crate::Result<R> {
        Ok(match self {
            Self::Buffer(buffer) if !buffer.is_shared() => f(buffer.as_slice(lock)),
            Self::Buffer(buffer) => f(&buffer.try_to_vec()?),
            Self::View(view) if view.as_unshared_raw_slice().is_some() => f(view.as_slice(lock)),
            Self::View(view) => f(&view.try_to_vec()?),
        })
    }
}

impl crate::TypeInfo for BufferSource<'_> {
    fn describe(_cx: &mut crate::rtti::Context) -> crate::rtti::Type {
        crate::rtti::Type::Builtin(crate::rtti::Builtin::JsgBufferSource)
    }
}

impl<'s> crate::FromJS<'s> for BufferSource<'s> {
    type ResultType = Self;

    fn type_name() -> String {
        "BufferSource".to_owned()
    }

    fn from_js(lock: &mut Lock<'s>, value: v8::Local<'s, v8::Value>) -> crate::Result<Self> {
        let type_of = value.type_of(lock);
        Self::try_from_js(lock, value)?.ok_or_else(|| {
            crate::Error::new_type_error(format!("Expected BufferSource but got {type_of}"))
        })
    }

    fn try_from_js(
        _lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> crate::Result<Option<Self>> {
        if let Ok(buffer) = v8::Local::<v8::ArrayBuffer>::try_from(value) {
            return Ok(Some(Self::Buffer(buffer)));
        }
        if let Ok(view) = v8::Local::<v8::ArrayBufferView>::try_from(value) {
            return Ok(Some(Self::View(view)));
        }
        Ok(None)
    }
}

/// A `#[jsg_oneof]` variant, as `kj::Array<kj::byte>` is one of a `kj::OneOf`.
impl crate::Type for Bytes {
    // A Web IDL buffer source type, which is interface-like, as C++ JSG's `kj::Array<kj::byte>`.
    const UNION_TYPES: crate::UnionTypes = crate::UnionTypes::INTERFACE_LIKE;
    const UNION_NAMES: &'static [&'static str] = &["jsg::Bytes"];

    fn class_name() -> &'static str {
        Self::TYPE_NAME
    }
}

impl crate::TypeInfo for Bytes {
    fn describe(_cx: &mut crate::rtti::Context) -> crate::rtti::Type {
        crate::rtti::Type::Bytes
    }
}

impl<'s> crate::FromJS<'s> for Bytes {
    type ResultType = Self;

    fn type_name() -> String {
        Self::TYPE_NAME.to_owned()
    }

    fn from_js(lock: &mut Lock<'s>, value: v8::Local<'s, v8::Value>) -> crate::Result<Self> {
        Self::try_from_js(lock, value)?.ok_or_else(|| {
            crate::Error::new_type_error(format!(
                "Expected {} but got {}",
                Self::TYPE_NAME,
                value.type_of(lock)
            ))
        })
    }

    fn try_from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> crate::Result<Option<Self>> {
        Self::of(lock, value)
    }
}

impl<'s> crate::ToJS<'s> for Bytes {
    fn to_js(self, lock: &mut Lock<'s>) -> crate::Result<v8::Local<'s, v8::Value>> {
        match self.0 {
            Content::Copied(bytes) => Ok(bytes.to_js_array_buffer(lock).into()),
            Content::Range {
                store,
                offset,
                length,
                isolate,
            } => {
                if !in_isolate_of(lock, &isolate) {
                    return Err(crate::Error::new_internal_error(OTHER_ISOLATE));
                }
                Ok(store.array_buffer_over_range(lock, offset, length).into())
            }
        }
    }
}
