// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// util.inspect() of URL, URLSearchParams, their prototypes and iterators.
// URL and URLSearchParams format through formatJsgResourceType, which lists
// own properties and then the prototype's accessors, in order.

import { inspect } from 'node:util';
import { strictEqual } from 'node:assert';
import {
  urlStandard,
  gettersSettersOnPrototype,
  setToStringTag,
} from 'which-impl';

const instanceLayout = !urlStandard && !gettersSettersOnPrototype;

const kValues = {
  href: "'http://u:p@a:81/p?q=1#h'",
  origin: "'http://a:81'",
  protocol: "'http:'",
  username: "'u'",
  password: "'p'",
  host: "'a:81'",
  hostname: "'a'",
  port: "'81'",
  pathname: "'/p'",
  search: "'?q=1'",
  searchParams: "URLSearchParams(1) { 'q' => '1' }",
  hash: "'#h'",
};

const kWebIdlOrder = Object.keys(kValues);

// The legacy-instance layout's own accessors are in reverse WebIDL order.
function urlOrder() {
  return instanceLayout ? [...kWebIdlOrder].reverse() : kWebIdlOrder;
}

export const inspectUrl = {
  test() {
    const lines = urlOrder().map((k) => `  ${k}: ${kValues[k]}`);
    strictEqual(
      inspect(new URL('http://u:p@a:81/p?q=1#h')),
      `URL {\n${lines.join(',\n')}\n}`
    );
  },
};

export const inspectSearchParams = {
  test() {
    strictEqual(
      inspect(new URLSearchParams('a=1&b=2&a=3')),
      "URLSearchParams(3) { 'a' => '1', 'b' => '2', 'a' => '3' }"
    );
    strictEqual(inspect(new URLSearchParams()), 'URLSearchParams(0) {}');
  },
};

export const inspectIterator = {
  test() {
    const it = new URLSearchParams('a=1').entries();
    strictEqual(
      inspect(it),
      setToStringTag
        ? 'Object [URLSearchParams Iterator] {}'
        : 'Object [Iterator] {}'
    );
  },
};

export const inspectPrototype = {
  test() {
    const out = inspect(URL.prototype);
    const prefix = setToStringTag ? 'Object [URL] ' : '';
    strictEqual(out.startsWith(`${prefix}{\n`), true, out);
    // The prototype's accessors, in WebIDL order whatever the layout.
    const indices = kWebIdlOrder.map((k) => out.indexOf(`  ${k}: [Getter`));
    strictEqual(
      indices.every((i, n) => i > 0 && (n === 0 || i > indices[n - 1])),
      true,
      out
    );
  },
};
