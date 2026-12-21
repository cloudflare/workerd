// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
// https://opensource.org/licenses/Apache-2.0

// setTimeout(), clearTimeout(), setInterval(), clearInterval() and
// queueMicrotask() are declared in types/defines/timers.d.ts rather than
// generated from the C++ methods, so these hold whichever implementation the
// runtime installs.

import { expectTypeOf } from 'expect-type';

const id = setTimeout(() => {}, 10);
expectTypeOf(id).toEqualTypeOf<number>();
expectTypeOf(setTimeout(() => {})).toEqualTypeOf<number>();
expectTypeOf(setInterval(() => {}, 10)).toEqualTypeOf<number>();
// The arguments after the delay are the callback's.
setTimeout((a: number, b: string) => {}, 10, 1, 'two');
setInterval((a: number) => {}, 10, 1);
// @ts-expect-error the arguments after the delay are the callback's.
setTimeout((a: number) => {}, 10, 'one');
// @ts-expect-error the callback is required.
setTimeout();
expectTypeOf(clearTimeout(id)).toEqualTypeOf<void>();
expectTypeOf(clearInterval(null)).toEqualTypeOf<void>();
// @ts-expect-error the id is a number.
clearTimeout('1');
expectTypeOf(queueMicrotask(() => {})).toEqualTypeOf<void>();

// The global scope declares them too.
expectTypeOf(globalThis.setTimeout).toEqualTypeOf(setTimeout);
expectTypeOf(globalThis.clearTimeout).toEqualTypeOf(clearTimeout);
expectTypeOf(globalThis.setInterval).toEqualTypeOf(setInterval);
expectTypeOf(globalThis.clearInterval).toEqualTypeOf(clearInterval);
expectTypeOf(globalThis.queueMicrotask).toEqualTypeOf(queueMicrotask);
expectTypeOf(self.setTimeout).toEqualTypeOf(setTimeout);
expectTypeOf<ServiceWorkerGlobalScope['clearTimeout']>().toEqualTypeOf<
  typeof clearTimeout
>();
expectTypeOf<ServiceWorkerGlobalScope['queueMicrotask']>().toEqualTypeOf<
  typeof queueMicrotask
>();
