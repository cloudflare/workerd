// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import { strictEqual, ok, rejects } from 'node:assert';
import { EventEmitter, on, once } from 'node:events';

// When the AbortSignal passed to events.once()/events.on() is aborted, the
// resulting AbortError carries the signal's reason as its `cause`, whether the
// signal was already aborted when the function was called or aborted later.
export const onceAbortErrorCause = {
  async test() {
    // Aborted after once() was called.
    {
      const ee = new EventEmitter();
      const ac = new AbortController();
      const reason = new Error('custom reason');
      const p = once(ee, 'foo', { signal: ac.signal });
      ac.abort(reason);
      await rejects(p, (err) => {
        strictEqual(err.name, 'AbortError');
        strictEqual(err.code, 'ABORT_ERR');
        strictEqual(err.cause, reason);
        return true;
      });
      // The listeners registered by once() are cleaned up.
      strictEqual(ee.listenerCount('foo'), 0);
      strictEqual(ee.listenerCount('error'), 0);
    }

    // Already aborted when once() was called.
    {
      const ee = new EventEmitter();
      const ac = new AbortController();
      const reason = new Error('custom reason');
      ac.abort(reason);
      await rejects(once(ee, 'foo', { signal: ac.signal }), (err) => {
        strictEqual(err.name, 'AbortError');
        strictEqual(err.cause, reason);
        return true;
      });
    }

    // With no explicit reason the cause is the signal's default reason.
    {
      const ee = new EventEmitter();
      const ac = new AbortController();
      const p = once(ee, 'foo', { signal: ac.signal });
      ac.abort();
      await rejects(p, (err) => {
        strictEqual(err.name, 'AbortError');
        ok(err.cause !== undefined);
        strictEqual(err.cause, ac.signal.reason);
        return true;
      });
    }
  },
};

export const onAbortErrorCause = {
  async test() {
    // Aborted while iterating.
    {
      const ee = new EventEmitter();
      const ac = new AbortController();
      const reason = new Error('custom reason');
      const it = on(ee, 'foo', { signal: ac.signal });
      const next = it.next();
      ac.abort(reason);
      await rejects(next, (err) => {
        strictEqual(err.name, 'AbortError');
        strictEqual(err.code, 'ABORT_ERR');
        strictEqual(err.cause, reason);
        return true;
      });
    }

    // Already aborted when on() was called.
    {
      const ee = new EventEmitter();
      const ac = new AbortController();
      const reason = new Error('custom reason');
      ac.abort(reason);
      let thrown;
      try {
        on(ee, 'foo', { signal: ac.signal });
      } catch (err) {
        thrown = err;
      }
      ok(thrown !== undefined, 'on() should throw for an aborted signal');
      strictEqual(thrown.name, 'AbortError');
      strictEqual(thrown.cause, reason);
    }
  },
};
