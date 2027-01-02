// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A parent Durable Object that deletes, aborts or clones over a facet from its own code serving a
// call that the facet, or a facet of the facet, waits for, with and without that call then waiting
// forever, and from another request while the facet waits. The process survives each, the
// facet's stubs fail at once, the call it waited on fails, and the facet that runs next, also one
// asked for again from inside the call, has the data the operation leaves: none after a delete,
// what it committed after an abort, and the source's after a clone. The ended facet's code runs on
// until its abort ends, but cannot change its own facets, which are its successor's.
import assert from 'node:assert';
import { DurableObject, RpcTarget } from 'cloudflare:workers';

const never = () => new Promise(() => {});

// How each operation ends the facet `child`, the error its requests fail with, and what the
// facet that replaces it reads, of its own and of its facet `g`.
const ENDS = {
  delete: {
    end: (ctx) => ctx.facets.delete('child'),
    reason: 'Facet was deleted.',
    value: undefined,
    g: undefined,
  },
  abort: {
    end: (ctx) => ctx.facets.abort('child', new Error('aborted by parent')),
    reason: 'aborted by parent',
    value: 'child',
    g: 'child-g',
  },
  clone: {
    end: (ctx) => ctx.facets.clone('other', 'child'),
    reason: 'Facet was cloned-over.',
    value: 'other',
    g: 'other-g',
  },
};

// The outcome of `promise`: its value, or the message of its error.
async function outcome(promise) {
  try {
    return await promise;
  } catch (e) {
    return e.message;
  }
}

class Callback extends RpcTarget {
  #fn;
  constructor(fn) {
    super();
    this.#fn = fn;
  }
  call() {
    return this.#fn();
  }
}

export class Child extends DurableObject {
  facet(name) {
    return this.ctx.facets.get(name, () => ({ class: this.ctx.exports.Child }));
  }
  async waitOn(callback) {
    return await callback.call();
  }
  // Has its facet `g` wait on `callback`.
  async waitInFacetOn(callback) {
    return await this.facet('g').waitOn(callback);
  }
  async save(value) {
    await this.ctx.storage.put('value', value);
  }
  async load() {
    return await this.ctx.storage.get('value');
  }
  async saveIn(name, value) {
    await this.facet(name).save(value);
  }
  async loadIn(name) {
    return await this.facet(name).load();
  }
  ping() {
    return 'child';
  }

  // Calls `fast` `n` times, then `slow`, which ends this facet, then `fast` `n` times more. As
  // each `fast` call returns, it deletes its facet `g` (`act` 'delete'), or saves into it
  // ('save'): the replies that were on their way as `slow` ran arrive after this facet ended,
  // before its abort ends.
  async burst(fast, slow, act, n) {
    const changeFacet = () => {
      try {
        if (act === 'delete') this.ctx.facets.delete('g');
        else void outcome(this.facet('g').save('changed'));
      } catch {
        // The facet ended.
      }
    };
    const calls = [];
    for (let i = 0; i < n; i++) calls.push(fast.call().then(changeFacet));
    calls.push(slow.call());
    for (let i = 0; i < n; i++) calls.push(fast.call().then(changeFacet));
    await Promise.all(calls);
    return 'done';
  }
}

export class Parent extends DurableObject {
  // The facet that waits in `startWaiting`, and the outcome of the call it waits on.
  #waiter = null;
  #waiting = null;

  child(name) {
    return this.ctx.facets.get(name, () => ({ class: this.ctx.exports.Child }));
  }

  // Commits values in `child` and its facet `g`, and for a clone others in its source `other`.
  async prepare(child, how) {
    await child.save('child');
    await child.saveIn('g', 'child-g');
    if (how === 'clone') {
      const other = this.child('other');
      await other.save('other');
      await other.saveIn('g', 'other-g');
    }
  }

  // What the facet that runs after the operation reads.
  async after() {
    const child = this.child('child');
    return { value: await child.load(), g: await child.loadIn('g') };
  }

  // Ends `child` from inside the call that it, or with `nested` its facet `g`, waits on; `wait`
  // then has that call wait forever. The call asks for `child` again, and calls the ended one.
  async endFromCallback(how, wait, nested) {
    const child = this.child('child');
    await this.prepare(child, how);
    let pinged, replaced;
    const callback = new Callback(async () => {
      ENDS[how].end(this.ctx);
      pinged = outcome(child.ping());
      replaced = outcome(this.child('child').load());
      if (wait) await never();
      return 'ended';
    });
    const result = await outcome(
      nested ? child.waitInFacetOn(callback) : child.waitOn(callback)
    );
    return {
      result,
      pinged: await pinged,
      replaced: await replaced,
      ...(await this.after()),
    };
  }

