// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#![allow(unsafe_code, reason = "serializes values through the V8 FFI")]

//! Structured serialization of JavaScript values, in the format of C++ JSG's `jsg::Serializer`
//! and `jsg::Deserializer`.
//!
//! Each reads what the other writes, and [`serialize`] writes the same bytes as
//! `jsg::Serializer` with its default options. That covers what V8's serializer supports, plus:
//!
//! - Native errors, as host objects with their own properties (including `stack`), when the
//!   `enhanced_error_serialization` compatibility flag is on.
//! - Workerd API objects whose C++ type is serializable, such as `Blob` and `Headers`, through
//!   their own serializers, and a `DOMException`, whichever implementation made it, as C++ JSG
//!   writes it.
//! - Rust resources whose type implements [`Serializable`], through it; see below.
//! - Instances of the runtime's classes implemented in JavaScript that opt into the per-isolate
//!   bootstrap's protocol for them. [`serialize`] writes the data
//!   that the class's `clone` function returns for an instance, and [`deserialize`] makes the
//!   copy from the class's prototype, without calling its constructor, and passes it the data
//!   with the class's `deserialize` function once it has read the whole value.
//!
//! A `SharedArrayBuffer` is written as a reference that [`deserialize`] cannot resolve. Transfer
//! lists, externals and the `jsg::Serializer` options other than `version` are not supported.
//!
//! # Serializable resources
//!
//! A resource type is serializable, as a C++ type declared `JSG_SERIALIZABLE` is, if it implements
//! [`Serializable`]. Every serializer goes through it, C++ JSG's as well as this module's, so the
//! resource can be passed to `structuredClone()`, stored, and sent over RPC. Writing a resource
//! writes its tag and then whatever [`Serializable::serialize`] writes.
//!
//! A type that also implements [`Deserializable`] can be read back, once
//! [`register_deserializable`] has registered it. The registration is per process, as a value can
//! reach a Worker that never made the resource; it is made at startup, as creating the first Realm
//! freezes the registrations. A type that implements only [`Serializable`] is written but not read, as C++
//! `JSG_ONEWAY_SERIALIZABLE` is: another type registered for its tag reads it.
//!
//! The tags share one space with the C++ types', `rpc::SerializationTag` in
//! `worker-interface.capnp`, which the embedder uses too. A tag's format never changes once data
//! has been written with it: a new format takes a new tag, and the old one moves to
//! [`Deserializable::OLD_TAGS`]. A tag that C++ JSG reads itself, such as a native error's, fails
//! to compile. Creating a Realm panics if a C++ type reads a tag that a Rust type is registered
//! for, unless [`register_deserializable_replacing_cpp`] registered it: a type ported to Rust
//! behind an autogate registers its reader that way only while the gate is on, and both must then
//! read what the other writes.
//!
//! ```ignore
//! impl jsg::ser::Serializable for Point {
//!     const TAG: u32 = 1000;
//!
//!     fn serialize(&self, _lock: &mut jsg::Lock<'_>, ser: &mut Serializer<'_>) -> jsg::Result<()> {
//!         ser.write_u32(self.x);
//!         ser.write_u32(self.y);
//!         Ok(())
//!     }
//! }
//!
//! impl jsg::ser::Deserializable for Point {
//!     fn deserialize(lock: &mut jsg::Lock<'_>, _tag: u32, de: &mut Deserializer<'_>)
//!         -> jsg::Result<jsg::Rc<Self>> {
//!         let point = Point { x: de.read_u32()?, y: de.read_u32()? };
//!         Ok(jsg::Rc::new(lock, point))
//!     }
//! }
//!
//! jsg::ser::register_deserializable::<Point>();
//! ```

use std::any::TypeId;
use std::collections::BTreeMap;
use std::pin::Pin;
use std::sync::Mutex;
use std::sync::MutexGuard;
use std::sync::OnceLock;
use std::sync::PoisonError;

use crate::Error;
use crate::Lock;
use crate::Rc;
use crate::Resource;
use crate::ToJS;
use crate::v8;
use crate::v8::ffi;

