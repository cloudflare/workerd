// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A Rust receiver borrowed mutably is borrowed as any other argument is, so `into_send()` needs it
// to be `Send`.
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
        async fn update(self: &mut Shared);
    }
}

pub fn t(value: &mut Shared) {
    let _ = value.update().into_send(); //~ ERROR cannot be sent between threads safely
}
