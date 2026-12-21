// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
// https://opensource.org/licenses/Apache-2.0

// The per-isolate bootstrap installs `crypto`, `caches`, `scheduler` and
// `performance` (src/per_isolate/main.ts) and `Cloudflare` and, under
// global_navigator, `navigator` (src/per_isolate/main-post.ts), and the global
// scope's TypeScript override declares them, so no C++ property generates
// them. Their classes still come from RTTI.

import { expectTypeOf } from 'expect-type';

expectTypeOf(crypto).toEqualTypeOf<Crypto>();
expectTypeOf(caches).toEqualTypeOf<CacheStorage>();
expectTypeOf(scheduler).toEqualTypeOf<Scheduler>();
expectTypeOf(performance).toEqualTypeOf<Performance>();
expectTypeOf(Cloudflare).toEqualTypeOf<Cloudflare>();
expectTypeOf(navigator).toEqualTypeOf<Navigator>();

// The global scope declares them too.
expectTypeOf(self.crypto).toEqualTypeOf<Crypto>();
expectTypeOf(self.caches).toEqualTypeOf<CacheStorage>();
expectTypeOf(self.scheduler).toEqualTypeOf<Scheduler>();
expectTypeOf(self.performance).toEqualTypeOf<Performance>();
expectTypeOf(self.Cloudflare).toEqualTypeOf<Cloudflare>();
expectTypeOf(self.navigator).toEqualTypeOf<Navigator>();

// The classes keep their members.
expectTypeOf(crypto.subtle).toEqualTypeOf<SubtleCrypto>();
expectTypeOf(caches.default).toEqualTypeOf<Cache>();
expectTypeOf(scheduler.wait(10)).toEqualTypeOf<Promise<void>>();
expectTypeOf(
  scheduler.wait(10, { signal: AbortSignal.timeout(5) })
).toEqualTypeOf<Promise<void>>();
expectTypeOf(performance.now()).toEqualTypeOf<number>();
expectTypeOf(performance.timeOrigin).toEqualTypeOf<number>();
expectTypeOf(navigator.userAgent).toEqualTypeOf<string>();
expectTypeOf(navigator.sendBeacon('https://example.com')).toEqualTypeOf<boolean>();
expectTypeOf(Cloudflare.compatibilityFlags).toEqualTypeOf<
  Record<string, boolean>
>();