/// Options of [`serialize_with_options`], as those of `jsg::Serializer::Options` it supports.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct SerializeOptions {
    /// The version of V8's format to write, rather than the latest. V8 writes versions 13 and
    /// later, up to its latest.
    pub version: Option<u32>,
}

/// Serializes `value`, with a header, as `jsg::Serializer` does.
///
/// # Errors
///
/// Serialization runs JavaScript (getters, Proxy traps, and the `clone` functions of classes
/// implemented in JavaScript). If it throws, or `value` can't be
/// serialized (a `DataCloneError`), or an exception or a termination is already pending, the
/// exception stays pending and the error is one for which [`Error::is_pending`] is true. Return
/// it, as for [`v8::Local::<v8::Function>::call`].
pub fn serialize<'s>(
    lock: &mut Lock<'s>,
    value: v8::Local<'s, v8::Value>,
) -> Result<Vec<u8>, Error> {
    serialize_with_options(lock, value, SerializeOptions::default())
}

/// [`serialize`] with `options`, as `jsg::Serializer` with those options.
///
/// # Errors
///
/// As for [`serialize`]. A version V8 can't write fails with a pending `DataCloneError`.
pub fn serialize_with_options<'s>(
    lock: &mut Lock<'s>,
    value: v8::Local<'s, v8::Value>,
    options: SerializeOptions,
) -> Result<Vec<u8>, Error> {
    value.debug_assert_isolate(lock);
    let errors_are_host_objects = lock.feature_flags().get_enhanced_error_serialization();
    v8::call_into_js(lock, |lock| {
        let mut data = Vec::new();
        // SAFETY: the lock guarantees the isolate is locked and a HandleScope is active, and
        // `value` belongs to its scope.
        let ok = unsafe {
            v8::ffi::local_serialize(
                lock.isolate().as_ffi(),
                value.as_ffi(),
                errors_are_host_objects,
                options.version.into(),
                &mut data,
            )
        }?;
        Ok(ok.then_some(data))
    })
}

/// Deserializes a value that [`serialize`] or `jsg::Serializer` wrote, as `jsg::Deserializer`
/// does with its default options.
///
/// Runs no JavaScript but the `deserialize` functions of the classes implemented in JavaScript
/// whose instances the value holds, once it has read the whole value.
///
/// # Errors
///
/// If `data` is malformed or names an unknown API type or class, or a type's deserializer or a
/// class's `deserialize` function throws, or an exception or a termination is already pending,
/// the exception stays pending and the error is one for which [`Error::is_pending`] is true. So
/// it does, as a `DataCloneError`, if the value holds an instance of a class implemented in
/// JavaScript while C++ code has disallowed JavaScript execution (`jsg::DisallowJavaScriptScope`).
/// If the header is missing or of an unsupported version, the error is an internal one.
pub fn deserialize<'s>(
    lock: &mut Lock<'s>,
    data: &[u8],
) -> Result<v8::Local<'s, v8::Value>, Error> {
    deserialize_with(lock, data, DeserializeOptions::default())
}

/// The options of [`deserialize_with`], those of `jsg::Deserializer::Options` that it supports.
#[derive(Debug, Clone, Copy)]
pub struct DeserializeOptions {
    /// Whether an error read from the data gets the `stack` it was written with. If not, it
    /// keeps the stack it gets when created. `true` by default, as in C++ JSG.
    pub preserve_stack_in_errors: bool,
}

impl Default for DeserializeOptions {
    fn default() -> Self {
        Self {
            preserve_stack_in_errors: true,
        }
    }
}

