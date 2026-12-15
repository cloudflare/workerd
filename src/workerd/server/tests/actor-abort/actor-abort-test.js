// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Durable Objects that abort or delete every object, themselves included, from their own code:
// inside and after a blockConcurrencyWhile() that never ends, in their constructor, in alarm(), in
// a timer and in a facet. The process survives each, the object's stubs fail, what it wrote but
// had not committed is lost, a delete leaves nothing it had committed, and a new object runs.
// Another object that the abort reaches fails the call it has in flight. The aborted object's code
// runs on until the abort ends, but its facets can no longer be deleted, cloned or started.
import assert from 'node:assert';
import unsafe from 'workerd:unsafe';
import { DurableObject } from 'cloudflare:workers';

const ABORTED = 'Application called abortAllDurableObjects().';
const DELETED = 'Application called deleteAllDurableObjects().';

const never = () => new Promise(() => {});

// Set by the alarm that aborts its own object, as it starts.
let alarmRan = false;

// What an object's facets did as it used them after aborting itself (`abortAllThenUseFacets`).
let usedAfterAbort = null;

// The message `fn` throws, or 'ran'.
function attempt(fn) {
  try {
    fn();
    return 'ran';
  } catch (e) {
    return e.message;
  }
}

export class Facet extends DurableObject {
  async abortAll() {
    await unsafe.abortAllDurableObjects();
    return 'returned';
  }

  async commit() {
    await this.ctx.storage.put('facet', true);
  }

  async deleteAll() {
    await this.ctx.storage.put('other', true);
    await unsafe.deleteAllDurableObjects();
    return 'returned';
  }

  async kept() {
    return (await this.ctx.storage.get('facet')) ?? false;
  }
}

export class Aborter extends DurableObject {
  constructor(ctx, env) {
    super(ctx, env);
    switch (ctx.id.name) {
      case 'constructor':
        void unsafe.abortAllDurableObjects();
        break;
      case 'constructor-bcw':
        void ctx.blockConcurrencyWhile(async () => {
          await unsafe.abortAllDurableObjects();
          await never();
        });
        break;
    }
  }

  async abortAll() {
    await unsafe.abortAllDurableObjects();
    return 'returned';
  }

  // Has another object abort every object, this one included, as this one waits for it.
  async callAbortAll() {
    return await this.env.ABORTER.getByName('callee').abortAll();
  }

  // Writes before and after its abort, in the same turn, and after it.
  async abortAllThenWrite() {
    const sql = this.ctx.storage.sql;
    sql.exec('CREATE TABLE IF NOT EXISTS t (x)');
    sql.exec('INSERT INTO t VALUES (1)');
    const aborted = unsafe.abortAllDurableObjects();
    try {
      sql.exec('INSERT INTO t VALUES (2)');
    } catch {
      // The object's storage ended with it.
    }
    await aborted;
    try {
      await this.ctx.storage.put('late', true);
    } catch {
      // The object's storage ended with it.
    }
    return 'returned';
  }

  late() {
    const sql = this.ctx.storage.sql;
    sql.exec('CREATE TABLE IF NOT EXISTS t (x)');
    return {
      rows: sql.exec('SELECT x FROM t').toArray().length,
      late: this.ctx.storage.kv.get('late') ?? false,
    };
  }

  async commit() {
    await this.ctx.storage.put('kept', true);
  }

  // Deletes every object while a write of this one is not committed yet.
  async deleteAll() {
    await this.ctx.storage.put('other', true);
    await unsafe.deleteAllDurableObjects();
    return 'returned';
  }

  facet(name = 'facet') {
    return this.ctx.facets.get(name, () => ({
      class: this.ctx.exports.Facet,
    }));
  }

  // Aborts every object, this one included, then deletes, clones and starts facets in the same
  // turn, before its abort ends.
  async abortAllThenUseFacets() {
    await this.facet().commit();
    void unsafe.abortAllDurableObjects();
    usedAfterAbort = {
      delete: attempt(() => this.ctx.facets.delete('facet')),
      clone: attempt(() => this.ctx.facets.clone('facet', 'copy')),
    };
    void outcome(this.facet('new').commit()).then((started) => {
      usedAfterAbort.started = started;
    });
    return 'returned';
  }

  async facetKeptIn(name) {
    return await this.facet(name).kept();
  }

