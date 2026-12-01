// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The promise of a C++ `async` function may use the Rust values it borrowed mutably on whichever OS
// thread runs its event loop, so `into_send()` needs them to be `Send`.
use std::rc::Rc;

use kj_rs::KjFuture;

pub struct Shared(Rc<u32>);

#[cxx::bridge(namespace = "kj_rs_compile_test")]
mod ffi {
    extern "Rust" {
        type Shared;
    }

    unsafe extern "C++" {
        include!("kj-rs-compile-test.h");
        async fn update(value: &mut Shared);
    }
}

pub fn t(value: &mut Shared) {
    let _ = ffi::update(value).into_send(); //~ ERROR cannot be sent between threads safely
}
