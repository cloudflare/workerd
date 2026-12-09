// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The promise of a C++ `async` function owns the arguments it took by value, and moves between OS
// threads with its event loop once `into_send()` makes its future `Send`, so `into_send()` needs
// them to be `Send`.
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
        async fn keep(value: Box<Shared>);
    }
}

pub fn t(value: Box<Shared>) {
    let _ = ffi::keep(value).into_send(); //~ ERROR cannot be sent between threads safely
}
