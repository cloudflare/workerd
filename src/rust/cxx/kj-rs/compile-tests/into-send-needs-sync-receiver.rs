// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A Rust receiver is borrowed as any other argument is, so `into_send()` needs it to be `Sync`.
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
        async fn count(self: &Counter);
    }
}

pub fn t(counter: &Counter) {
    let _ = counter.count().into_send(); //~ ERROR cannot be shared between threads safely
}
