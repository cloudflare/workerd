// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Which server dispatch this cell runs, and the compat flags the suite
// branches on. A dispatch implementation would be selected by an autogate,
// which user code cannot read, so each cell says which one it means to run
// through its DISPATCH_IMPL binding. Nothing in the suite branches on it: every
// implementation must pass the same expectations.
import { env } from 'cloudflare:workers';

export const dispatchImpl = env.DISPATCH_IMPL;

const flags = globalThis.Cloudflare.compatibilityFlags;

// A Durable Object class that does not extend DurableObject accepts RPC.
export const jsRpcFlag = flags['js_rpc'] === true;

// Each JSG prototype has a Symbol.toStringTag, the C++ class's name, which
// the serializer's errors use as the type's name.
export const hasToStringTag = flags['set_tostring_tag'] === true;

// Service bindings have getRpcMethodForTestOnly(), which sends any string
// as the first name of the path, including an array index such as '0'.
export const hasTestOnlyLookup = flags['experimental'] === true;
