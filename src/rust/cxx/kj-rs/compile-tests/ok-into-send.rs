// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// `into_send()` takes a C++ `async` function's future when the arguments it took by value and its
// result are C++ objects or `Send`, and the Rust values it borrowed, its receiver included, are
// `Sync`, or `Send` if borrowed mutably. The future of one that holds a Rust value that is not
// `Send` can still be awaited as it is.
use std::pin::Pin;
use std::rc::Rc;

use kj_rs::KjFuture;
use kj_rs::KjMaybe;
use kj_rs::KjOwn;

pub struct Shared(Rc<u32>);
pub struct Plain(u32);

#[cxx::bridge(namespace = "kj_rs_compile_test")]
mod ffi {
    struct Settings<'a> {
        value: &'a u32,
    }

    struct Count {
        value: u32,
    }

    extern "Rust" {
        type Shared;
        type Plain;
    }

    unsafe extern "C++" {
        include!("kj-rs-compile-test.h");
        type Object;
        async fn keep(value: Box<Shared>);
        async fn keep_plain(value: Box<Plain>);
        async fn consume(object: KjOwn<Object>);
        async fn consume_maybe(object: KjMaybe<KjOwn<Object>>);
        async fn connect(settings: Settings<'_>);
        async fn read(object: &Object, value: &Plain, values: &[u32]);
        async fn write(object: Pin<&mut Object>, value: &mut Plain, values: &mut [u32]);
        async fn run(self: &Object);
        async fn run_mut(self: Pin<&mut Object>);
        async fn get(self: &Count);
        async fn set(self: &mut Count);
        async fn make_shared() -> Box<Shared>;
        async fn make_plain() -> Box<Plain>;
        async fn make_object() -> KjOwn<Object>;
        async fn make_number() -> u32;
    }
}

fn require_send<T: Send>(_: T) {}

pub async fn local(value: Box<Shared>) -> Result<Box<Shared>, cxx::KjException> {
    ffi::keep(value).await?;
    ffi::make_shared().await
}

pub fn t(
    plain: Box<Plain>,
    object: KjOwn<ffi::Object>,
    maybe: KjMaybe<KjOwn<ffi::Object>>,
    value: &u32,
    borrowed: &ffi::Object,
    mut mutable: Pin<&mut ffi::Object>,
    other: &mut Plain,
    count: &mut ffi::Count,
) {
    require_send(ffi::keep_plain(plain).into_send());
    require_send(ffi::consume(object).into_send());
    require_send(ffi::consume_maybe(maybe).into_send());
    require_send(ffi::connect(ffi::Settings { value }).into_send());
    require_send(ffi::read(borrowed, other, &[]).into_send());
    require_send(ffi::write(mutable.as_mut(), other, &mut []).into_send());
    require_send(borrowed.run().into_send());
    require_send(mutable.run_mut().into_send());
    require_send(count.get().into_send());
    require_send(count.set().into_send());
    require_send(ffi::make_plain().into_send());
    require_send(ffi::make_object().into_send());
    require_send(ffi::make_number().into_send());
}
