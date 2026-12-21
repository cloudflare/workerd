// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// How new Request() treats a method name. The config runs this module in two Workers, one without
// upper_case_all_http_methods and one with it. The OTHER_HTTP_METHODS autogate is off in the
// default variant of the test and on in its @all-autogates variant. fetch() builds its Request
// with new Request(); fetch-test.js checks that it then sends the method.

import { strictEqual } from 'node:assert';
import unsafe from 'workerd:unsafe';

const upperCaseAll =
  globalThis.Cloudflare.compatibilityFlags['upper_case_all_http_methods'];

// A Worker can't read an autogate. The @all-autogates variant enables every gate, so the test
// gate stands in for OTHER_HTTP_METHODS.
const gateEnabled = unsafe.isTestAutogateEnabled();

const rejected = Symbol('rejected');

// The method new Request() makes of `name`, or `rejected`.
function methodOf(name) {
  try {
    return new Request('http://example.org', { method: name }).method;
  } catch (error) {
    strictEqual(error.name, 'TypeError');
    strictEqual(error.message, `Invalid HTTP method string: ${name}`);
    return rejected;
  }
}

// Checks that new Request() makes `expected` of `name`.
function expectMethod(name, expected) {
  const result = methodOf(name);
  strictEqual(
    result,
    expected,
    `${JSON.stringify(name)}: ${String(result)}, expected ${String(expected)}`
  );
}

// Checks that new Request() rejects `name`.
function expectRejected(name) {
  expectMethod(name, rejected);
}

// The Fetch spec forbids CONNECT, in any letter case.
export const connectIsRejected = {
  test() {
    expectRejected('CONNECT');
    expectRejected('connect');
  },
};

// The spec uppercases these six, in any letter case.
export const specMethodsAreUppercased = {
  test() {
    expectMethod('POST', 'POST');
    expectMethod('post', 'POST');
    expectMethod('get', 'GET');
    expectMethod('head', 'HEAD');
    expectMethod('put', 'PUT');
    expectMethod('delete', 'DELETE');
    expectMethod('options', 'OPTIONS');
  },
};

// Any other method kj lists is uppercased only with the flag. Without the flag, another spelling
// of it is rejected, with or without the gate.
export const listedMethod = {
  test() {
    expectMethod('PATCH', 'PATCH');
    if (upperCaseAll) {
      expectMethod('patch', 'PATCH');
    } else {
      expectRejected('patch');
    }
  },
};

// A method kj doesn't list is accepted only with the gate, and only without lowercase letters:
// written that way, or uppercased by the flag.
export const unlistedMethod = {
  test() {
    if (gateEnabled) {
      expectMethod('BLOCK', 'BLOCK');
      if (upperCaseAll) {
        expectMethod('block', 'BLOCK');
        expectMethod('Block', 'BLOCK');
      } else {
        expectRejected('block');
        expectRejected('Block');
      }
    } else {
      expectRejected('BLOCK');
      expectRejected('block');
    }
  },
};

// kj::HttpMethod holds a name of up to 32 characters.
export const nameLength = {
  test() {
    const longest = 'X'.repeat(32);
    if (gateEnabled) {
      expectMethod(longest, longest);
    } else {
      expectRejected(longest);
    }
    expectRejected('X'.repeat(33));
  },
};

// The spec forbids TRACE and TRACK too, but they aren't refused: TRACE is treated as any other
// method kj lists, and TRACK as any other it doesn't.
export const traceAndTrack = {
  test() {
    expectMethod('TRACE', 'TRACE');
    if (upperCaseAll) {
      expectMethod('trace', 'TRACE');
    } else {
      expectRejected('trace');
    }

    if (gateEnabled) {
      expectMethod('TRACK', 'TRACK');
      if (upperCaseAll) {
        expectMethod('track', 'TRACK');
      } else {
        expectRejected('track');
      }
    } else {
      expectRejected('TRACK');
      expectRejected('track');
    }
  },
};

// A name that isn't a valid method name is rejected. A NUL doesn't end a name.
export const invalidNames = {
  test() {
    expectRejected('BL OCK');
    expectRejected('GET\0??');
    expectRejected('CONNECT\0');
    expectRejected('BLOCK\r\nX: 1');
  },
};
