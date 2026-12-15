// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The compat flag the suite branches on.

// Function lengths count the required arguments.
export const specCompliantPropertyAttributes =
  globalThis.Cloudflare.compatibilityFlags[
    'spec_compliant_property_attributes'
  ] === true;
