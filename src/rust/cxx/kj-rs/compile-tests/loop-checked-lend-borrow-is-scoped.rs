// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The borrow that `lend()` passes its closure leaves only in the future the closure returns, which
// checks its event loop, so it cannot be kept and used after the loop has moved to another OS
// thread.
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

pub fn t(stream: &'static LoopChecked<KjOwn<ffi::Stream>>) {
    let mut kept: Option<&ffi::Stream> = None;
    let _ = stream.lend(|stream| {
        let stream: &ffi::Stream = stream.get();
        kept = Some(stream); //~ ERROR E0521
        ffi::write(stream, &[]).into_send()
    });
}