/// Deserializes as [`deserialize`] does, as `jsg::Deserializer` does with `options`.
///
/// # Errors
///
/// As for [`deserialize`].
pub fn deserialize_with<'s>(
    lock: &mut Lock<'s>,
    data: &[u8],
    options: DeserializeOptions,
) -> Result<v8::Local<'s, v8::Value>, Error> {
    v8::call_into_js(lock, |lock| {
        // SAFETY: the lock guarantees the isolate is locked and a HandleScope is active. The
        // result belongs to the lock's scope.
        let value = unsafe {
            v8::ffi::value_deserialize(
                lock.isolate().as_ffi(),
                data,
                options.preserve_stack_in_errors,
            )
        }?;
        // SAFETY: as above.
        Ok(unsafe { v8::Local::from_ffi_maybe(value) })
    })
}

/// The message of the `DataCloneError` that C++ JSG's `jsg::Deserializer` throws when a host
/// object's data ends too soon.
const MALFORMED_DATA_MESSAGE: &str = "Deserialization failed: the data is malformed.";

/// A resource type whose instances can be serialized, as a C++ type declared `JSG_SERIALIZABLE`
/// or `JSG_ONEWAY_SERIALIZABLE` can; see the [module documentation](self).
///
/// `#[jsg_resource]` finds the implementation: nothing else is needed for every serializer to
/// write the type's instances. An instance of a type that doesn't implement this trait throws a
/// `DataCloneError`, as one of a C++ type that isn't serializable does.
pub trait Serializable: Resource {
    /// The tag written before the resource, which names the reader of what follows.
    const TAG: u32;

    /// Writes the resource. The tag is already written.
    ///
    /// Runs under the isolate lock, with V8's serializer on the stack. It may run JavaScript,
    /// through [`Serializer::write_value`] or otherwise.
    ///
    /// # Errors
    ///
    /// An error makes the whole serialization throw it.
    fn serialize(&self, lock: &mut Lock<'_>, serializer: &mut Serializer<'_>) -> Result<(), Error>;
}

/// A [`Serializable`] type that can be read back, once [`register_deserializable`] has
/// registered it.
pub trait Deserializable: Serializable {
    /// The tags of older formats that [`deserialize`](Self::deserialize) still reads, besides
    /// [`Serializable::TAG`].
    const OLD_TAGS: &'static [u32] = &[];

    /// Reads a resource that [`Serializable::serialize`] wrote with `tag`, which is
    /// [`Serializable::TAG`] or one of [`OLD_TAGS`](Self::OLD_TAGS), reading exactly what it
    /// wrote, in the same order.
    ///
    /// Runs while V8 reads the value, when no JavaScript can run: an attempt fails the read with
    /// a `DataCloneError`. It may read values, check their types, create objects and resources;
    /// it must not call functions, get or set properties that could run accessors, or convert
    /// objects to primitives. Work on what it read that can run JavaScript goes in a callback
    /// given to [`Deserializer::after_read`].
    ///
    /// # Errors
    ///
    /// An error makes the whole deserialization throw it.
    fn deserialize(
        lock: &mut Lock<'_>,
        tag: u32,
        deserializer: &mut Deserializer<'_>,
    ) -> Result<Rc<Self>, Error>;
}

/// The type-erased [`Serializable`] of a resource, which
/// [`GarbageCollected::serializable`](crate::GarbageCollected::serializable) returns.
#[doc(hidden)]
pub trait ErasedSerializable {
    /// Writes the resource's tag, then the resource.
    ///
    /// # Errors
    ///
    /// As for [`Serializable::serialize`].
    fn serialize_with_tag(
        &self,
        lock: &mut Lock<'_>,
        serializer: &mut Serializer<'_>,
    ) -> Result<(), Error>;
}

impl<R: Serializable> ErasedSerializable for R {
    fn serialize_with_tag(
        &self,
        lock: &mut Lock<'_>,
        serializer: &mut Serializer<'_>,
    ) -> Result<(), Error> {
        const {
            assert!(
                !is_reserved(R::TAG),
                "a Serializable type uses a tag that C++ JSG reads itself"
            );
        };
        serializer.write_u32(R::TAG);
        self.serialize(lock, serializer)
    }
}

