// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The promise of a C++ `async` function may use the Rust values it borrowed on whichever OS thread
// runs its event loop, while the caller's thread can still reach them, so `into_send()` needs
// them to be `Sync`.
use std::cell::Cell;

use kj_rs::KjFuture;

pub struct Counter(Cell<u32>);

#[cxx::bridge(namespace = "kj_rs_compile_test")]
mod ffi {
    extern "Rust" {
        type Counter;
    }

    unsafe extern "C++" {
        include!("kj-rs-compile-test.h");
        async fn count(counter: &Counter);
    }
}

pub fn t(counter: &Counter) {
    let _ = ffi::count(counter).into_send(); //~ ERROR cannot be shared between threads safely
}
