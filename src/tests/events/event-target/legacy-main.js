// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the EventTarget suite's legacy cells.

export { legacyPrimitiveListenerIsNull } from 'legacy-listener-conversion';
export { legacyListenerReceiver } from 'legacy-listener-this';
export { legacySrcElement } from 'legacy-dispatch-attributes';
export {
  legacyFirstExceptionPropagates,
  legacyAbortListenerExceptionPropagates,
} from 'legacy-listener-exceptions';
export { legacyNoToStringTag } from 'legacy-to-string-tag';
