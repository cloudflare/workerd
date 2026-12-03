// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The key under which a KeyObject keeps its native handle. It's in a module
// of its own so that internal_types, which nearly every node: module loads,
// can recognize KeyObjects without loading node-internal:crypto.
export const kHandle = Symbol('kHandle');
