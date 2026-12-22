// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { expectTypeOf } from 'expect-type';

declare const kv: KVNamespace;
declare const keys: string[];

type Bulk<Value> = Promise<Map<string, Value | null>>;
type Entry<Value> = KVNamespaceGetWithMetadataResult<Value, unknown>;

expectTypeOf(kv.get(keys)).toEqualTypeOf<Bulk<string>>();
expectTypeOf(kv.get(keys, 'json')).toEqualTypeOf<Bulk<unknown>>();

// A key that does not exist maps to null, not to an entry holding a null value.
expectTypeOf(kv.getWithMetadata(keys)).toEqualTypeOf<Bulk<Entry<string>>>();
expectTypeOf(kv.getWithMetadata(keys, 'text')).toEqualTypeOf<
  Bulk<Entry<string>>
>();
expectTypeOf(kv.getWithMetadata(keys, 'json')).toEqualTypeOf<
  Bulk<Entry<unknown>>
>();
expectTypeOf(kv.getWithMetadata(keys, { type: 'text' })).toEqualTypeOf<
  Bulk<Entry<string>>
>();
expectTypeOf(kv.getWithMetadata(keys, { type: 'json' })).toEqualTypeOf<
  Bulk<Entry<unknown>>
>();
