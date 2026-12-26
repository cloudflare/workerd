// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { expectTypeOf } from 'expect-type';

expectTypeOf(ReadableStream.from(['a', 'b'])).toEqualTypeOf<
  ReadableStream<string>
>();
expectTypeOf(ReadableStream.from([Promise.resolve(1)])).toEqualTypeOf<
  ReadableStream<number>
>();

declare const chunks: AsyncIterable<Uint8Array>;
expectTypeOf(ReadableStream.from(chunks)).toEqualTypeOf<
  ReadableStream<Uint8Array>
>();

declare const promised: AsyncIterable<Promise<number>>;
expectTypeOf(ReadableStream.from(promised)).toEqualTypeOf<
  ReadableStream<number>
>();

declare const thenables: Iterable<PromiseLike<number>>;
expectTypeOf(ReadableStream.from(thenables)).toEqualTypeOf<
  ReadableStream<PromiseLike<number>>
>();

// @ts-expect-error A plain object has no iterator.
ReadableStream.from({ value: 1 });
