// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Which implementation and flags this cell runs, so that tests can pin each
// side of a deliberate difference exactly. User code cannot read the autogate
// that selects the implementation, so each cell says which one it is meant to
// run through its USING_TS_IMPL binding. LEGACY_FLAGS marks the cell that
// turns off the flags the namespace's shape depends on (see do-modules.capnp).
import { env } from 'cloudflare:workers';

export const usingTsImpl = env.USING_TS_IMPL === true;
export const legacyFlags = env.LEGACY_FLAGS === true;
