// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The compat flags the suite branches on.

const flags = globalThis.Cloudflare.compatibilityFlags;

// Errors thrown over RPC are serialized rather than tunneled through their
// description.
export const enhancedErrorSerialization =
  flags['enhanced_error_serialization'] === true;