  async facetAbortAll() {
    return await this.facet().abortAll();
  }

  async facetCommit() {
    await this.facet().commit();
  }

  async facetDeleteAll() {
    return await this.facet().deleteAll();
  }

  async facetKept() {
    return await this.facet().kept();
  }

  async abortAllInBcw(awaitAbort) {
    await this.ctx.blockConcurrencyWhile(async () => {
      if (awaitAbort) await unsafe.abortAllDurableObjects();
      else void unsafe.abortAllDurableObjects();
      await never();
    });
  }

  async abortAllAfterBcw() {
    void this.ctx.blockConcurrencyWhile(never);
    await unsafe.abortAllDurableObjects();
  }

  async abortAllFromTimerInBcw() {
    await this.ctx.blockConcurrencyWhile(async () => {
      setTimeout(() => void unsafe.abortAllDurableObjects(), 10);
      await never();
    });
  }

  // Starts a blockConcurrencyWhile() that never ends, which holds back every later call.
  startBlocking() {
    void this.ctx.blockConcurrencyWhile(never);
  }

  async setAlarmIn(ms) {
    await this.ctx.storage.setAlarm(Date.now() + ms);
  }

  async alarm() {
    if (this.ctx.id.name === 'alarm-delete') {
      await this.ctx.storage.put('other', true);
      await unsafe.deleteAllDurableObjects();
      return;
    }
    if (alarmRan) return;
    alarmRan = true;
    void this.ctx.blockConcurrencyWhile(never);
    await unsafe.abortAllDurableObjects();
  }

  async kept() {
    return (await this.ctx.storage.get('kept')) ?? false;
  }

  waitForAbort() {
    return never();
  }

  // Waits for an abort that a later event of this object asks for, until a deadline: a timer
  // that keeps the object from looking hung while nothing else is pending.
  async waitForLaterAbort() {
    await scheduler.wait(10_000);
    return 'not aborted';
  }

  ping() {
    return 'pong';
  }
}

// The outcome of `promise`: its value, or the message of its error.
async function outcome(promise) {
  try {
    return await promise;
  } catch (e) {
    return e.message;
  }
}

function stub(env, name) {
  return env.ABORTER.get(env.ABORTER.idFromName(name));
}

// A new object runs, so the process survived.
async function assertServes(env, name) {
  assert.strictEqual(await stub(env, `${name}-after`).ping(), 'pong');
}

export const abortedFromAnotherRequest = {
  async test(ctrl, env) {
    const other = stub(env, 'other');
    await other.startBlocking();
    const pending = outcome(other.ping());
    await unsafe.abortAllDurableObjects();
    assert.strictEqual(await pending, ABORTED);
    await assertServes(env, 'other');
  },
};

// An object that another one aborts fails the call it has in flight.
export const abortedFromAnotherObject = {
  async test(ctrl, env) {
    const bystander = stub(env, 'bystander');
    const blocked = outcome(bystander.waitForAbort());
    // Calls arrive in order: the first one is in flight.
    await bystander.ping();
    assert.ok(
      ['returned', ABORTED].includes(
        await outcome(stub(env, 'aborts-others').abortAll())
      )
    );
    assert.strictEqual(await blocked, ABORTED);
    await assertServes(env, 'bystander');
  },
};

export const abortsItself = {
  async test(ctrl, env) {
    const aborter = stub(env, 'self');
    assert.ok(
      ['returned', ABORTED].includes(await outcome(aborter.abortAll()))
    );
    // Its stubs fail at once.
    await assert.rejects(aborter.ping(), { message: ABORTED });
    await assertServes(env, 'self');
  },
};

export const writesAroundItsAbortAreLost = {
  async test(ctrl, env) {
    await outcome(stub(env, 'late').abortAllThenWrite());
    assert.deepStrictEqual(await stub(env, 'late').late(), {
      rows: 0,
      late: false,
    });
  },
};

// What it committed goes, though a write of its own is not committed yet.
export const deletesItself = {
  async test(ctrl, env) {
    const deleter = stub(env, 'delete');
    await deleter.commit();
    assert.strictEqual(await deleter.kept(), true);
    assert.ok(
      ['returned', DELETED].includes(await outcome(deleter.deleteAll()))
    );
    await assert.rejects(deleter.ping(), { message: DELETED });
    assert.strictEqual(await stub(env, 'delete').kept(), false);
    await assertServes(env, 'delete');
  },
};

