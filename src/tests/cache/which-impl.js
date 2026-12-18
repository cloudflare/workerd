// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// What each cell says it runs. User code can't read the autogate that
// selects the streams, and the expectations are derived from the flags the
// cell actually has, so a cell whose flags drifted would pass as a copy of
// another. So each cell declares its streams and flag set in bindings:
// TS_STREAMS for the cell on TypeScript streams, LEGACY_FLAGS for the cell
// with the date-gated flags off, OPT_IN_FLAGS for the cell with the dateless
// opt-ins on. api-surface.js checks that each cell runs what it declares.
import { env } from 'cloudflare:workers';

export const tsStreams = env.TS_STREAMS === true;
export const legacyFlags = env.LEGACY_FLAGS === true;
export const optInFlags = env.OPT_IN_FLAGS === true;
