// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

function expectType<T>(_value: T) {}

declare const blob: Blob;
declare const request: Request;
declare const response: Response;
declare const r2Object: R2ObjectBody;

// bytes() resolves with a view over a fresh, non-shared ArrayBuffer, so its result is assignable to
// Uint8Array<ArrayBuffer> (and so to BufferSource-style parameters that reject SharedArrayBuffer).
void (async () => {
  expectType<Uint8Array<ArrayBuffer>>(await blob.bytes());
  expectType<Uint8Array<ArrayBuffer>>(await request.bytes());
  expectType<Uint8Array<ArrayBuffer>>(await response.bytes());
  expectType<Uint8Array<ArrayBuffer>>(await r2Object.bytes());
  expectType<ArrayBuffer>((await blob.bytes()).buffer);
})();

// TextEncoderStream emits views over fresh, non-shared ArrayBuffers.
const encoderStream = new TextEncoderStream();
expectType<ReadableStream<Uint8Array<ArrayBuffer>>>(encoderStream.readable);
expectType<WritableStream<string>>(encoderStream.writable);
