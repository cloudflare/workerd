// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// util.inspect() of HTMLRewriter and its tokens, and the marker of a runtime class, which the C++
// and the TypeScript HTMLRewriter share: inspect() shows the properties' values.

import { strictEqual, deepStrictEqual } from 'node:assert';
import { inspect } from 'node:util';
import { env } from 'cloudflare:workers';

const usingTsRewriter = env.USING_TS_REWRITER === true;
const kInternalClass = Symbol.for('cloudflare:internal-class');

async function inspectTokens() {
  const seen = {};
  const record = (name, token) => {
    seen[name] ??= {
      inspected: inspect(token),
      marked: kInternalClass in token,
    };
  };
  await new HTMLRewriter()
    .on('p', {
      element(el) {
        record('element', el);
        el.onEndTag((end) => record('endTag', end));
      },
      comments(c) {
        record('comment', c);
      },
      text(t) {
        record('text', t);
      },
    })
    .onDocument({
      doctype(d) {
        record('doctype', d);
      },
      end(e) {
        record('end', e);
      },
    })
    .transform(new Response('<!doctype html><p a="1"><!--c-->x</p>'))
    .text();
  record('rewriter', new HTMLRewriter());
  return seen;
}

export const runsTheIntendedRewriter = {
  test() {
    const isNative = Function.prototype.toString
      .call(HTMLRewriter)
      .includes('[native code]');
    strictEqual(!isNative, usingTsRewriter);
  },
};

export const inspectAndMarker = {
  async test() {
    const seen = await inspectTokens();
    const expected = {
      element:
        "Element {\n  namespaceURI: 'http://www.w3.org/1999/xhtml',\n  removed: false,\n" +
        "  attributes: AttributesIterator {},\n  tagName: 'p'\n}",
      endTag: "EndTag { name: 'p' }",
      comment: "Comment { removed: false, text: 'c' }",
      text: "Text { removed: false, lastInTextNode: false, text: 'x' }",
      doctype: "Doctype { systemId: null, publicId: null, name: 'html' }",
      end: 'DocumentEnd {}',
      rewriter: 'HTMLRewriter {}',
    };
    for (const name of Object.keys(expected)) {
      deepStrictEqual(
        { name, ...seen[name] },
        { name, inspected: expected[name], marked: true }
      );
    }
  },
};
