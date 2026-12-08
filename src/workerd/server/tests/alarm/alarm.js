// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// An actor that sets an alarm and waits for its handler to run.
export class AlarmObject {
  constructor(state) {
    this.state = state;
  }

  async fetch() {
    const { promise, resolve } = Promise.withResolvers();
    this.ran = resolve;
    await this.state.storage.setAlarm(Date.now() + 50);
    await promise;
    return new Response('OK');
  }

  async alarm() {
    this.ran();
  }
}

export default {
  async test(ctrl, env) {
    const stub = env.ns.get(env.ns.idFromName('alarm'));
    const response = await stub.fetch('http://alarm/');
    if ((await response.text()) !== 'OK') {
      throw new Error('the alarm did not run');
    }
  },
};