/// What a [`Serializable`] resource writes itself to: the serializer of the value it is in,
/// which C++ JSG's `jsg::Serializer` or this module's [`serialize`] drives.
pub struct Serializer<'a> {
    ser: Pin<&'a mut ffi::ValueSerializer>,
}

impl Serializer<'_> {
    /// Writes `value` as a variable-length integer, as `jsg::Serializer::writeRawUint32()` does.
    pub fn write_u32(&mut self, value: u32) {
        ffi::value_serializer_write_uint32(self.ser.as_mut(), value);
    }

    /// Writes `value` as a variable-length integer, as `jsg::Serializer::writeRawUint64()` does.
    pub fn write_u64(&mut self, value: u64) {
        ffi::value_serializer_write_uint64(self.ser.as_mut(), value);
    }

    /// Writes `bytes` as they are, as `jsg::Serializer::writeRawBytes()` does: the reader must
    /// know how many to read.
    pub fn write_raw_bytes(&mut self, bytes: &[u8]) {
        ffi::value_serializer_write_raw_bytes(self.ser.as_mut(), bytes);
    }

    /// Writes the length of `bytes`, then `bytes`, as `jsg::Serializer::writeLengthDelimited()`
    /// does; [`Deserializer::read_length_delimited_bytes`] reads them.
    ///
    /// # Errors
    ///
    /// A `DataCloneError` if `bytes` has 2^32 or more bytes.
    pub fn write_length_delimited(&mut self, bytes: &[u8]) -> Result<(), Error> {
        let length = u32::try_from(bytes.len())
            .map_err(|_| Error::new_data_clone_error("The data is too large to serialize."))?;
        self.write_u32(length);
        self.write_raw_bytes(bytes);
        Ok(())
    }

    /// Writes `value`, nested in the resource, as `jsg::Serializer::write()` does from a type's
    /// `serialize()`; [`Deserializer::read_value`] reads it. An object written more than once in
    /// the whole value is read back as the same object.
    ///
    /// # Errors
    ///
    /// Writing the value runs JavaScript (getters, Proxy traps). If it throws, or `value` can't
    /// be serialized, the exception stays pending and the error is one for which
    /// [`Error::is_pending`] is true.
    pub fn write_value<'s>(
        &mut self,
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> Result<(), Error> {
        value.debug_assert_isolate(lock);
        let ser = self.ser.as_mut();
        v8::call_into_js(lock, |lock| {
            // SAFETY: the lock guarantees the isolate is locked with a context entered, and
            // `value` belongs to its scope.
            let written = unsafe {
                ffi::value_serializer_write_value(lock.isolate().as_ffi(), ser, value.raw())
            };
            Ok(written.then_some(()))
        })
    }
}

/// What a [`Deserializable`] resource is read from: the deserializer of the value it is in, which
/// C++ JSG's `jsg::Deserializer` or this module's [`deserialize`] drives.
pub struct Deserializer<'a> {
    deser: Pin<&'a mut ffi::ValueDeserializer>,
    after_read: Pin<&'a mut ffi::AfterReadSink>,
}

impl<'a> Deserializer<'a> {
    /// Reads what [`Serializer::write_u32`] wrote.
    ///
    /// # Errors
    ///
    /// A `DataCloneError` if the data ends too soon, as C++ JSG throws.
    pub fn read_u32(&mut self) -> Result<u32, Error> {
        let mut value = 0;
        if ffi::value_deserializer_read_uint32(self.deser.as_mut(), &mut value) {
            Ok(value)
        } else {
            Err(malformed())
        }
    }

    /// Reads what [`Serializer::write_u64`] wrote.
    ///
    /// # Errors
    ///
    /// As for [`read_u32`](Self::read_u32).
    pub fn read_u64(&mut self) -> Result<u64, Error> {
        let mut value = 0;
        if ffi::value_deserializer_read_uint64(self.deser.as_mut(), &mut value) {
            Ok(value)
        } else {
            Err(malformed())
        }
    }

