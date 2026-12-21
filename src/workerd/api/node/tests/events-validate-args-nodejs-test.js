// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import { strictEqual, throws } from 'node:assert';
import events, {
  EventEmitter,
  getMaxListeners,
  listenerCount,
  setMaxListeners,
} from 'node:events';

// The expected errors are the ones Node.js 24 throws.
const invalidEmitter = (received) => ({
  code: 'ERR_INVALID_ARG_TYPE',
  name: 'TypeError',
  message:
    'The "emitter" argument must be an instance of EventEmitter or ' +
    `EventTarget. Received ${received}`,
});

export const listenerCountValidatesEmitter = {
  test(ctrl, env) {
    const emitter = new EventEmitter();
    emitter.on('event', () => {});
    strictEqual(listenerCount(emitter, 'event'), 1);
    strictEqual(listenerCount(new EventTarget(), 'event'), 0);

    if (!env.validates) {
      strictEqual(listenerCount(1, 'event'), 0);
      strictEqual(EventEmitter.listenerCount({}, 'event'), 0);
      return;
    }
    throws(() => listenerCount(1, 'event'), invalidEmitter('type number (1)'));
    throws(
      () => listenerCount({}, 'event'),
      invalidEmitter('an instance of Object')
    );
  },
};

export const getMaxListenersValidatesEmitter = {
  test(ctrl, env) {
    strictEqual(
      getMaxListeners(new EventEmitter()),
      events.defaultMaxListeners
    );
    strictEqual(getMaxListeners(new EventTarget()), events.defaultMaxListeners);

    if (!env.validates) {
      strictEqual(getMaxListeners(1), events.defaultMaxListeners);
      strictEqual(getMaxListeners({}), events.defaultMaxListeners);
      return;
    }
    throws(() => getMaxListeners(1), invalidEmitter('type number (1)'));
    throws(() => getMaxListeners({}), invalidEmitter('an instance of Object'));
    throws(() => getMaxListeners(), invalidEmitter('undefined'));
  },
};

export const setMaxListenersValidatesLimit = {
  test(ctrl, env) {
    const emitter = new EventEmitter();
    if (!env.validates) {
      throws(() => setMaxListeners('x'), { code: 'ERR_OUT_OF_RANGE' });
      throws(() => emitter.setMaxListeners('x'), { code: 'ERR_OUT_OF_RANGE' });
      return;
    }
    const notNumber = {
      code: 'ERR_INVALID_ARG_TYPE',
      name: 'TypeError',
      message:
        'The "setMaxListeners" argument must be of type number. ' +
        "Received type string ('x')",
    };
    throws(() => setMaxListeners('x'), notNumber);
    throws(() => emitter.setMaxListeners('x'), notNumber);

    const negative = {
      code: 'ERR_OUT_OF_RANGE',
      name: 'RangeError',
      message:
        'The value of "setMaxListeners" is out of range. It must be >= 0. ' +
        'Received -1',
    };
    throws(() => setMaxListeners(-1), negative);
    throws(() => emitter.setMaxListeners(-1), negative);
    throws(() => emitter.setMaxListeners(NaN), {
      code: 'ERR_OUT_OF_RANGE',
      name: 'RangeError',
    });

    throws(() => setMaxListeners(5, 1), {
      code: 'ERR_INVALID_ARG_TYPE',
      name: 'TypeError',
      message:
        'The "eventTargets" argument must be an instance of EventEmitter ' +
        'or EventTarget. Received type number (1)',
    });

    // The limit was not changed by the calls that threw.
    strictEqual(emitter.getMaxListeners(), events.defaultMaxListeners);
  },
};
