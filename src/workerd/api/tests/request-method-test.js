// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// How new Request() treats a method name. The config runs this module in two Workers: one without
// upper_case_all_http_methods and one with it. fetch() builds its Request with new Request();
// fetch-test.js checks that it then sends the method.

import { strictEqual } from 'node:assert';

const upperCaseAll =
  globalThis.Cloudflare.compatibilityFlags['upper_case_all_http_methods'];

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

// Any other method kj lists is uppercased only with the flag.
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

// A method kj doesn't list is rejected.
export const unlistedMethod = {
  test() {
    expectRejected('BLOCK');
    expectRejected('block');
  },
};

// A name that isn't a valid method name is rejected. A NUL doesn't end a name.
export const invalidNames = {
  test() {
    expectRejected('BL OCK');
    expectRejected('GET\0??');
    expectRejected('CONNECT\0');
  },
};
