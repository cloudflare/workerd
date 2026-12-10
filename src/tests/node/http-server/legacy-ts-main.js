// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the legacy (unflagged) node:http server cell under the
// TypeScript implementation: the tests of streams_enable_constructors, which
// the TypeScript implementation consults as C++ does. Its cancel resolves a
// pending read done, so the rejection-tracking misfire never arises. As in
// main.js, the default export routes a test's fetch to its server. See
// http-server-ts-legacy.wd-test.

import { route } from 'harness';

export default {
  fetch(request, env, ctx) {
    return route(request, env, ctx);
  },
};

export {
  legacyFirstBodyWriteHitsConstructorGate,
  legacyUncaughtGateErrorFailsFetch,
  legacyBodilessResponsesWork,
  legacyRequestBodyIsPumped,
} from 'legacy-constructor-gate';