    /// Reads the next `size` bytes, which [`Serializer::write_raw_bytes`] wrote, without copying
    /// them from the data being read.
    ///
    /// # Errors
    ///
    /// As for [`read_u32`](Self::read_u32).
    pub fn read_raw_bytes(&mut self, size: usize) -> Result<&'a [u8], Error> {
        let mut data = 0;
        if !ffi::value_deserializer_read_raw_bytes(self.deser.as_mut(), size, &mut data) {
            return Err(malformed());
        }
        if size == 0 {
            return Ok(&[]);
        }
        // SAFETY: V8 checked that `size` bytes from `data` are within the data the deserializer
        // reads, which outlives it, and so the borrow of it that `'a` is.
        Ok(unsafe { std::slice::from_raw_parts(std::ptr::with_exposed_provenance(data), size) })
    }

    /// Reads what [`Serializer::write_length_delimited`] wrote, as
    /// `jsg::Deserializer::readLengthDelimitedBytes()` does.
    ///
    /// # Errors
    ///
    /// As for [`read_u32`](Self::read_u32).
    pub fn read_length_delimited_bytes(&mut self) -> Result<&'a [u8], Error> {
        let length = usize::try_from(self.read_u64()?).map_err(|_| malformed())?;
        self.read_raw_bytes(length)
    }

    /// Reads a value that [`Serializer::write_value`] wrote, as `jsg::Deserializer::readValue()`
    /// does from a type's `deserialize()`.
    ///
    /// It may contain instances of classes implemented in JavaScript that are not initialized
    /// yet, as their `deserialize` functions run only once the whole value is read. Keep such a
    /// value as it is; read its properties only if the writer wrote it from state that can't
    /// contain one.
    ///
    /// # Errors
    ///
    /// If the data is malformed, or reading the value throws, the exception stays pending and
    /// the error is one for which [`Error::is_pending`] is true.
    pub fn read_value<'s>(
        &mut self,
        lock: &mut Lock<'s>,
    ) -> Result<v8::Local<'s, v8::Value>, Error> {
        let deser = self.deser.as_mut();
        v8::call_into_js(lock, |lock| {
            // SAFETY: the lock guarantees the isolate is locked with a context entered. The
            // result belongs to the lock's scope.
            Ok(unsafe {
                v8::Local::from_ffi_maybe(ffi::value_deserializer_read_value(
                    lock.isolate().as_ffi(),
                    deser,
                ))
            })
        })
    }

    /// The version of V8's format that the value was written in.
    #[must_use]
    pub fn version(&self) -> u32 {
        ffi::value_deserializer_wire_format_version(self.deser.as_ref().get_ref())
    }

    /// Has `callback` run once the whole value is read and every instance of a class implemented
    /// in JavaScript in it initialized, where JavaScript can run, as
    /// `jsg::Deserializer::afterRead()` does. For work on what
    /// [`Deserializable::deserialize`] read that can run JavaScript, which it must not do
    /// itself: it returns its resource at once, and finishes it in the callback. JavaScript that
    /// an earlier callback runs can reach the resource first, so it must be consistent from the
    /// start.
    ///
    /// Callbacks run in the order they were added. If one fails, the read throws its error and
    /// the rest don't run; if the read fails first, none does. Where the caller has disallowed
    /// JavaScript execution, the read throws a `DataCloneError` instead.
    ///
    /// # Errors
    ///
    /// An internal error if C++ fails to allocate.
    pub fn after_read(
        &mut self,
        callback: impl for<'s> FnOnce(&mut Lock<'s>) -> Result<(), Error> + 'static,
    ) -> Result<(), Error> {
        ffi::after_read_sink_add(
            self.after_read.as_mut(),
            Box::new(AfterReadCallback(Box::new(callback))),
        )?;
        Ok(())
    }
}

fn malformed() -> Error {
    Error::new_data_clone_error(MALFORMED_DATA_MESSAGE)
}

/// What [`Deserializer::after_read`] runs.
type AfterReadFn = dyn for<'s> FnOnce(&mut Lock<'s>) -> Result<(), Error>;

