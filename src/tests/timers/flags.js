// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The compat flags the suite branches on.

const flags = globalThis.Cloudflare.compatibilityFlags;

// Function lengths count the required arguments.
export const specCompliantPropertyAttributes =
  flags['spec_compliant_property_attributes'] === true;

// setImmediate() and clearImmediate() are globals.
export const nodeJsCompatV2 = flags['nodejs_compat_v2'] === true;
