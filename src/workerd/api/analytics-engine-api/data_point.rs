// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The argument of `writeDataPoint()`, converted from JavaScript as C++ JSG converts the
//! `AnalyticsEngine::AnalyticsEngineEvent` struct in `analytics-engine.h`.

use jsg::FromJS;
use jsg::Lock;
use jsg::Nullable;
use jsg::Type;
use jsg::TypeInfo;
use jsg::rtti;
use jsg::v8;

/// A data point as JavaScript describes it, before its limits are checked. Its indexes and blobs
/// are [`Bytes`] as converted, then, from [`DataPoint::read`], the bytes themselves.
pub struct DataPoint<B = Bytes> {
    pub indexes: Option<Vec<Nullable<B>>>,
    pub doubles: Option<Vec<f64>>,
    pub blobs: Option<Vec<Nullable<B>>>,
}

impl<B> Default for DataPoint<B> {
    fn default() -> Self {
        Self {
            indexes: None,
            doubles: None,
            blobs: None,
        }
    }
}

impl DataPoint {
    /// The data point with the bytes of each index and blob as they are now. A buffer's bytes
    /// are the isolate's memory, which only a thread holding the lock may read, so they are read
    /// here rather than where the message is built, which in a Durable Object runs without the
    /// lock once the output gate opens.
    #[must_use]
    pub fn read(self, lock: &Lock<'_>) -> DataPoint<Vec<u8>> {
        let read = |values: Option<Vec<Nullable<Bytes>>>| {
            values.map(|values| {
                values
                    .into_iter()
                    .map(|value| match value {
                        Nullable::Some(bytes) => Nullable::Some(bytes.0.into_vec(lock)),
                        Nullable::Null => Nullable::Null,
                    })
                    .collect()
            })
        };
        DataPoint {
            indexes: read(self.indexes),
            doubles: self.doubles,
            blobs: read(self.blobs),
        }
    }
}

const NAME: &str = "AnalyticsEngineEvent";

// Describes the data point as a C++ JSG_STRUCT does: by the JavaScript names of its fields, in
// declaration order.
impl TypeInfo for DataPoint {
    fn describe(cx: &mut rtti::Context) -> rtti::Type {
        cx.structure::<Self>(NAME, rtti::TypeScript::default(), |cx, _| {
            vec![
                property("indexes", <Option<Vec<Nullable<Bytes>>>>::describe(cx)),
                property("doubles", <Option<Vec<f64>>>::describe(cx)),
                property("blobs", <Option<Vec<Nullable<Bytes>>>>::describe(cx)),
            ]
        })
    }
}

fn property(name: &'static str, ty: rtti::Type) -> rtti::Member {
    rtti::Member::Property {
        name,
        ty,
        readonly: false,
        prototype: false,
        lazy: false,
    }
}

impl Type for DataPoint {
    fn class_name() -> &'static str {
        NAME
    }
}

// Like a C++ JSG_STRUCT: null and undefined are an empty data point, other non-objects are not
// one, and each field is read and converted in declaration order.
impl<'s> FromJS<'s> for DataPoint {
    type ResultType = Self;

    fn type_name() -> String {
        NAME.to_owned()
    }

    fn from_js(lock: &mut Lock<'s>, value: v8::Local<'s, v8::Value>) -> jsg::Result<Self> {
        let type_name = value.type_of(lock);
        Self::try_from_js(lock, value)?.ok_or_else(|| {
            jsg::Error::new_type_error(format!("Expected {NAME} but got {type_name}"))
        })
    }

    fn try_from_js(
        lock: &mut Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> jsg::Result<Option<Self>> {
        if value.is_null_or_undefined() {
            return Ok(Some(Self::default()));
        }
        let Ok(object) = v8::Local::<v8::Object>::try_from(value) else {
            return Ok(None);
        };
        Ok(Some(Self {
            indexes: field::<Option<Vec<Nullable<Bytes>>>>(lock, object, "indexes")?,
            doubles: field::<Option<Vec<f64>>>(lock, object, "doubles")?,
            blobs: field::<Option<Vec<Nullable<Bytes>>>>(lock, object, "blobs")?,
        }))
    }
}

/// Reads field `name` of `object` as a `T`, with C++ JSG's error for a value of the wrong type.
fn field<'s, T: FromJS<'s>>(
    lock: &mut Lock<'s>,
    object: v8::Local<'s, v8::Object>,
    name: &str,
) -> jsg::Result<T::ResultType> {
    let value = object.get(lock, name)?;
    T::try_from_js(lock, value)?.ok_or_else(|| {
        jsg::Error::new_type_error(format!(
            "Incorrect type for the '{name}' field on '{NAME}': the provided value is not of type \
             '{}'.",
            T::type_name()
        ))
    })
}

/// An index or blob, like a C++ `kj::OneOf<kj::Array<kj::byte>, kj::String>`.
///
/// It is the bytes of a buffer source, or of any other value as a string. A string is written as
/// `kj::String` holds it: UTF-8, but with each lone surrogate as its three WTF-8 bytes rather
/// than as U+FFFD. A buffer's bytes are read by [`DataPoint::read`], after every field has
/// converted, as C++ reads the `kj::Array<kj::byte>` when it builds the message, so a write
/// from a later field's getter is in the message. In a Durable Object, C++ builds the message
/// once the output gate opens, and reads the bytes then.
// TODO(soon): In a Durable Object, read a buffer's bytes once the output gate opens, as C++ does,
// rather than when `writeDataPoint()` is called.
pub struct Bytes(jsg::Bytes);

impl std::ops::Deref for Bytes {
    type Target = jsg::Bytes;

    fn deref(&self) -> &jsg::Bytes {
        &self.0
    }
}

impl From<Vec<u8>> for Bytes {
    fn from(bytes: Vec<u8>) -> Self {
        Self(bytes.into())
    }
}

impl Type for Bytes {
    fn class_name() -> &'static str {
        "BufferSource or string"
    }
}

impl TypeInfo for Bytes {
    fn describe(_: &mut rtti::Context) -> rtti::Type {
        rtti::Type::OneOf(vec![
            rtti::Type::Builtin(rtti::Builtin::JsgBufferSource),
            rtti::Type::String,
        ])
    }
}

impl<'s> FromJS<'s> for Bytes {
    type ResultType = Self;

    fn type_name() -> String {
        Self::class_name().to_owned()
    }

    fn from_js(lock: &mut Lock<'s>, value: v8::Local<'s, v8::Value>) -> jsg::Result<Self> {
        if let Some(bytes) = jsg::Bytes::try_from_js(lock, value)? {
            return Ok(Self(bytes));
        }
        let string = value.to_js_string(lock)?;
        let mut bytes = vec![0; string.utf8_length(lock)];
        let written = string.write_utf8(lock, &mut bytes, v8::WriteFlags::None);
        bytes.truncate(written);
        Ok(bytes.into())
    }
}
