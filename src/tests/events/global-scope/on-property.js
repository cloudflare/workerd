// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The global's on<type> properties: the global declares no event handler
// attribute for an arbitrary type, but dispatch reads its on<type> property
// as it reads any target's and calls the function it holds, with the global
// as receiver.

import { deepStrictEqual } from 'node:assert';

export const onPropertyOfTheGlobal = {
  test() {
    const log = [];
    globalThis.onglobalproperty = function (event) {
      log.push([this === globalThis, event.type]);
    };
    try {
      dispatchEvent(new Event('globalproperty'));
    } finally {
      delete globalThis.onglobalproperty;
    }
    dispatchEvent(new Event('globalproperty'));
    deepStrictEqual(log, [[true, 'globalproperty']]);
  },
};
