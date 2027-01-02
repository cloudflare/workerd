// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A `jsg_cpp::Ref` is in a #[jsg_oneof] union what C++ JSG's jsg::Ref<T> is in a kj::OneOf: an
// interface-like type, named by its C++ class. A union may hold it beside a resource, but not
// beside an object type, or twice.

use jsg::v8;
use jsg_macros::jsg_oneof;
use jsg_macros::jsg_resource;
use kj_rs::KjMaybe;
use kj_rs::KjOwn;

#[jsg_resource]
pub struct Thing;

#[jsg_resource]
impl Thing {}

pub struct Greeter;

// SAFETY: the snippet is only type-checked, so neither function is called.
unsafe impl jsg_cpp::CppResource for Greeter {
    const FULLY_QUALIFIED_NAME: &'static str = "workerd::Greeter";
    fn class_name() -> &'static str {
        "Greeter"
    }
    unsafe fn try_unwrap(
        _isolate: *mut v8::ffi::Isolate,
        _value: v8::ffi::Local,
    ) -> Result<KjMaybe<KjOwn<jsg_cpp::CppRef>>, cxx::KjException> {
        unimplemented!()
    }
    unsafe fn wrap(
        _isolate: *mut v8::ffi::Isolate,
        _cpp_ref: &jsg_cpp::CppRef,
    ) -> v8::ffi::MaybeLocal {
        unimplemented!()
    }
}

type SameGreeter = jsg_cpp::Ref<Greeter>;

#[jsg_oneof]
pub enum ResourceAndCppRef {
    Thing(jsg::Rc<Thing>),
    Greeter(jsg_cpp::Ref<Greeter>),
}

#[jsg_oneof] //~ ERROR E0080: an object type only if
pub enum ObjectAndCppRef<'s> {
    Object(v8::Local<'s, v8::Object>),
    Greeter(jsg_cpp::Ref<Greeter>),
}

#[jsg_oneof] //~ ERROR E0080: may not contain the same type twice
pub enum CppRefTwice {
    First(jsg_cpp::Ref<Greeter>),
    Second(SameGreeter), //~ ERROR E0119
}