/// A callback given to [`Deserializer::after_read`], as C++ holds it.
#[doc(hidden)]
pub struct AfterReadCallback(Box<AfterReadFn>);

/// Reads a resource of a registered type, and returns its wrapper.
type ReadFn = for<'s> fn(
    &mut Lock<'s>,
    u32,
    &mut Deserializer<'_>,
) -> Result<v8::Local<'s, v8::Value>, Error>;

/// A registered reader.
#[derive(Clone, Copy)]
struct Reader {
    type_id: TypeId,
    type_name: &'static str,
    read: ReadFn,
    /// Whether [`register_deserializable_replacing_cpp`] registered it.
    replaces_cpp: bool,
}

/// The readers registered, by tag, until creating the first Realm moves them to [`READERS`].
static REGISTERED: Mutex<BTreeMap<u32, Reader>> = Mutex::new(BTreeMap::new());

/// The readers registered before the first Realm was created, by tag, which never change after
/// that, so that a read, which C++ JSG's `jsg::Deserializer` makes for every workerd API object it
/// reads, takes no lock. Set with [`REGISTERED`] locked.
static READERS: OnceLock<BTreeMap<u32, Reader>> = OnceLock::new();

/// The tags that C++ JSG reads and writes itself, before it asks any type, in
/// `rpc::SerializationTag`: `invalid`, `nativeError`, `jsSerializable`, `domExceptionV3` and
/// `quotaExceededError`. A type that wrote one would be read as something else. Public for
/// jsg-test, which checks it against `rpc::SerializationTag`.
#[doc(hidden)]
pub const RESERVED_TAGS: [u32; 5] = [0, 10, 23, 24, 25];

const fn is_reserved(tag: u32) -> bool {
    let mut i = 0;
    while i < RESERVED_TAGS.len() {
        if RESERVED_TAGS[i] == tag {
            return true;
        }
        i += 1;
    }
    false
}

const fn any_reserved(tags: &[u32]) -> bool {
    let mut i = 0;
    while i < tags.len() {
        if is_reserved(tags[i]) {
            return true;
        }
        i += 1;
    }
    false
}

/// Whether `tag` and `old_tags` name a tag more than once.
const fn any_repeated(tag: u32, old_tags: &[u32]) -> bool {
    let mut i = 0;
    while i < old_tags.len() {
        if old_tags[i] == tag {
            return true;
        }
        let mut j = i + 1;
        while j < old_tags.len() {
            if old_tags[i] == old_tags[j] {
                return true;
            }
            j += 1;
        }
        i += 1;
    }
    false
}

fn registered() -> MutexGuard<'static, BTreeMap<u32, Reader>> {
    REGISTERED.lock().unwrap_or_else(PoisonError::into_inner)
}

fn readers() -> Option<&'static BTreeMap<u32, Reader>> {
    READERS.get()
}

/// Moves the readers registered so far to [`READERS`], if the first Realm hasn't already, and
/// returns them.
fn freeze() -> &'static BTreeMap<u32, Reader> {
    if let Some(readers) = readers() {
        return readers;
    }
    let mut registered = registered();
    READERS.get_or_init(|| std::mem::take(&mut *registered))
}

/// Registers `T` to read what is written with [`Serializable::TAG`] and with each of
/// [`Deserializable::OLD_TAGS`], in every isolate of the process. Registering a type again does
/// nothing.
///
/// Call it at startup, before the first isolate: creating the first Realm freezes the
/// registrations, and each Realm checks them against its C++ types when it is created. A value
/// with a tag that no reader is registered for fails to deserialize with an internal error, as one
/// with a tag C++ JSG doesn't know does.
///
/// A tag that C++ JSG reads itself, such as that of a native error, or one that `T` names twice,
/// fails to compile.
///
/// # Panics
///
/// Panics if one of the tags is registered for another type, as C++ JSG fails on a duplicate tag,
/// if `T` is already registered by [`register_deserializable_replacing_cpp`], or if the first
/// Realm has been created and `T` is not registered yet. Creating the Realm of an isolate in which
/// a C++ type reads one of the tags panics too.
pub fn register_deserializable<T: Deserializable>() {
    register::<T>(false);
}

