// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Which implementation this cell runs, and the compat flags the suite branches
// on. The implementation is selected by an autogate, which user code cannot
// read, so each cell says which one it is meant to run through its
// USING_TS_IMPL binding.
import { env } from 'cloudflare:workers';

export const usingTsImpl = env.USING_TS_IMPL === true;

const flags = globalThis.Cloudflare.compatibilityFlags;

// Function lengths count the required arguments, and getters are named
// 'get <name>'.
export const specCompliantPropertyAttributes =
  flags['spec_compliant_property_attributes'] === true;

// The constructors' `prototype` is read-only.
export const immutablePrototypes = flags['immutable_api_prototypes'] === true;

// The prototypes have a Symbol.toStringTag.
export const toStringTag = flags['set_tostring_tag'] === true;

// A function bound by AsyncLocalStorage.bind() or snapshot() during a request
// throws when called in another.
export const bindToRequest =
  flags['bind_asynclocalstorage_snapshot_to_request'] === true;
