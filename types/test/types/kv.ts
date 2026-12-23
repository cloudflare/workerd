// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { expectTypeOf } from 'expect-type';

declare const kv: KVNamespace;
declare const keys: string[];

// A key that does not exist maps to null, not to an entry holding a null value.
type Bulk<Value> = Promise<
  Map<string, KVNamespaceGetWithMetadataResult<Value, unknown> | null>
>;

expectTypeOf(kv.getWithMetadata(keys)).toEqualTypeOf<Bulk<string>>();
expectTypeOf(kv.getWithMetadata(keys, 'text')).toEqualTypeOf<Bulk<string>>();
expectTypeOf(kv.getWithMetadata(keys, 'json')).toEqualTypeOf<Bulk<unknown>>();
expectTypeOf(kv.getWithMetadata(keys, { type: 'text' })).toEqualTypeOf<
  Bulk<string>
>();
expectTypeOf(kv.getWithMetadata(keys, { type: 'json' })).toEqualTypeOf<
  Bulk<unknown>
>();
