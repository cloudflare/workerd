// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the fully-unflagged legacy cell.

export {
  legacyConstructorThrows,
  legacyArgumentsConvertBeforeTheGate,
  legacyGlobalsStillExist,
} from 'legacy-ctor-gate';
export { legacyAttributesAreOwnProperties } from 'legacy-api-surface';
