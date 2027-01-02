// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
// Copyright © web-platform-tests contributors. BSD license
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

import path from 'node:path';
import { getBindingPath, getWptData, getWptText } from './common';

// @ts-expect-error We're just exposing enough stuff for the tests to pass; it's not a perfect match
globalThis.self = globalThis;

// Some WPT tests reference addEventListener at the top level during file evaluation.
// workerd doesn't have addEventListener on the global (it uses module exports instead),
// so we provide a no-op stub to allow test files to load without throwing.
// Tests that actually need addEventListener functionality should be marked as omitted.
globalThis.addEventListener = (): void => {};

// eslint-disable-next-line @typescript-eslint/no-unsafe-assignment,@typescript-eslint/no-unsafe-member-access --  We're just exposing enough stuff for the tests to pass; it's not a perfect match
globalThis.Window = Object.getPrototypeOf(globalThis).constructor;

const realFetch = globalThis.fetch;
const realRequest = globalThis.Request;

function relativizeUrl(input: URL | string): string {
  return new URL(input, globalThis.state.testUrl).href;
}

function relativizeRequest(
  input: RequestInfo | URL,
  init?: RequestInit
): Request {
  if (input instanceof realRequest) {
    return new realRequest(
      relativizeRequest(input.url),
      new realRequest(input, init)
    );
  } else if (input instanceof URL) {
    return new realRequest(relativizeUrl(input), init);
  } else {
    return new realRequest(relativizeUrl(input), init);
  }
}

globalThis.Request = class _Request extends Request {
  constructor(input: RequestInfo | URL, init?: RequestInit) {
    super(relativizeRequest(input, init));
  }
};

globalThis.Response = class _Response extends Response {
  static override redirect(url: string | URL, status?: number): Response {
    return super.redirect(relativizeUrl(url), status);
  }
};

globalThis.fetch = async (
  input: RequestInfo | URL,
  init?: RequestInit
): Promise<Response> => {
  // Without a wptserve sidecar, .json and .wasm resource files are served from the bundle. With
  // one, the request goes to the sidecar so the test sees a real fetch() response.
  if (globalThis.state.env.HTTP_PORT == null && typeof input === 'string') {
    if (input.endsWith('.json')) {
      return new Response(loadResourceText(input));
    }
    if (input.endsWith('.wasm')) {
      return new Response(loadResourceData(input), {
        headers: { 'Content-Type': 'application/wasm' },
      });
    }
  }
  return realFetch(relativizeRequest(input, init));
};

// workerd's EventSource has no base URL to resolve against, so tests that pass a path such as
// "resources/message.py" would fail to construct. Resolve it against the test URL first. A URL
// that doesn't parse is passed through so the constructor still throws its own SyntaxError.
globalThis.EventSource = class _EventSource extends EventSource {
  constructor(url: string | URL, init?: EventSourceInit) {
    super(URL.parse(url, globalThis.state.testUrl)?.href ?? String(url), init);
    // A test that fails before calling close() would leave the source reconnecting while later
    // files run, so close every source once its file is done.
    add_completion_callback(() => {
      this.close();
    });
  }
};

function loadResourceText(input: string): string {
  const relativePath = getBindingPath(
    path.dirname(globalThis.state.testFileName),
    input,
    globalThis.state.wptPath
  );
  const text = getWptText(globalThis.state.env, relativePath);
  if (text === undefined) {
    throw new Error(`Unable to load resources file ${input} from bindings`);
  }
  return text;
}

function loadResourceData(input: string): ArrayBuffer {
  const relativePath = getBindingPath(
    path.dirname(globalThis.state.testFileName),
    input,
    globalThis.state.wptPath
  );
  const data = getWptData(globalThis.state.env, relativePath);
  if (data === undefined) {
    throw new Error(`Unable to load resources file ${input} from bindings`);
  }
  return data;
}

class _Location {
  get ancestorOrigins(): DOMStringList {
    return {
      length: 0,
      item(_index: number): string | null {
        return null;
      },
      contains(_string: string): boolean {
        return false;
      },
      [Symbol.iterator](): ArrayIterator<string> {
        return ([] as string[])[Symbol.iterator]();
      },
    };
  }

  get hash(): string {
    return globalThis.state.testUrl.hash;
  }

  get host(): string {
    return globalThis.state.testUrl.host;
  }

  get hostname(): string {
    return globalThis.state.testUrl.hostname;
  }

  get href(): string {
    return globalThis.state.testUrl.href;
  }

  get origin(): string {
    return globalThis.state.testUrl.origin;
  }

  get pathname(): string {
    return globalThis.state.testUrl.pathname;
  }

  get port(): string {
    return globalThis.state.testUrl.port;
  }

  get protocol(): string {
    return globalThis.state.testUrl.protocol;
  }

  get search(): string {
    return globalThis.state.testUrl.search;
  }

  assign(url: string): void {
    globalThis.state.testUrl = new URL(url);
  }

  reload(): void {}

  replace(url: string): void {
    globalThis.state.testUrl = new URL(url);
  }

  toString(): string {
    return globalThis.state.testUrl.href;
  }
}

globalThis.location = new _Location();
