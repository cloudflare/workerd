// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The future that `lend()` returns keeps borrowed what the C++ function may use until its promise
// settles: the `LoopChecked` value, and what the closure captured.
use kj_rs::KjFuture;
use kj_rs::KjOwn;
use kj_rs::LoopChecked;

#[cxx::bridge(namespace = "kj_rs_compile_test")]
mod ffi {
    unsafe extern "C++" {
        include!("kj-rs-compile-test.h");
        type Stream;
        async fn write(stream: &Stream, data: &[u8]) -> usize;
        async fn read(stream: Pin<&mut Stream>, buffer: &mut [u8]) -> usize;
    }

    impl KjOwn<Stream> {}
}

pub fn value(stream: LoopChecked<KjOwn<ffi::Stream>>) {
    let future = stream.lend(|stream| ffi::write(stream.get(), &[]).into_send());
    drop(stream); //~ ERROR E0505
    drop(future);
}

pub fn captured(stream: &LoopChecked<KjOwn<ffi::Stream>>) {
    let data = vec![0u8; 4];
    let future = stream.lend(|stream| ffi::write(stream.get(), &data).into_send());
    drop(data); //~ ERROR E0505
    drop(future);
}
