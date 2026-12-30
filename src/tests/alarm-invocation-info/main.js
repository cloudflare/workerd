// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the AlarmInvocationInfo suite. A Durable Object sets an
// alarm whose first run fails, so that it is retried once; its handler runs
// every check in checks.js on the info of each run, and records the
// failures, which each test reports for its check.

import { DurableObject, env } from 'cloudflare:workers';
import { checks } from 'checks';

export class AlarmObject extends DurableObject {
  // The failures of each check, by name, in both runs.
  #failures = new Map(checks.map((check) => [check.name, []]));
  #done = undefined;
  #scheduledTime = undefined;
  #first = undefined;
  // The number of runs so far, which tells the retry from the first run
  // whatever the handler is given.
  #runs = 0;

  // The failures of each check, once both runs are over.
  async results() {
    if (this.#done === undefined) {
      this.#done = Promise.withResolvers();
      // The input gate holds the alarm until the stored time is known.
      await this.ctx.blockConcurrencyWhile(async () => {
        await this.ctx.storage.setAlarm(Date.now());
        this.#scheduledTime = await this.ctx.storage.getAlarm();
      });
    }
    await this.#done.promise;
    return Object.fromEntries(this.#failures);
  }

  // What the rpc check sends the info to.
  accept() {}

  async alarm(info) {
    const retryCount = this.#runs++ === 0 ? 0 : 1;
    const run = {
      usingTsImpl: env.USING_TS_IMPL === true,
      scheduledTime: this.#scheduledTime,
      retryCount,
      first: this.#first,
      storage: this.ctx.storage,
      sink: env.ns.get(env.ns.idFromName('rpc-sink')),
      // ctx.storage is a C++ object, which has a tag only under
      // set_tostring_tag.
      tagged: Symbol.toStringTag in this.ctx.storage,
    };
    for (const check of checks) {
      try {
        await check(info, run);
      } catch (error) {
        this.#failures
          .get(check.name)
          .push(`retryCount ${retryCount}: ${error.stack}`);
      }
    }
    if (retryCount > 0) {
      this.#done.resolve();
      return;
    }
    this.#first = info;
    throw new Error('The first run fails, so that the alarm is retried.');
  }
}

// The names of the checks the tests below report.
const reported = [];

function reportFor(name) {
  reported.push(name);
  return {
    async test() {
      const stub = env.ns.get(env.ns.idFromName('alarm-invocation-info'));
      const failures = (await stub.results())[name];
      if (failures.length > 0) throw new Error(failures.join('\n\n'));
    },
  };
}

export const implementation = reportFor('implementation');
export const values = reportFor('values');
export const ownKeys = reportFor('ownKeys');
export const descriptors = reportFor('descriptors');
export const readOnly = reportFor('readOnly');
export const json = reportFor('json');
export const notAGlobal = reportFor('notAGlobal');
export const constructorName = reportFor('constructorName');
export const toStringTag = reportFor('toStringTag');
export const clone = reportFor('clone');
export const storage = reportFor('storage');
export const rpc = reportFor('rpc');
export const cloneWithObjectPrototype = reportFor('cloneWithObjectPrototype');

// A check added to checks.js without a test above that reports it is
// noticed here.
export const everyCheckReported = {
  test() {
    const names = checks.map((check) => check.name);
    if (names.join() !== reported.join()) {
      throw new Error(`checks ${names} but reported ${reported}`);
    }
  },
};