/// Registers `T` as [`register_deserializable`] does, to read its tags in place of the C++ type
/// that reads them, if there is one.
///
/// For a type ported to Rust, while the autogate of the port is on. Each must then read what the
/// other writes, as data and RPC peers may have the gate in the other state.
///
/// # Panics
///
/// As [`register_deserializable`], except that a C++ type may read the tags.
pub fn register_deserializable_replacing_cpp<T: Deserializable>() {
    register::<T>(true);
}

fn register<T: Deserializable>(replaces_cpp: bool) {
    const {
        assert!(
            !is_reserved(T::TAG) && !any_reserved(T::OLD_TAGS),
            "a Deserializable type uses a tag that C++ JSG reads itself"
        );
        assert!(
            !any_repeated(T::TAG, T::OLD_TAGS),
            "a Deserializable type names a tag twice"
        );
    };
    let reader = Reader {
        type_id: TypeId::of::<T>(),
        type_name: std::any::type_name::<T>(),
        read: read_resource::<T>,
        replaces_cpp,
    };
    let tags = std::iter::once(T::TAG).chain(T::OLD_TAGS.iter().copied());
    let mut registered = registered();
    match readers() {
        Some(readers) => assert!(
            !adds_reader(readers, tags, reader),
            "{} is registered after the first Realm was created",
            reader.type_name,
        ),
        None => add_reader(&mut registered, tags, reader),
    }
}

/// Registers `reader` for `tags` in `readers`. Checks every tag before it adds any, so that a
/// registration that panics registers nothing.
///
/// # Panics
///
/// As [`register_deserializable`].
fn add_reader(
    readers: &mut BTreeMap<u32, Reader>,
    tags: impl Iterator<Item = u32> + Clone,
    reader: Reader,
) {
    if adds_reader(readers, tags.clone(), reader) {
        for tag in tags {
            readers.insert(tag, reader);
        }
    }
}

/// Whether registering `reader` for `tags` adds a tag to `readers`, which it doesn't if it is
/// already registered for all of them.
///
/// # Panics
///
/// As [`register_deserializable`].
fn adds_reader(
    readers: &BTreeMap<u32, Reader>,
    tags: impl Iterator<Item = u32>,
    reader: Reader,
) -> bool {
    let mut adds = false;
    for tag in tags {
        match readers.get(&tag) {
            Some(existing) => {
                assert!(
                    existing.type_id == reader.type_id,
                    "serialization tag {tag} is registered for both {} and {}",
                    existing.type_name,
                    reader.type_name,
                );
                assert!(
                    existing.replaces_cpp == reader.replaces_cpp,
                    "{} is registered both to replace C++ readers and not to",
                    reader.type_name,
                );
            }
            None => adds = true,
        }
    }
    adds
}

/// The first tag in `readers` that a C++ type reads, as `cpp_reads` says, and that a reader not
/// registered to replace C++ readers is registered for, with that reader's type name.
fn cpp_conflict(
    readers: &BTreeMap<u32, Reader>,
    cpp_reads: impl Fn(u32) -> bool,
) -> Option<(u32, &'static str)> {
    readers
        .iter()
        .find(|(tag, reader)| !reader.replaces_cpp && cpp_reads(**tag))
        .map(|(tag, reader)| (*tag, reader.type_name))
}

/// Checks the registered readers against the C++ types that read the tags, as `cpp_reads` says,
/// when a Realm is created, freezing them if it is the first.
///
/// # Panics
///
/// Panics if a C++ type reads a tag that a type registered by [`register_deserializable`] reads,
/// as C++ JSG fails on a duplicate tag.
#[expect(
    clippy::panic,
    reason = "a tag that two types read is fatal, as C++ JSG makes a duplicate tag"
)]
pub(crate) fn check_cpp_readers(cpp_reads: impl Fn(u32) -> bool) {
    if let Some((tag, type_name)) = cpp_conflict(freeze(), cpp_reads) {
        panic!(
            "serialization tag {tag} is registered for {type_name} and for a C++ type; \
             register_deserializable_replacing_cpp() registers a type that replaces it"
        );
    }
}

