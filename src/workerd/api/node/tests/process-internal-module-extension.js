// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import processImpl from 'node-internal:process';

export function getInternalModule(specifier) {
  return processImpl.getInternalModule(specifier);
}
