// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

/// A JavaScript object used as a map from strings to values of type `V`: Web IDL's
/// `record<DOMString, V>`, and C++ JSG's `jsg::Dict<V>`.
///
/// Like C++ JSG's, it keeps the entries in a `Vec`, in order. Its keys are Rust [`String`]s,
/// in which a lone surrogate is U+FFFD; with `K` = [`crate::Wtf8String`], they are as C++ JSG's
/// `kj::String` keys are.
///
/// - From JavaScript, it takes any object other than an array, and reads the object's own
///   enumerable properties that are not symbols, in property order, as `Object.keys()` lists
///   them. Each value is read and converted before the next one is read. A value of the wrong
///   type is a `TypeError` that names its key.
/// - To JavaScript, it is a new plain object with an own data property for each entry, defined
///   in order, so that a later entry with the same key overwrites an earlier one. As in Web IDL,
///   and unlike C++ JSG, which sets the properties, no setter on `Object.prototype` runs and a
///   `__proto__` entry is an own property.
///
/// # Examples
///
/// ```ignore
/// use jsg::Dict;
///
/// #[jsg_method]
/// pub fn set_headers(&self, headers: Dict<String>) {
///     for (name, value) in headers {
///         // ...
///     }
/// }
///
/// #[jsg_method]
/// pub fn get_counts(&self) -> Dict<u32> {
///     Dict::from(vec![("hits".to_owned(), 3)])
/// }
/// ```
#[derive(Debug, Clone, PartialEq, Eq, Hash)]
pub struct Dict<V, K: DictKey = String> {
    /// The entries, in order.
    entries: Vec<(K, V)>,
}

/// The type of a [`Dict`]'s keys: [`String`] or [`crate::Wtf8String`].
///
/// A `Dict`'s tracing visits only its values, so a key type must hold no GC references. The trait
/// is sealed: as C++ JSG requires a string type for a `jsg::Dict`'s keys, only these two are.
pub trait DictKey: Sized + Send + crate::HoldsNoGcReferences + sealed::Sealed {
    /// The key as a JavaScript property name: UTF-8, which V8 decodes as it decodes a C++ JSG
    /// `kj::String`, so a lone surrogate's WTF-8 bytes become three U+FFFD.
    fn name_bytes(&self) -> &[u8];

    /// The bytes the key allocates, for heap snapshots of a `Dict` of plain data; the same as its
    /// `MemoryInfo` reports.
    fn heap_size(&self) -> usize;
}

mod sealed {
    pub trait Sealed {}

    impl Sealed for String {}

    impl Sealed for crate::Wtf8String {}
}

impl DictKey for String {
    fn name_bytes(&self) -> &[u8] {
        self.as_bytes()
    }

    fn heap_size(&self) -> usize {
        self.capacity()
    }
}

impl DictKey for crate::Wtf8String {
    fn name_bytes(&self) -> &[u8] {
        self.as_bytes()
    }

    fn heap_size(&self) -> usize {
        self.capacity()
    }
}

impl<V> Dict<V> {
    /// Returns the value of the first entry with `key`, searching the entries in order.
    pub fn find(&self, key: &str) -> Option<&V> {
        self.entries.iter().find(|(k, _)| k == key).map(|(_, v)| v)
    }

    /// Returns an iterator over the entries' keys and values, in order.
    pub fn iter(&self) -> impl Iterator<Item = (&str, &V)> {
        self.entries.iter().map(|(k, v)| (k.as_str(), v))
    }
}

impl<V> Dict<V, crate::Wtf8String> {
    /// Returns the value of the first entry whose key has the bytes `key`, searching the entries
    /// in order. A key with a lone surrogate holds it as WTF-8; see [`crate::Wtf8String`].
    pub fn find(&self, key: &[u8]) -> Option<&V> {
        self.entries
            .iter()
            .find(|(k, _)| k.as_bytes() == key)
            .map(|(_, v)| v)
    }

    /// Returns an iterator over the entries' keys and values, in order.
    pub fn iter(&self) -> impl Iterator<Item = (&crate::Wtf8String, &V)> {
        self.entries.iter().map(|(k, v)| (k, v))
    }
}

impl<V, K: DictKey> Dict<V, K> {
    /// Returns the number of entries, counting each entry of a duplicate key.
    #[must_use]
    pub fn len(&self) -> usize {
        self.entries.len()
    }

    /// Returns whether there are no entries.
    #[must_use]
    pub fn is_empty(&self) -> bool {
        self.entries.is_empty()
    }

    /// The entries, for heap snapshots, which report the memory they allocate.
    pub(crate) fn entries(&self) -> &Vec<(K, V)> {
        &self.entries
    }
}

impl<V, K: DictKey> Default for Dict<V, K> {
    fn default() -> Self {
        Self {
            entries: Vec::new(),
        }
    }
}

impl<V, K: DictKey> From<Vec<(K, V)>> for Dict<V, K> {
    fn from(entries: Vec<(K, V)>) -> Self {
        Self { entries }
    }
}

impl<V, K: DictKey> FromIterator<(K, V)> for Dict<V, K> {
    fn from_iter<I: IntoIterator<Item = (K, V)>>(iter: I) -> Self {
        Self {
            entries: iter.into_iter().collect(),
        }
    }
}

impl<V, K: DictKey> IntoIterator for Dict<V, K> {
    type Item = (K, V);
    type IntoIter = std::vec::IntoIter<(K, V)>;

    fn into_iter(self) -> Self::IntoIter {
        self.entries.into_iter()
    }
}

#[cfg(test)]
#[path = "dict-test.rs"]
mod tests;
