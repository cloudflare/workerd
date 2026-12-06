// Copyright (c) 2025 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import { strictEqual } from 'node:assert';
import { EventEmitter } from 'node:events';

// Ported from Node.js test/parallel/test-events-listener-count-with-listener.js
export const listenerCountWithListener = {
  test() {
    const EE = new EventEmitter();
    const handler = () => {};
    const anotherHandler = () => {};

    const check = (event, total, forHandler, forAnother) => {
      strictEqual(EE.listenerCount(event), total);
      strictEqual(EE.listenerCount(event, handler), forHandler);
      strictEqual(EE.listenerCount(event, anotherHandler), forAnother);
    };

    check('event', 0, 0, 0);

    // A once() wrapper matches the original listener.
    EE.once('event', handler);
    check('event', 1, 1, 0);

    EE.removeAllListeners('event');
    check('event', 0, 0, 0);

    EE.on('event', handler);
    check('event', 1, 1, 0);

    EE.once('event', anotherHandler);
    check('event', 2, 1, 1);
    check('another-event', 0, 0, 0);

    // The same listener registered twice is counted twice.
    EE.once('event', handler);
    check('event', 3, 2, 1);

    EE.emit('event');
    check('event', 1, 1, 0);

    EE.emit('event');
    check('event', 1, 1, 0);

    EE.off('event', handler);
    check('event', 0, 0, 0);
  },
};

export const listenerCountNullishListener = {
  test() {
    const EE = new EventEmitter();
    const handler = () => {};
    EE.on('event', handler);
    EE.on('event', () => {});
    // A nullish listener means no filter.
    strictEqual(EE.listenerCount('event', undefined), 2);
    strictEqual(EE.listenerCount('event', null), 2);
  },
};
