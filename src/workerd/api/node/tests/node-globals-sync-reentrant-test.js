// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import assert from 'node:assert';

export default {
  test(_controller, { MODE: mode }) {
    switch (mode) {
      case 'buffer-assign': {
        const first = globalThis.Buffer;
        assert.strictEqual(first.tag, 'assigned');
        assert.strictEqual(globalThis.Buffer, first);
        break;
      }
      case 'buffer-read': {
        const first = globalThis.Buffer;
        assert.strictEqual(first.tag, 'exported');
        assert.strictEqual(globalThis.__innerBuffer, first);
        assert.strictEqual(globalThis.Buffer, first);
        break;
      }
      case 'buffer-delete': {
        const first = globalThis.Buffer;
        assert.strictEqual(first.tag, 'exported');
        assert.strictEqual('Buffer' in globalThis, false);
        assert.strictEqual(globalThis.Buffer, undefined);
        break;
      }
      case 'buffer-define-accessor': {
        const first = globalThis.Buffer;
        assert.strictEqual(first, 42);
        assert.strictEqual(globalThis.Buffer, 42);
        break;
      }
      case 'process-set-assign': {
        const custom = { tag: 'assigned-process' };
        const OrigSet = globalThis.Set;
        let patched = false;
        globalThis.Set = class extends OrigSet {
          constructor(...args) {
            super(...args);
            if (!patched) {
              patched = true;
              globalThis.process = custom;
            }
          }
        };
        try {
          const first = globalThis.process;
          assert.strictEqual(patched, true);
          assert.strictEqual(first, custom);
          assert.strictEqual(globalThis.process, custom);
        } finally {
          globalThis.Set = OrigSet;
        }
        break;
      }
      case 'process-set-delete': {
        const OrigSet = globalThis.Set;
        let patched = false;
        globalThis.Set = class extends OrigSet {
          constructor(...args) {
            super(...args);
            if (!patched) {
              patched = true;
              delete globalThis.process;
            }
          }
        };
        try {
          const first = globalThis.process;
          assert.strictEqual(patched, true);
          assert.strictEqual(typeof first, 'object');
          assert.strictEqual('process' in globalThis, false);
        } finally {
          globalThis.Set = OrigSet;
        }
        break;
      }
      case 'buffer-frozen': {
        Object.freeze(globalThis);
        const first = globalThis.Buffer;
        assert.strictEqual(typeof first, 'function');
        assert.strictEqual(globalThis.Buffer, first);
        assert.strictEqual(
          Object.getOwnPropertyDescriptor(globalThis, 'Buffer').value,
          first
        );
        break;
      }
      case 'buffer-sealed': {
        Object.seal(globalThis);
        globalThis.process = 123;
        assert.strictEqual(globalThis.process, 123);
        assert.strictEqual(typeof globalThis.Buffer, 'function');
        break;
      }
      case 'derived-assign': {
        // Assign on an object inheriting from globalThis before the first read
        // of process or Buffer, exercising V8's default native setter on a
        // prototype hit.
        const derived = Object.create(globalThis);
        derived.process = 456;
        derived.Buffer = 789;
        assert.strictEqual(Object.hasOwn(derived, 'process'), true);
        assert.strictEqual(derived.process, 456);
        assert.strictEqual(Object.hasOwn(derived, 'Buffer'), true);
        assert.strictEqual(derived.Buffer, 789);
        assert.strictEqual(typeof globalThis.process, 'object');
        assert.strictEqual(typeof globalThis.Buffer, 'function');
        break;
      }
      default:
        throw new Error(`Unknown MODE: ${mode}`);
    }
  },
};
