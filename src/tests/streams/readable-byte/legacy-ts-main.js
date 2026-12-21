// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the fully-unflagged cell under the TypeScript
// implementation: the constructor test alone. The other legacy tests
// assert C++'s side of internal_stream_byob_return_view, which the
// TypeScript implementation does not consult (ledger #48); the nodetach
// cells cover streams_byob_reader_detaches_buffer. See
// readable-byte-ts-legacy.wd-test.

export { legacyByteConstructorThrows } from 'legacy-constructors';