fn read_resource<'s, T: Deserializable>(
    lock: &mut Lock<'s>,
    tag: u32,
    deserializer: &mut Deserializer<'_>,
) -> Result<v8::Local<'s, v8::Value>, Error> {
    let resource = T::deserialize(lock, tag, deserializer)?;
    resource.to_js(lock)
}

fn reader_for(tag: u32) -> Option<ReadFn> {
    readers()?.get(&tag).map(|reader| reader.read)
}

/// Writes the resource of `wrappable` with its [`Serializable`], if its type implements it; see
/// `ffi::wrappable_invoke_serialize`.
///
/// # Safety
/// C++ calls it under the isolate lock, with a context entered and its own `HandleScope`
/// innermost until it returns.
pub(crate) unsafe fn serialize_resource(
    serializable: &dyn ErasedSerializable,
    isolate: *mut ffi::Isolate,
    ser: Pin<&mut ffi::ValueSerializer>,
) -> ffi::SerializeOutcome {
    // SAFETY: forwarded from the caller.
    let scope = std::pin::pin!(unsafe { crate::CallbackScope::new(isolate) });
    crate::catch_panic(scope, |lock| {
        let mut serializer = Serializer { ser };
        match serializable.serialize_with_tag(lock, &mut serializer) {
            Ok(()) => ffi::SerializeOutcome::Written,
            Err(err) => {
                lock.throw_exception(&err);
                ffi::SerializeOutcome::Threw
            }
        }
    })
    .unwrap_or(ffi::SerializeOutcome::Threw)
}

/// See `ffi::deserialize_resource`.
///
/// # Safety
/// C++ calls it under the isolate lock, with a context entered and its own `HandleScope`
/// innermost until it returns, which `result` then belongs to.
pub(crate) unsafe fn deserialize_resource(
    isolate: *mut ffi::Isolate,
    tag: u32,
    deser: Pin<&mut ffi::ValueDeserializer>,
    after_read: Pin<&mut ffi::AfterReadSink>,
    result: &mut ffi::MaybeLocal,
) -> ffi::DeserializeOutcome {
    let Some(read) = reader_for(tag) else {
        return ffi::DeserializeOutcome::UnknownTag;
    };
    // SAFETY: forwarded from the caller.
    let scope = std::pin::pin!(unsafe { crate::CallbackScope::new(isolate) });
    crate::catch_panic(scope, |lock| {
        let mut deserializer = Deserializer { deser, after_read };
        match read(lock, tag, &mut deserializer) {
            Ok(value) => {
                // SAFETY: the value belongs to the caller's `HandleScope`, which the caller keeps
                // open while it uses the handle.
                *result = unsafe { v8::Local::into_ffi_maybe(Some(value)) };
                ffi::DeserializeOutcome::Read
            }
            Err(err) => {
                lock.throw_exception(&err);
                ffi::DeserializeOutcome::Threw
            }
        }
    })
    .unwrap_or(ffi::DeserializeOutcome::Threw)
}

/// See `ffi::after_read_callback_run`.
///
/// # Safety
/// C++ calls it under the isolate lock, with a context entered and its own `HandleScope`
/// innermost until it returns.
pub(crate) unsafe fn after_read_callback_run(
    callback: Box<AfterReadCallback>,
    isolate: *mut ffi::Isolate,
) -> bool {
    // SAFETY: forwarded from the caller.
    let scope = std::pin::pin!(unsafe { crate::CallbackScope::new(isolate) });
    crate::catch_panic(scope, |lock| match (callback.0)(lock) {
        Ok(()) => true,
        Err(err) => {
            lock.throw_exception(&err);
            false
        }
    })
    .unwrap_or(false)
}

#[cfg(test)]
#[path = "ser-test.rs"]
mod tests;
