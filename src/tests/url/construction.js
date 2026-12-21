// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Constructing URL and URLSearchParams: parse failures and their messages,
// base handling, argument counts, `new`, and subclassing.

import { throws, strictEqual, deepStrictEqual, ok } from 'node:assert';
import { urlStandard } from 'which-impl';

function invalid(message) {
  return { name: 'TypeError', message };
}

export const parseFailures = {
  test() {
    throws(() => new URL('nope'), invalid('Invalid URL string.'));
    // Each backend keeps its messages; the legacy one tells a bad base
    // from a bad relative URL.
    throws(
      () => new URL('/x', 'nope'),
      invalid(urlStandard ? 'Invalid URL string.' : 'Invalid base URL string.')
    );
    if (urlStandard) {
      throws(
        () => new URL('http://[', 'http://a/'),
        invalid('Invalid URL string.')
      );
      // With nodejs_compat, as every cell has, the standard backend's errors
      // also carry what Node.js puts on them.
      throws(() => new URL('nope'), {
        code: 'ERR_INVALID_URL',
        input: 'nope',
      });
      throws(() => new URL('/x', 'nope'), {
        code: 'ERR_INVALID_URL',
        input: '/x',
        base: 'nope',
      });
      // Own enumerable data properties, as on Node.js's errors.
      throws(
        () => new URL('nope'),
        (err) => {
          deepStrictEqual(Object.keys(err), ['code', 'input']);
          return true;
        }
      );
    } else {
      // kj::Url resolves it as a relative reference.
      strictEqual(new URL('http://[', 'http://a/').href, 'http://[');
    }
  },
};

export const baseHandling = {
  test() {
    strictEqual(new URL('http://a/', undefined).href, 'http://a/');
    strictEqual(new URL('/x', new URL('http://b/y')).href, 'http://b/x');
    strictEqual(new URL('/x', 'http://b/y', 'ignored').href, 'http://b/x');
    // null is the string "null".
    throws(
      () => new URL('/x', null),
      invalid(urlStandard ? 'Invalid URL string.' : 'Invalid base URL string.')
    );
    strictEqual(new URL(null, 'http://a/').href, 'http://a/null');
    strictEqual(new URL(undefined, 'http://a/').href, 'http://a/undefined');
    throws(() => new URL(undefined), invalid('Invalid URL string.'));
  },
};

export const urlRequiresAnArgument = {
  test() {
    throws(() => new URL(), { name: 'TypeError' });
  },
};

export const searchParamsArgumentIsOptional = {
  test() {
    strictEqual(new URLSearchParams().toString(), '');
    strictEqual(new URLSearchParams(undefined).toString(), '');
    strictEqual(new URLSearchParams(null).toString(), 'null=');
  },
};

export const constructorsRequireNew = {
  test() {
    // The language's class-constructor TypeError.
    for (const ctor of [URL, URLSearchParams]) {
      throws(() => ctor('http://a/'), { name: 'TypeError' });
    }
  },
};

export const subclassing = {
  test() {
    class SubUrl extends URL {
      extra() {
        return this.pathname;
      }
    }
    const url = new SubUrl('http://a/p');
    ok(url instanceof URL);
    strictEqual(url.extra(), '/p');
    strictEqual(Object.getPrototypeOf(url), SubUrl.prototype);

    class SubParams extends URLSearchParams {
      count() {
        return this.size;
      }
    }
    const params = new SubParams('a=1&b=2');
    ok(params instanceof URLSearchParams);
    strictEqual(params.count(), 2);
    strictEqual(params.toString(), 'a=1&b=2');
  },
};

// A stack overflow at any point in URL.parse() or the searchParams getter
// leaves nothing behind for the next construction to pick up. Unwinding from
// the deepest frame retries both with a little more stack each time, so the
// overflow lands at each call in turn; each frame then constructs directly.
// Frames above the first with stack enough for everything skip the work.
export const stackOverflowLeavesNoHandoff = {
  test() {
    const wrong = [];
    function attempt() {
      let completed = true;
      try {
        void new URL('http://first/?first=1').searchParams;
      } catch {
        completed = false;
      }
      try {
        const params = new URLSearchParams('a=b').toString();
        if (params !== 'a=b') wrong[wrong.length] = params;
      } catch {
        completed = false;
      }
      try {
        URL.parse('http://first/');
      } catch {
        completed = false;
      }
      try {
        const href = new URL('http://second/').href;
        if (href !== 'http://second/') wrong[wrong.length] = href;
      } catch {
        completed = false;
      }
      return completed;
    }
    function exhaust() {
      try {
        if (exhaust()) return true;
      } catch {
        // The stack ran out below this frame.
      }
      return attempt();
    }
    // Optimized code has different frame sizes; the overflow has to land in
    // the code that runs once the functions are hot.
    for (let i = 0; i < 2000; i++) attempt();
    exhaust();
    deepStrictEqual(wrong, []);
  },
};

// Whatever the backend.
export const statics = {
  test() {
    strictEqual(URL.canParse('http://a'), true);
    strictEqual(URL.canParse('x'), false);
    strictEqual(URL.canParse('/x', 'http://a'), true);
    strictEqual(URL.canParse('/x', undefined), false);
    strictEqual(URL.canParse(undefined, 'http://a/'), true);
    // The backend's parser: the legacy one keeps 'http://a' as it is.
    const href = new URL('http://a').href;
    strictEqual(URL.parse('http://a').href, href);
    strictEqual(URL.parse('x'), null);
    strictEqual(URL.parse('http://a', undefined).href, href);
    ok(URL.parse('http://a') instanceof URL);
    throws(() => URL.canParse(), { name: 'TypeError' });
  },
};

export const objectUrlsAreUnsupported = {
  test() {
    throws(() => URL.createObjectURL(new Blob(['x'])), {
      name: 'Error',
      message: 'URL.createObjectURL() is not implemented',
    });
    // The argument is converted first.
    throws(() => URL.createObjectURL('x'), { name: 'TypeError' });
    throws(() => URL.revokeObjectURL('blob:x'), {
      name: 'Error',
      message: 'URL.revokeObjectURL() is not implemented',
    });
  },
};
