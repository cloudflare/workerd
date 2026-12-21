// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

function expectType<T>(_value: T) {}

const encoder = new TextEncoder();

// encode() returns a view over a fresh, non-shared ArrayBuffer, so its result is assignable to
// Uint8Array<ArrayBuffer> (and so to BufferSource-style parameters that reject SharedArrayBuffer).
expectType<Uint8Array<ArrayBuffer>>(encoder.encode('hello'));
expectType<Uint8Array<ArrayBuffer>>(encoder.encode());
expectType<ArrayBuffer>(encoder.encode('hello').buffer);

// encodeInto() still accepts any Uint8Array.
declare const shared: Uint8Array<SharedArrayBuffer>;
expectType<TextEncoderEncodeIntoResult>(encoder.encodeInto('hello', shared));

expectType<string>(encoder.encoding);
expectType<typeof TextEncoder>(self.TextEncoder);
