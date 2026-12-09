// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Which implementations and behaviours this cell runs, so tests can pin each
// side of a deliberate difference exactly. User code cannot read the
// autogates that select the implementations, so each cell says which ones it
// is meant to run through its USING_TS_IMPL (the KV binding) and
// USING_TS_STREAMS bindings. LEGACY_FLAGS marks the cell that turns off the
// date-gated flags KV behaviour depends on (see kv-modules.capnp).
import { env } from 'cloudflare:workers';

export const usingTsImpl = env.USING_TS_IMPL === true;
export const usingTsStreams = env.USING_TS_STREAMS === true;
export const legacyFlags = env.LEGACY_FLAGS === true;
