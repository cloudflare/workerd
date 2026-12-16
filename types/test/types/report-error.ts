// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
// https://opensource.org/licenses/Apache-2.0

// reportError() is the per-isolate bootstrap's, which the manifest cannot
// publish, so types/defines/report-error.d.ts declares it.

import { expectTypeOf } from 'expect-type';

expectTypeOf(reportError(new Error('boom'))).toEqualTypeOf<void>();
reportError('boom');
reportError(undefined);
// @ts-expect-error the error argument is required.
reportError();

// The global scope declares it too.
expectTypeOf(globalThis.reportError).toEqualTypeOf(reportError);
expectTypeOf(self.reportError).toEqualTypeOf(reportError);
expectTypeOf<ServiceWorkerGlobalScope['reportError']>().toEqualTypeOf<
  typeof reportError
>();
