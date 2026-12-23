// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// Adapted from Node.js. Copyright Joyent, Inc. and other Node contributors.
//
// Permission is hereby granted, free of charge, to any person obtaining a
// copy of this software and associated documentation files (the
// "Software"), to deal in the Software without restriction, including
// without limitation the rights to use, copy, modify, merge, publish,
// distribute, sublicense, and/or sell copies of the Software, and to permit
// persons to whom the Software is furnished to do so, subject to the
// following conditions:
//
// The above copyright notice and this permission notice shall be included
// in all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
// OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
// MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN
// NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
// DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
// OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
// USE OR OTHER DEALINGS IN THE SOFTWARE.

import {
  strictEqual,
  throws,
  ok as assert,
  match,
  deepStrictEqual,
} from 'node:assert';
import url, {
  domainToASCII,
  domainToUnicode,
  URL as URLImpl,
  URLPattern as URLPatternImpl,
  URLSearchParams as URLSearchParamsImpl,
  fileURLToPath,
  fileURLToPathBuffer,
  pathToFileURL,
} from 'node:url';
import { Buffer } from 'node:buffer';

// Tests are taken from:
// https://github.com/nodejs/node/blob/321a14b36d6b3304aedfd183e12ddba35dc704bd/test/parallel/test-url-domain-ascii-unicode.js
export const testDomainAsciiUnicode = {
  test() {
    const domainWithASCII = [
      ['ıíd', 'xn--d-iga7r'],
      ['يٴ', 'xn--mhb8f'],
      ['www.ϧƽəʐ.com', 'www.xn--cja62apfr6c.com'],
      ['новини.com', 'xn--b1amarcd.com'],
      ['名がドメイン.com', 'xn--v8jxj3d1dzdz08w.com'],
      ['افغانستا.icom.museum', 'xn--mgbaal8b0b9b2b.icom.museum'],
      ['الجزائر.icom.fake', 'xn--lgbbat1ad8j.icom.fake'],
      ['भारत.org', 'xn--h2brj9c.org'],
      ['aaa', 'aaa'],
    ];

    for (const [domain, ascii] of domainWithASCII) {
      strictEqual(domainToASCII(domain), ascii);
      strictEqual(domainToUnicode(ascii), domain);
    }
  },
};

// Tests are taken from:
// https://github.com/nodejs/node/blob/321a14b36d6b3304aedfd183e12ddba35dc704bd/test/parallel/test-whatwg-url-custom-domainto.js
export const whatwgURLCustomDomainTo = {
  test() {
    {
      const expectedError = { code: 'ERR_MISSING_ARGS', name: 'TypeError' };
      throws(() => domainToASCII(), expectedError);
      throws(() => domainToUnicode(), expectedError);
      strictEqual(domainToASCII(undefined), 'undefined');
      strictEqual(domainToUnicode(undefined), 'undefined');
    }
  },
};

// Regression test for the Rust JSG `unwrap_string` boundary:
// `domainToASCII`/`domainToUnicode` route through Rust and used to abort
// (SIGABRT) on lone surrogates or throwing coercions.
export const domainToAsciiCoercionSafety = {
  test() {
    // Lone/unpaired surrogates must not crash; output is lossy, not contractual.
    for (const domain of [
      '\uD800',
      'a\uD800b',
      '\uDC00',
      'xn--\uD800.example',
      '\uD800'.repeat(1000),
    ]) {
      strictEqual(typeof domainToASCII(domain), 'string');
      strictEqual(typeof domainToUnicode(domain), 'string');
    }

    // Values that throw during string coercion must surface as a catchable
    // error, never a crash.
    for (const hostile of [
      Symbol('s'),
      {
        toString() {
          throw new TypeError('boom');
        },
      },
      {
        [Symbol.toPrimitive]() {
          throw new RangeError('nope');
        },
      },
    ]) {
      throws(() => domainToASCII(hostile));
      throws(() => domainToUnicode(hostile));
    }
  },
};

