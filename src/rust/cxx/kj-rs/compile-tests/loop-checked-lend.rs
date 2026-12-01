// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A `Send` future lends a `LoopChecked` value, and a buffer of its caller's, to a C++ `async`
// function, and awaits it.
use cxx::KjException;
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

pub struct Stream(LoopChecked<KjOwn<ffi::Stream>>);

impl Stream {
    pub async fn write(&mut self, data: &[u8]) -> Result<usize, KjException> {
        self.0
            .lend(|stream| ffi::write(stream.get(), data).into_send())?
            .await
    }

    pub async fn read(&mut self, buffer: &mut [u8]) -> Result<usize, KjException> {
        self.0
            .lend_mut(|stream| ffi::read(stream.get().as_mut(), buffer).into_send())?
            .await
    }
}

fn assert_send<T: Send>(value: T) -> T {
    value
}

pub async fn t(mut stream: Stream) -> Result<usize, KjException> {
    let mut buffer = [0u8; 16];
    let read = assert_send(stream.read(&mut buffer)).await?;
    assert_send(stream.write(&buffer[..read])).await
}