  // End the facet from a result getter. Its stubs fail immediately, but the actual abort
  // runs on a later turn.
  async endFromResultGetter(how) {
    const child = this.child('child');
    await this.prepare(child, how);
    let pinged;
    const parentCtx = this.ctx;
    const callback = new Callback(() => {
      return {
        get x() {
          ENDS[how].end(parentCtx);
          pinged = outcome(child.ping());
          return 'ended';
        },
      };
    });
    const got = await outcome(child.waitOn(callback));
    const result = typeof got === 'object' && got !== null ? got.x : got;
    return {
      result,
      pinged: await pinged,
      ...(await this.after()),
    };
  }

  // Has `child` wait on a call into this object that never returns.
  async startWaiting(how) {
    const child = this.child('child');
    this.#waiter = child;
    await this.prepare(child, how);
    const { promise: called, resolve } = Promise.withResolvers();
    this.#waiting = outcome(
      child.waitOn(
        new Callback(() => {
          resolve();
          return never();
        })
      )
    );
    await called;
  }

  // Ends `child` while it waits, from another request than `startWaiting`'s.
  async endWaiting(how) {
    ENDS[how].end(this.ctx);
    const pinged = outcome(this.#waiter.ping());
    const result = await this.#waiting;
    return { result, pinged: await pinged, ...(await this.after()) };
  }

  // Ends `child` amid a burst of calls whose replies have it change its facet `g`
  // (`Child.burst`).
  async endInBurst(how, act) {
    const child = this.child('child');
    await this.prepare(child, how);
    const fast = new Callback(() => 'fast');
    const slow = new Callback(() => {
      ENDS[how].end(this.ctx);
      return 'slow';
    });
    const result = await outcome(child.burst(fast, slow, act, 50));
    return { result, ...(await this.after()) };
  }

  ping() {
    return 'pong';
  }
}

function stub(env, name) {
  return env.PARENT.get(env.PARENT.idFromName(name));
}

// `got` is what `name` saw as it ended its facet `how`: the outcome of the call the facet waited
// on, which is among `results(reason)`, of a call on the ended facet's stub just after, which
// fails, and what the facet that replaced it reads. The parent still serves.
async function assertEnded(env, name, how, got, results) {
  const { reason, value, g } = ENDS[how];
  assert.ok(results(reason).includes(got.result), `${name}: ${got.result}`);
  if ('pinged' in got) assert.strictEqual(got.pinged, reason, name);
  if ('replaced' in got) assert.strictEqual(got.replaced, value, name);
  assert.strictEqual(got.value, value, name);
  assert.strictEqual(got.g, g, name);
  assert.strictEqual(await stub(env, name).ping(), 'pong', name);
}

export const endsFacetFromItsCall = {
  async test(ctrl, env) {
    for (const how of Object.keys(ENDS)) {
      for (const nested of [false, true]) {
        const name = `${how}-callback${nested ? '-nested' : ''}`;
        const got = await stub(env, name).endFromCallback(how, false, nested);
        // The call may return before the facet's abort cancels it.
        await assertEnded(env, name, how, got, (reason) => ['ended', reason]);
      }
    }
  },
};

export const endsFacetDuringResultSerialization = {
  async test(ctrl, env) {
    for (const how of Object.keys(ENDS)) {
      const name = `${how}-result-getter`;
      const got = await stub(env, name).endFromResultGetter(how);
      await assertEnded(env, name, how, got, (reason) => ['ended', reason]);
    }
  },
};

export const endsFacetFromItsCallThatWaits = {
  async test(ctrl, env) {
    for (const how of Object.keys(ENDS)) {
      for (const nested of [false, true]) {
        const name = `${how}-callback-wait${nested ? '-nested' : ''}`;
        const got = await stub(env, name).endFromCallback(how, true, nested);
        await assertEnded(env, name, how, got, (reason) => [reason]);
      }
    }
  },
};

export const endsWaitingFacetFromAnotherRequest = {
  async test(ctrl, env) {
    for (const how of Object.keys(ENDS)) {
      const name = `${how}-other`;
      const parent = stub(env, name);
      await parent.startWaiting(how);
      const got = await parent.endWaiting(how);
      await assertEnded(env, name, how, got, (reason) => [reason]);
    }
  },
};

// The ended facet's code runs on, but its facets stay as the operation left them. An abort is
// left out: it keeps `g`, which the facet may change before it ends.
export const endedFacetLeavesItsFacets = {
  async test(ctrl, env) {
    for (const how of ['delete', 'clone']) {
      for (const act of ['delete', 'save']) {
        for (let i = 0; i < 3; i++) {
          const name = `${how}-burst-${act}-${i}`;
          const got = await stub(env, name).endInBurst(how, act);
          await assertEnded(env, name, how, got, (reason) => ['done', reason]);
        }
      }
    }
  },
};
