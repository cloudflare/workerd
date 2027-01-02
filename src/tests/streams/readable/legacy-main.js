// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the legacy (unflagged) cell.

export {
  legacyConstructorsThrow,
  legacyArgumentsConvertBeforeTheGate,
  legacyNativeStreamsStillWork,
  legacyRuntimeStreamsConstruct,
} from 'legacy-constructors';
export { legacyBodyTextKeepsLeadingBom } from 'legacy-body-bom';
export { legacyAttributesAreOwnProperties } from 'legacy-api-surface';
