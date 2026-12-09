// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
// https://opensource.org/licenses/Apache-2.0

// atob() and btoa() are declared in types/defines/atob-btoa.d.ts rather than
// generated from the C++ methods, so these hold whichever implementation the
// runtime installs.

import { expectTypeOf } from 'expect-type';

expectTypeOf(btoa('hello')).toEqualTypeOf<string>();
expectTypeOf(atob('aGVsbG8=')).toEqualTypeOf<string>();
// @ts-expect-error the data argument is required.
btoa();
// @ts-expect-error the data argument is required.
atob();
// @ts-expect-error the data argument is a string.
btoa(new Uint8Array(1));

// The global scope declares them too.
expectTypeOf(globalThis.btoa).toEqualTypeOf(btoa);
expectTypeOf(globalThis.atob).toEqualTypeOf(atob);
expectTypeOf(self.btoa).toEqualTypeOf(btoa);
expectTypeOf(self.atob).toEqualTypeOf(atob);
expectTypeOf<ServiceWorkerGlobalScope['btoa']>().toEqualTypeOf<typeof btoa>();
expectTypeOf<ServiceWorkerGlobalScope['atob']>().toEqualTypeOf<typeof atob>();
