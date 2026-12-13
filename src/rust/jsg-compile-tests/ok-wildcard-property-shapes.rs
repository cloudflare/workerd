// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A wildcard property method may take a lock, may take the name as a `jsg::Wtf8String`, owned or
// borrowed, and may return an error of any type that converts into `jsg::Error`. Its return type
// may be an alias of `Option<T>` or `Result<Option<T>, E>`.

use jsg_macros::jsg_resource;
use jsg_macros::jsg_wildcard_property;

pub struct LookupError;

impl From<LookupError> for jsg::Error {
    fn from(_: LookupError) -> Self {
        Self::new_type_error("lookup failed")
    }
}

#[jsg_resource]
pub struct WithLock;

#[jsg_resource]
impl WithLock {
    #[jsg_wildcard_property]
    pub fn get(&self, lock: &mut jsg::Lock, name: String) -> Result<Option<String>, LookupError> {
        let _ = lock;
        if name.is_empty() {
            Err(LookupError)
        } else {
            Ok(Some(name))
        }
    }
}

#[jsg_resource]
pub struct Borrowed;

#[jsg_resource]
impl Borrowed {
    #[jsg_wildcard_property]
    pub fn get<'a>(self: &'a Self, name: &str) -> Option<u32> {
        let _ = (self, name);
        None
    }
}

#[jsg_resource]
pub struct Wtf8Name;

#[jsg_resource]
impl Wtf8Name {
    #[jsg_wildcard_property]
    pub fn get(&self, name: jsg::Wtf8String) -> Option<jsg::Wtf8String> {
        Some(name)
    }
}

#[jsg_resource]
pub struct BorrowedWtf8Name;

#[jsg_resource]
impl BorrowedWtf8Name {
    #[jsg_wildcard_property]
    pub fn get(&self, name: &jsg::Wtf8String) -> Option<bool> {
        Some(name.as_bytes().is_empty())
    }
}

pub type Lookup = Option<String>;

#[jsg_resource]
pub struct AliasedOption;

#[jsg_resource]
impl AliasedOption {
    #[jsg_wildcard_property]
    pub fn get(&self, name: String) -> Lookup {
        Some(name)
    }
}

pub type LookupResult<T> = Result<Option<T>, LookupError>;

#[jsg_resource]
pub struct AliasedResult;

#[jsg_resource]
impl AliasedResult {
    #[jsg_wildcard_property]
    pub fn get(&self, name: &str) -> LookupResult<u32> {
        name.parse().map(Some).map_err(|_| LookupError)
    }
}

#[jsg_resource]
pub struct OptionOfAlias;

#[jsg_resource]
impl OptionOfAlias {
    #[jsg_wildcard_property]
    pub fn get(&self, name: String) -> jsg::Result<Lookup> {
        Ok(Some(name))
    }
}
