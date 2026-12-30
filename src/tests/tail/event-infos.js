// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The event info of each kind of event other than fetch.

import { deepStrictEqual } from 'node:assert';
import { item, run } from 'harness';
import {
  actorValues,
  assertItem,
  exception,
  instance,
  kFrames,
  kRelayArguments,
  kTailEventInfo,
  log,
} from 'expected';

// The test that the item keyed `key`, which the trigger `trigger` makes,
// passes assertItem() with `values`.
function itemTest(trigger, key, values) {
  return {
    async test() {
      assertItem(await item(trigger, key), values);
    },
  };
}

export const jsRpcEvent = itemTest('named', 'Named rpc method', {
  entrypoint: 'Named',
  event: instance('JsRpcEventInfo', { rpcMethod: 'method' }),
});

// A handler that throws makes the outcome exception.
export const scheduledEvent = {
  async test() {
    const scheduled = (cron, scheduledTime) =>
      instance('ScheduledEventInfo', { cron, scheduledTime });
    assertItem(await item('scheduled', 'default scheduled */5 * * * *'), {
      event: scheduled('*/5 * * * *', 1000),
    });
    assertItem(await item('scheduled', 'default scheduled throw'), {
      outcome: 'exception',
      exceptions: [exception('Error', 'scheduled threw', kFrames)],
      event: scheduled('throw', 2000),
    });
  },
};

export const queueEvent = itemTest('queue', 'default queue tail-queue', {
  event: instance('QueueEventInfo', { batchSize: 2, queue: 'tail-queue' }),
});

// scheduledTime is a Date here, where the scheduled event's is a number,
// of the time the alarm was set for.
export const alarmEvent = {
  async test() {
    assertItem(await item('alarm', 'Actor alarm'), {
      ...actorValues('alarm'),
      event: instance('AlarmEventInfo', {
        scheduledTime: new Date(await run('alarm')),
      }),
    });
  },
};

// The event info's one property is named getWebSocketEvent. Its object is
// the same on every read, and like the item, read-only but configurable.
export const hibernatableWebSocketEvents = {
  async test() {
    const webSocketEvent = (className, values) =>
      instance('HibernatableWebSocketEventInfo', {
        getWebSocketEvent: instance(className, values),
      });
    const message = await item('websocket', 'Actor websocket message');
    assertItem(message, {
      ...actorValues('websocket'),
      event: webSocketEvent('Message', { webSocketEventType: 'message' }),
    });
    deepStrictEqual(message.webSocketEvent, {
      fresh: [],
      sameOnEachRead: true,
      mutation: {
        assign:
          "TypeError: Cannot assign to read only property 'webSocketEventType' " +
          "of object '#<Message>'",
        defineProperty: 'no error',
        afterDefine: 'redefined',
        deleteProperty: 'no error',
        afterDelete: undefined,
      },
    });
    assertItem(await item('websocket', 'Actor websocket close'), {
      ...actorValues('websocket'),
      event: webSocketEvent('Close', {
        wasClean: true,
        code: 1000,
        webSocketEventType: 'close',
      }),
    });
  },
};

export const onHibernateEvent = itemTest(
  'onHibernate',
  'Hibernator onHibernate',
  {
    ...actorValues('hibernate', 'Hibernator'),
    event: instance('OnHibernateEventInfo', { reason: 'inactive' }),
  }
);

// Connect and custom event infos have no properties.
export const connectEvent = itemTest('connect', 'default other', {
  event: instance('ConnectEventInfo', {}),
});

// workerd test's test event to an entrypoint other than `test`.
export const customEvent = itemTest('custom', 'custom other', {
  entrypoint: 'custom',
  event: instance('CustomEventInfo', {}),
});

// The trace of a tail Worker's own invocation: its event lists the traces
// it was given, by script name, which workerd doesn't set.
export const tailEvent = itemTest('chain', 'TailOnly tail', {
  entrypoint: 'TailOnly',
  logs: [log('log', ['tail', kRelayArguments])],
  event: kTailEventInfo,
});
