// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The HTMLRewriter global, under the C++ and the TypeScript HTMLRewriter. It is an ordinary data
// property under both, though the TypeScript one's module is loaded on its first read. Each
// service is its own isolate, so each test sees the global unread.

import { strictEqual, deepStrictEqual } from 'node:assert';
import { env } from 'cloudflare:workers';

const prototype = Object.getPrototypeOf(globalThis);
// Under spec_compliant_property_attributes, the global object has its own HTMLRewriter beside
// the prototype's, which is what a read reaches.
const holder = Object.hasOwn(globalThis, 'HTMLRewriter')
  ? globalThis
  : prototype;
const enumerable = holder === prototype;

function attributes(descriptor) {
  return {
    hasGetter: typeof descriptor.get === 'function',
    writable: descriptor.writable,
    enumerable: descriptor.enumerable,
    configurable: descriptor.configurable,
  };
}

const dataProperty = {
  hasGetter: false,
  writable: true,
  enumerable,
  configurable: true,
};

async function rewrite() {
  return new HTMLRewriter()
    .on('p', {
      element(el) {
        el.setAttribute('a', 'b');
      },
    })
    .transform(new Response('<p>x</p>'))
    .text();
}

export const read = {
  async test() {
    if (env.TEST !== 'read') return;
    // The TypeScript one captures the streams' methods before user code runs, though its module
    // is loaded on this first read.
    const writerPrototype = WritableStreamDefaultWriter.prototype;
    const { write, close } = writerPrototype;
    writerPrototype.write = writerPrototype.close = () => {
      throw new Error('polluted');
    };
    let out;
    try {
      out = await rewrite();
    } finally {
      writerPrototype.write = write;
      writerPrototype.close = close;
    }
    strictEqual(out, '<p a="b">x</p>');

    const descriptor = Object.getOwnPropertyDescriptor(holder, 'HTMLRewriter');
    deepStrictEqual(attributes(descriptor), dataProperty);
    strictEqual(descriptor.value, HTMLRewriter);
    strictEqual(HTMLRewriter.name, 'HTMLRewriter');
  },
};

export const describedBeforeFirstRead = {
  test() {
    if (env.TEST !== 'describe') return;
    deepStrictEqual(
      attributes(Object.getOwnPropertyDescriptor(holder, 'HTMLRewriter')),
      dataProperty
    );
    strictEqual(HTMLRewriter.name, 'HTMLRewriter');
  },
};

export const assignmentBeforeFirstRead = {
  test() {
    if (env.TEST !== 'assign') return;
    globalThis.HTMLRewriter = 1;
    strictEqual(HTMLRewriter, 1);
    deepStrictEqual(
      attributes(Object.getOwnPropertyDescriptor(globalThis, 'HTMLRewriter')),
      // An assignment through the prototype makes an own property, enumerable.
      dataProperty
    );
  },
};

export const readAfterFreezingTheGlobal = {
  async test() {
    if (env.TEST !== 'frozen') return;
    Object.freeze(prototype);
    Object.freeze(globalThis);
    strictEqual(HTMLRewriter, HTMLRewriter);
    strictEqual(HTMLRewriter.name, 'HTMLRewriter');
    deepStrictEqual(
      attributes(Object.getOwnPropertyDescriptor(holder, 'HTMLRewriter')),
      { ...dataProperty, writable: false, configurable: false }
    );
    strictEqual(await rewrite(), '<p a="b">x</p>');
  },
};