export const abortsItsCaller = {
  async test(ctrl, env) {
    assert.ok(
      ['returned', ABORTED].includes(
        await outcome(stub(env, 'caller').callAbortAll())
      )
    );
    await assertServes(env, 'caller');
  },
};

export const abortsItselfFromAFacet = {
  async test(ctrl, env) {
    const outcomes = ['returned', ABORTED];
    assert.ok(
      outcomes.includes(await outcome(stub(env, 'facet').facetAbortAll()))
    );
    await assertServes(env, 'facet');
  },
};

export const deletesItselfFromAFacet = {
  async test(ctrl, env) {
    const parent = stub(env, 'facet-delete');
    await parent.commit();
    await parent.facetCommit();
    assert.strictEqual(await parent.facetKept(), true);
    const outcomes = ['returned', DELETED, 'Facet was deleted.'];
    assert.ok(outcomes.includes(await outcome(parent.facetDeleteAll())));
    const after = stub(env, 'facet-delete');
    assert.strictEqual(await after.kept(), false);
    assert.strictEqual(await after.facetKept(), false);
    await assertServes(env, 'facet-delete');
  },
};

// The code of an aborted object runs on until its abort ends, but its facets fail.
export const usesFacetsAfterItsAbort = {
  async test(ctrl, env) {
    assert.ok(
      ['returned', ABORTED].includes(
        await outcome(stub(env, 'facet-use').abortAllThenUseFacets())
      )
    );
    assert.deepStrictEqual(usedAfterAbort, {
      delete: ABORTED,
      clone: ABORTED,
      started: ABORTED,
    });
    const after = stub(env, 'facet-use');
    assert.strictEqual(await after.facetKeptIn('facet'), true);
    assert.strictEqual(await after.facetKeptIn('copy'), false);
    assert.strictEqual(await after.facetKeptIn('new'), false);
  },
};

export const abortsItselfInBcw = {
  async test(ctrl, env) {
    assert.strictEqual(
      await outcome(stub(env, 'bcw-awaited').abortAllInBcw(true)),
      ABORTED
    );
    assert.strictEqual(
      await outcome(stub(env, 'bcw').abortAllInBcw(false)),
      ABORTED
    );
    await assertServes(env, 'bcw');
  },
};

export const abortsItselfAfterBcw = {
  async test(ctrl, env) {
    assert.strictEqual(
      await outcome(stub(env, 'after-bcw').abortAllAfterBcw()),
      ABORTED
    );
    await assertServes(env, 'after-bcw');
  },
};

export const abortsItselfFromTimerInBcw = {
  async test(ctrl, env) {
    assert.strictEqual(
      await outcome(stub(env, 'timer').abortAllFromTimerInBcw()),
      ABORTED
    );
    await assertServes(env, 'timer');
  },
};

export const abortsItselfInConstructor = {
  async test(ctrl, env) {
    assert.ok(
      ['pong', ABORTED].includes(await outcome(stub(env, 'constructor').ping()))
    );
    assert.strictEqual(
      await outcome(stub(env, 'constructor-bcw').ping()),
      ABORTED
    );
    await assertServes(env, 'constructor');
  },
};

export const abortsItselfInAlarm = {
  async test(ctrl, env) {
    // A call that waits on the object from before the alarm is set fails once the alarm
    // aborted it. The alarm may abort the object before setAlarmIn() replies.
    const object = stub(env, 'alarm');
    const aborted = outcome(object.waitForLaterAbort());
    assert.ok(
      [undefined, ABORTED].includes(await outcome(object.setAlarmIn(10)))
    );
    assert.strictEqual(await aborted, ABORTED);
    await assertServes(env, 'alarm');
  },
};

export const deletesItselfInAlarm = {
  async test(ctrl, env) {
    const object = stub(env, 'alarm-delete');
    await object.commit();
    assert.strictEqual(await object.kept(), true);
    const deleted = outcome(object.waitForLaterAbort());
    assert.ok(
      [undefined, DELETED].includes(await outcome(object.setAlarmIn(10)))
    );
    assert.strictEqual(await deleted, DELETED);
    assert.strictEqual(await stub(env, 'alarm-delete').kept(), false);
    await assertServes(env, 'alarm-delete');
  },
};
