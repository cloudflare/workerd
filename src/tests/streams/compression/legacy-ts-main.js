// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the TypeScript legacy cell: the legacy tests of the flags
// the TypeScript implementation consults without spec_compliant_streams.
// It does not consult strict_compression_checks, so the other tests of
// legacy-nonstrict.js run against C++ only.

export { legacyInvalidChunkThrowsSynchronously } from 'legacy-nonstrict';
export { legacyAttributesAreOwnProperties } from 'legacy-api-surface';
