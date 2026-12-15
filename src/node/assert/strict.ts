// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

export * from 'node-internal:internal_assert';
// These shadow the module-level equal, notEqual, deepEqual and notDeepEqual
// from the star export, which are loose under node_assert_loose_equality.
export {
  strictEqual as equal,
  notStrictEqual as notEqual,
  deepStrictEqual as deepEqual,
  notDeepStrictEqual as notDeepEqual,
} from 'node-internal:internal_assert';
import { strict } from 'node-internal:internal_assert';
export default strict;