export const urlAndSearchParams = {
  test() {
    assert(URLImpl, 'URL should be exported from node:url');
    assert(
      URLSearchParamsImpl,
      'URLSearchParams should be exported by node:url'
    );
    strictEqual(URLPatternImpl, globalThis.URLPattern);
    strictEqual(url.URLPattern, globalThis.URLPattern);
  },
};

export const getBuiltinModule = {
  async test() {
    const bim = process.getBuiltinModule('node:url');
    const url = await import('node:url');
    strictEqual(bim, url.default);
  },
};

// Ref: https://github.com/nodejs/node/blob/e92446536ed4e268c9eef6ae6f911e384c98eecf/test/parallel/test-url-fileurltopath.js
export const testFileURLToPath = {
  async test() {
    // invalid arguments
    for (const arg of [null, undefined, 1, {}, true]) {
      throws(() => fileURLToPath(arg), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
    }

    // input must be a file URL
    throws(() => fileURLToPath('https://a/b/c'), {
      name: 'TypeError',
      code: 'ERR_INVALID_URL_SCHEME',
    });

    {
      // fileURLToPath with host
      const withHost = new URL('file://host/a');

      throws(() => fileURLToPath(withHost), {
        name: 'TypeError',
        code: 'ERR_INVALID_FILE_URL_HOST',
      });
    }

    throws(() => fileURLToPath('file:///x', { windows: true }), {
      name: 'TypeError',
      code: 'ERR_INVALID_FILE_URL_PATH',
    });
    throws(() => fileURLToPath('https://a/b/c'), TypeError);

    const windowsTestCases = [
      // Lowercase ascii alpha
      { path: 'C:\\foo', fileURL: 'file:///C:/foo' },
      // Uppercase ascii alpha
      { path: 'C:\\FOO', fileURL: 'file:///C:/FOO' },
      // dir
      { path: 'C:\\dir\\foo', fileURL: 'file:///C:/dir/foo' },
      // trailing separator
      { path: 'C:\\dir\\', fileURL: 'file:///C:/dir/' },
      // dot
      { path: 'C:\\foo.mjs', fileURL: 'file:///C:/foo.mjs' },
      // space
      { path: 'C:\\foo bar', fileURL: 'file:///C:/foo%20bar' },
      // question mark
      { path: 'C:\\foo?bar', fileURL: 'file:///C:/foo%3Fbar' },
      // number sign
      { path: 'C:\\foo#bar', fileURL: 'file:///C:/foo%23bar' },
      // ampersand
      { path: 'C:\\foo&bar', fileURL: 'file:///C:/foo&bar' },
      // equals
      { path: 'C:\\foo=bar', fileURL: 'file:///C:/foo=bar' },
      // colon
      { path: 'C:\\foo:bar', fileURL: 'file:///C:/foo:bar' },
      // semicolon
      { path: 'C:\\foo;bar', fileURL: 'file:///C:/foo;bar' },
      // percent
      { path: 'C:\\foo%bar', fileURL: 'file:///C:/foo%25bar' },
      // backslash
      { path: 'C:\\foo\\bar', fileURL: 'file:///C:/foo/bar' },
      // backspace
      { path: 'C:\\foo\bbar', fileURL: 'file:///C:/foo%08bar' },
      // tab
      { path: 'C:\\foo\tbar', fileURL: 'file:///C:/foo%09bar' },
      // newline
      { path: 'C:\\foo\nbar', fileURL: 'file:///C:/foo%0Abar' },
      // carriage return
      { path: 'C:\\foo\rbar', fileURL: 'file:///C:/foo%0Dbar' },
      // latin1
      { path: 'C:\\fóóbàr', fileURL: 'file:///C:/f%C3%B3%C3%B3b%C3%A0r' },
      // Euro sign (BMP code point)
      { path: 'C:\\€', fileURL: 'file:///C:/%E2%82%AC' },
      // Rocket emoji (non-BMP code point)
      { path: 'C:\\🚀', fileURL: 'file:///C:/%F0%9F%9A%80' },
      // UNC path (see https://docs.microsoft.com/en-us/archive/blogs/ie/file-uris-in-windows)
      {
        path: '\\\\nas\\My Docs\\File.doc',
        fileURL: 'file://nas/My%20Docs/File.doc',
      },
    ];

    const posixTestCases = [
      // Lowercase ascii alpha
      { path: '/foo', fileURL: 'file:///foo' },
      // Uppercase ascii alpha
      { path: '/FOO', fileURL: 'file:///FOO' },
      // dir
      { path: '/dir/foo', fileURL: 'file:///dir/foo' },
      // trailing separator
      { path: '/dir/', fileURL: 'file:///dir/' },
      // dot
      { path: '/foo.mjs', fileURL: 'file:///foo.mjs' },
      // space
      { path: '/foo bar', fileURL: 'file:///foo%20bar' },
      // question mark
      { path: '/foo?bar', fileURL: 'file:///foo%3Fbar' },
      // number sign
      { path: '/foo#bar', fileURL: 'file:///foo%23bar' },
      // ampersand
      { path: '/foo&bar', fileURL: 'file:///foo&bar' },
      // equals
      { path: '/foo=bar', fileURL: 'file:///foo=bar' },
      // colon
      { path: '/foo:bar', fileURL: 'file:///foo:bar' },
      // semicolon
      { path: '/foo;bar', fileURL: 'file:///foo;bar' },
      // percent
      { path: '/foo%bar', fileURL: 'file:///foo%25bar' },
      // backslash
      { path: '/foo\\bar', fileURL: 'file:///foo%5Cbar' },
      // backspace
      { path: '/foo\bbar', fileURL: 'file:///foo%08bar' },
      // tab
      { path: '/foo\tbar', fileURL: 'file:///foo%09bar' },
      // newline
      { path: '/foo\nbar', fileURL: 'file:///foo%0Abar' },
      // carriage return
      { path: '/foo\rbar', fileURL: 'file:///foo%0Dbar' },
      // latin1
      { path: '/fóóbàr', fileURL: 'file:///f%C3%B3%C3%B3b%C3%A0r' },
      // Euro sign (BMP code point)
      { path: '/€', fileURL: 'file:///%E2%82%AC' },
      // Rocket emoji (non-BMP code point)
      { path: '/🚀', fileURL: 'file:///%F0%9F%9A%80' },
    ];

    // fileURLToPath with windows path
    for (const { path, fileURL } of windowsTestCases) {
      const fromString = fileURLToPath(fileURL, { windows: true });
      strictEqual(fromString, path);
      const fromURL = fileURLToPath(new URL(fileURL), { windows: true });
      strictEqual(fromURL, path);
    }

    // fileURLToPath with posix path
    for (const { path, fileURL } of posixTestCases) {
      const fromString = fileURLToPath(fileURL, { windows: false });
      strictEqual(fromString, path);
      const fromURL = fileURLToPath(new URL(fileURL), { windows: false });
      strictEqual(fromURL, path);
    }

    {
      // options is null
      const whenNullActual = fileURLToPath(
        new URL(posixTestCases[0].fileURL),
        null
      );
      strictEqual(whenNullActual, posixTestCases[0].path);

      // default test cases
      for (const { path, fileURL } of posixTestCases) {
        const fromString = fileURLToPath(fileURL);
        strictEqual(fromString, path);
        const fromURL = fileURLToPath(new URL(fileURL));
        strictEqual(fromURL, path);
      }
    }
  },
};

// Ref: https://github.com/nodejs/node/blob/e92446536ed4e268c9eef6ae6f911e384c98eecf/test/parallel/test-url-pathtofileurl.js
export const testPathToFileURL = {
  async test() {
    {
      const fileURL = pathToFileURL('test/').href;
      assert(fileURL.startsWith('file:///'));
      assert(fileURL.endsWith('/'));
    }

    {
      const fileURL = pathToFileURL('test\\', { windows: false }).href;
      assert(fileURL.startsWith('file:///'));
      match(fileURL, /%5C$/);
    }

    {
      const fileURL = pathToFileURL('test\\', { windows: true }).href;
      assert(fileURL.startsWith('file:///'));
      match(fileURL, /\/$/);
    }

    {
      const fileURL = pathToFileURL('test/%').href;
      assert(fileURL.includes('%25'));
    }

    {
      // UNC path: \\server\share\resource
      // Missing server:
      throws(() => pathToFileURL('\\\\\\no-server', { windows: true }), {
        code: 'ERR_INVALID_ARG_VALUE',
      });

      // Missing share or resource:
      throws(() => pathToFileURL('\\\\host', { windows: true }), {
        code: 'ERR_INVALID_ARG_VALUE',
      });

      // Regression test for direct String.prototype.startsWith call
      throws(
        () =>
          pathToFileURL(
            ['\\\\', { [Symbol.toPrimitive]: () => 'blep\\blop' }],
            { windows: true }
          ),
        {
          code: 'ERR_INVALID_ARG_TYPE',
        }
      );
      throws(() => pathToFileURL(['\\\\', 'blep\\blop'], { windows: true }), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
      throws(
        () =>
          pathToFileURL(
            {
              [Symbol.toPrimitive]: () => '\\\\blep\\blop',
            },
            { windows: true }
          ),
        {
          code: 'ERR_INVALID_ARG_TYPE',
        }
      );

      // A UNC server name that isn't a valid host:
      for (const host of ['a b', 'xn--i\u00f1valid', 'a%20b', 'a:1', 'a@b']) {
        throws(() => pathToFileURL(`\\\\${host}\\s\\x`, { windows: true }), {
          name: 'TypeError',
          code: 'ERR_INVALID_URL',
          input: '\\s\\x',
          base: host,
        });
      }
      strictEqual(
        pathToFileURL('\\\\localhost\\s\\x', { windows: true }).href,
        'file:///s/x'
      );
      // As in Node, a server name starting with '/', '?' or '#' is an empty
      // host.
      strictEqual(
        pathToFileURL('\\\\#x\\s\\y', { windows: true }).href,
        'file:///s/y'
      );
      strictEqual(
        pathToFileURL('\\\\[::1]\\s\\x', { windows: true }).href,
        'file://[::1]/s/x'
      );

      // UNC paths on Posix are considered a single path that has backslashes:
      const fileURL = pathToFileURL('\\\\nas\\share\\path.txt').href;
      match(fileURL, /file:\/\/.+%5C%5Cnas%5Cshare%5Cpath\.txt$/);
    }

    const windowsTestCases = [
      // Lowercase ascii alpha
      { path: 'C:\\foo', expected: 'file:///C:/foo' },
      // Uppercase ascii alpha
      { path: 'C:\\FOO', expected: 'file:///C:/FOO' },
      // dir
      { path: 'C:\\dir\\foo', expected: 'file:///C:/dir/foo' },
      // trailing separator
      { path: 'C:\\dir\\', expected: 'file:///C:/dir/' },
      // dot
      { path: 'C:\\foo.mjs', expected: 'file:///C:/foo.mjs' },
      // space
      { path: 'C:\\foo bar', expected: 'file:///C:/foo%20bar' },
      // question mark
      { path: 'C:\\foo?bar', expected: 'file:///C:/foo%3Fbar' },
      // number sign
      { path: 'C:\\foo#bar', expected: 'file:///C:/foo%23bar' },
      // ampersand
      { path: 'C:\\foo&bar', expected: 'file:///C:/foo&bar' },
      // equals
      { path: 'C:\\foo=bar', expected: 'file:///C:/foo=bar' },
      // colon
      { path: 'C:\\foo:bar', expected: 'file:///C:/foo:bar' },
      // semicolon
      { path: 'C:\\foo;bar', expected: 'file:///C:/foo;bar' },
      // percent
      { path: 'C:\\foo%bar', expected: 'file:///C:/foo%25bar' },
      // backslash
      { path: 'C:\\foo\\bar', expected: 'file:///C:/foo/bar' },
      // backspace
      { path: 'C:\\foo\bbar', expected: 'file:///C:/foo%08bar' },
      // tab
      { path: 'C:\\foo\tbar', expected: 'file:///C:/foo%09bar' },
      // newline
      { path: 'C:\\foo\nbar', expected: 'file:///C:/foo%0Abar' },
      // carriage return
      { path: 'C:\\foo\rbar', expected: 'file:///C:/foo%0Dbar' },
      // latin1
      { path: 'C:\\fóóbàr', expected: 'file:///C:/f%C3%B3%C3%B3b%C3%A0r' },
      // Euro sign (BMP code point)
      { path: 'C:\\€', expected: 'file:///C:/%E2%82%AC' },
      // Rocket emoji (non-BMP code point)
      { path: 'C:\\🚀', expected: 'file:///C:/%F0%9F%9A%80' },
      // caret
      { path: 'C:\\foo^bar', expected: 'file:///C:/foo%5Ebar' },
      // left bracket
      { path: 'C:\\foo[bar', expected: 'file:///C:/foo%5Bbar' },
      // right bracket
      { path: 'C:\\foo]bar', expected: 'file:///C:/foo%5Dbar' },
      // Local extended path
      {
        path: '\\\\?\\C:\\path\\to\\file.txt',
        expected: 'file:///C:/path/to/file.txt',
      },
      // UNC path (see https://docs.microsoft.com/en-us/archive/blogs/ie/file-uris-in-windows)
      {
        path: '\\\\nas\\My Docs\\File.doc',
        expected: 'file://nas/My%20Docs/File.doc',
      },
      // Extended UNC path
      {
        path: '\\\\?\\UNC\\server\\share\\folder\\file.txt',
        expected: 'file://server/share/folder/file.txt',
      },
    ];
    const posixTestCases = [
      // Lowercase ascii alpha
      { path: '/foo', expected: 'file:///foo' },
      // Uppercase ascii alpha
      { path: '/FOO', expected: 'file:///FOO' },
      // dir
      { path: '/dir/foo', expected: 'file:///dir/foo' },
      // trailing separator
      { path: '/dir/', expected: 'file:///dir/' },
      // dot
      { path: '/foo.mjs', expected: 'file:///foo.mjs' },
      // space
      { path: '/foo bar', expected: 'file:///foo%20bar' },
      // question mark
      { path: '/foo?bar', expected: 'file:///foo%3Fbar' },
      // number sign
      { path: '/foo#bar', expected: 'file:///foo%23bar' },
      // ampersand
      { path: '/foo&bar', expected: 'file:///foo&bar' },
      // equals
      { path: '/foo=bar', expected: 'file:///foo=bar' },
      // colon
      { path: '/foo:bar', expected: 'file:///foo:bar' },
      // semicolon
      { path: '/foo;bar', expected: 'file:///foo;bar' },
      // percent
      { path: '/foo%bar', expected: 'file:///foo%25bar' },
      // backslash
      { path: '/foo\\bar', expected: 'file:///foo%5Cbar' },
      // backspace
      { path: '/foo\bbar', expected: 'file:///foo%08bar' },
      // tab
      { path: '/foo\tbar', expected: 'file:///foo%09bar' },
      // newline
      { path: '/foo\nbar', expected: 'file:///foo%0Abar' },
      // carriage return
      { path: '/foo\rbar', expected: 'file:///foo%0Dbar' },
      // latin1
      { path: '/fóóbàr', expected: 'file:///f%C3%B3%C3%B3b%C3%A0r' },
      // Euro sign (BMP code point)
      { path: '/€', expected: 'file:///%E2%82%AC' },
      // Rocket emoji (non-BMP code point)
      { path: '/🚀', expected: 'file:///%F0%9F%9A%80' },
      // "unsafe" chars
      {
        path: '/foo\r\n\t<>"#%{}|^[\\~]`?bar',
        expected:
          'file:///foo%0D%0A%09%3C%3E%22%23%25%7B%7D%7C%5E%5B%5C%7E%5D%60%3Fbar',
      },
    ];

    for (const { path, expected } of windowsTestCases) {
      const actual = pathToFileURL(path, { windows: true }).href;
      strictEqual(actual, expected);
    }

    for (const { path, expected } of posixTestCases) {
      const actual = pathToFileURL(path, { windows: false }).href;
      strictEqual(actual, expected);
    }

    for (const { path, expected } of windowsTestCases) {
      const actual = pathToFileURL(path, { windows: true }).href;
      strictEqual(actual, expected);
    }

    for (const { path, expected } of posixTestCases) {
      const actual = pathToFileURL(path, { windows: false }).href;
      strictEqual(actual, expected);
    }

    // Test for non-string parameter
    {
      for (const badPath of [
        undefined,
        null,
        true,
        42,
        42n,
        Symbol('42'),
        NaN,
        {},
        [],
        () => {},
        Promise.resolve('foo'),
        new Date(),
        new String('notPrimitive'),
        {
          toString() {
            return 'amObject';
          },
        },
        { [Symbol.toPrimitive]: (hint) => 'amObject' },
      ]) {
        throws(() => pathToFileURL(badPath), {
          code: 'ERR_INVALID_ARG_TYPE',
        });
      }
    }
  },
};

// Adapted from Node.js test/parallel/test-fileurltopathbuffer.js
export const testFileURLToPathBuffer = {
  test() {
    strictEqual(url.fileURLToPathBuffer, fileURLToPathBuffer);

    // A Shift-JIS name isn't valid UTF-8, so only the Buffer variant can
    // decode it.
    const shiftJis = new URL('file:///tmp/%82%A0%82%A2%82%A4');
    throws(() => fileURLToPath(shiftJis), { name: 'URIError' });
    const shiftJisPath = fileURLToPathBuffer(shiftJis);
    assert(Buffer.isBuffer(shiftJisPath));
    deepStrictEqual(
      shiftJisPath,
      Buffer.concat([
        Buffer.from('/tmp/'),
        Buffer.from([0x82, 0xa0, 0x82, 0xa2, 0x82, 0xa4]),
      ])
    );

    // Valid UTF-8 gives the same bytes as fileURLToPath, for a string or a
    // URL.
    for (const input of [
      'file:///foo/bar%20baz',
      'file:///%E2%82%AC/caf%C3%A9',
      'file:///f%C3%B6%C3%B6/',
      new URL('file:///a/b'),
    ]) {
      deepStrictEqual(
        fileURLToPathBuffer(input),
        Buffer.from(fileURLToPath(input))
      );
    }

    // An invalid escape is kept as is, also at the end of the path.
    deepStrictEqual(
      fileURLToPathBuffer('file:///a%ZZ/%4'),
      Buffer.from('/a%ZZ/%4')
    );
    deepStrictEqual(fileURLToPathBuffer('file:///a%'), Buffer.from('/a%'));

    // Unlike fileURLToPath, an encoded '/' is decoded rather than rejected.
    throws(() => fileURLToPath('file:///a%2Fb'), {
      code: 'ERR_INVALID_FILE_URL_PATH',
    });
    deepStrictEqual(fileURLToPathBuffer('file:///a%2fb'), Buffer.from('/a/b'));

    for (const arg of [null, undefined, 1, {}, true]) {
      throws(() => fileURLToPathBuffer(arg), {
        code: 'ERR_INVALID_ARG_TYPE',
      });
    }
    throws(() => fileURLToPathBuffer('https://a/b/c'), {
      name: 'TypeError',
      code: 'ERR_INVALID_URL_SCHEME',
    });
    throws(() => fileURLToPathBuffer('file://host/a'), {
      name: 'TypeError',
      code: 'ERR_INVALID_FILE_URL_HOST',
    });

    // Windows paths need a drive letter, or a host for a UNC path.
    for (const input of ['file:///x', 'file:///', 'file:///1:/a']) {
      throws(() => fileURLToPathBuffer(input, { windows: true }), {
        name: 'TypeError',
        code: 'ERR_INVALID_FILE_URL_PATH',
      });
    }
    deepStrictEqual(
      fileURLToPathBuffer('file:///C:/dir/%82%A0', { windows: true }),
      Buffer.concat([Buffer.from('C:\\dir\\'), Buffer.from([0x82, 0xa0])])
    );
    // Like the Buffer variant in Node.js, an encoded backslash isn't rejected.
    deepStrictEqual(
      fileURLToPathBuffer('file:///C:/a%5Cb', { windows: true }),
      Buffer.from('C:\\a\\b')
    );
    deepStrictEqual(
      fileURLToPathBuffer('file://xn--mnchen-3ya.de/share/f', {
        windows: true,
      }),
      Buffer.from('\\\\münchen.de\\share\\f')
    );
  },
};

// Ref: https://github.com/nodejs/node/blob/v24.22.0/test/parallel/test-url-invalid-file-url-path-input.js
export const testInvalidFileURLPathInput = {
  test() {
    const cases = [
      [fileURLToPath, 'file:///a%2F/', {}],
      [fileURLToPath, 'file:///C:/a%2F/', { windows: true }],
      [fileURLToPath, 'file:///C:/a%5C/', { windows: true }],
      [fileURLToPath, 'file:///?:/', { windows: true }],
      [fileURLToPathBuffer, 'file:///?:/', { windows: true }],
    ];
    for (const [fn, input, options] of cases) {
      throws(
        () => fn(input, options),
        (err) => {
          strictEqual(err.code, 'ERR_INVALID_FILE_URL_PATH');
          assert(err.input instanceof URL);
          strictEqual(err.input.href, input);
          return true;
        }
      );
    }

    // A URL passed in is the error's input as is.
    const input = new URL('file:///a%2F/');
    throws(
      () => fileURLToPath(input),
      (err) => err.input === input
    );
  },
};

// Regression test for: https://github.com/cloudflare/workerd/issues/5144
export const testUrlPattern = {
  async test(ctrl, env) {
    const url = 'https://example.com/??';
    const pattern = new URLPattern({ hostname: '*' });
    const obj = new URL(url);
    deepStrictEqual(pattern.exec(obj), {
      inputs: [
        {
          protocol: 'https:',
          username: '',
          password: '',
          hostname: 'example.com',
          port: '',
          pathname: '/',
          search: '??',
          hash: '',
        },
      ],
      protocol: { input: 'https', groups: { 0: 'https' } },
      username: { input: '', groups: { 0: '' } },
      password: { input: '', groups: { 0: '' } },
      hostname: { input: 'example.com', groups: { 0: 'example.com' } },
      port: { input: '', groups: { 0: '' } },
      pathname: { input: '/', groups: { 0: '/' } },
      search: { input: '', groups: { 0: '' } },
      hash: { input: '', groups: { 0: '' } },
    });
  },
};

// Under nodejs_compat, URL's parse errors carry the code Node.js gives them.
export const testUrlErrorCodes = {
  test() {
    throws(
      () => new URL('bad'),
      (err) =>
        err instanceof TypeError &&
        err.code === 'ERR_INVALID_URL' &&
        err.input === 'bad' &&
        !('base' in err)
    );
    throws(() => new URL('a', 'bad'), {
      name: 'TypeError',
      code: 'ERR_INVALID_URL',
      input: 'a',
      base: 'bad',
    });

    const parsed = new URL('http://a/');
    throws(
      () => {
        parsed.href = 'bad';
      },
      { name: 'TypeError', code: 'ERR_INVALID_URL', input: 'bad' }
    );

    // Both go through the URL constructor.
    throws(() => fileURLToPath('bad'), {
      code: 'ERR_INVALID_URL',
      input: 'bad',
    });
    throws(() => url.urlToHttpOptions(new URL('')), {
      code: 'ERR_INVALID_URL',
      input: '',
    });

    for (const init of [[['a']], [['a', 'b', 'c']], [['a', 'b'], []]]) {
      throws(() => new URLSearchParams(init), {
        name: 'TypeError',
        code: 'ERR_INVALID_TUPLE',
      });
    }
  },
};
