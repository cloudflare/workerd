// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Streaming tail worker for the spans service: records the spans of each
// invocation, with their attributes. Its queueSpans test calls each
// entrypoint of spans.js through a service binding, then checks the queue
// spans each call produced: send() and sendBatch() make a queue_send span
// and metrics() a queue_metrics one, each without attributes, which is also
// opened and closed when the queue answers with an error. A call that fails
// before it makes a request makes no span.
//
// Tail events can arrive after the call that caused them has returned, and
// the streams of different invocations interleave in any order. So
// queueSpans waits for an outcome from every invocation it expects, and
// groups spans by invocation, keyed by the invocation's entrypoint (the
// spans.js export's name), in the order they opened within it.

import { env } from 'cloudflare:workers';
import { deepStrictEqual } from 'node:assert';

// How long queueSpans waits for the expected invocations' outcomes: they
// normally arrive within milliseconds, and a failure should be reported well
// before the test's own timeout.
const ARRIVAL_TIMEOUT_MS = 3_000;
const POLL_MS = 10;

// Entrypoint name to { spans: Map(spanId -> span), done }.
const invocations = new Map();
// Events for spans that were never seen open, which the test reports.
const orphans = [];

export default {
  tailStream(onset) {
    const name = onset.event.entrypoint ?? '<no entrypoint>';
    const topLevelSpanId = onset.event.spanId;
    const invocation = { spans: new Map(), done: false };
    invocations.set(name, invocation);
    const spanOf = (event, kind) => {
      const span = invocation.spans.get(event.spanContext.spanId);
      if (span === undefined) orphans.push({ invocation: name, kind });
      return span;
    };
    return (event) => {
      switch (event.event.type) {
        case 'spanOpen':
          invocation.spans.set(event.event.spanId, {
            name: event.event.name,
            attributes: [],
          });
          break;
        case 'attributes': {
          if (event.spanContext.spanId === topLevelSpanId) break;
          const span = spanOf(event, 'attributes');
          for (const { name, value } of event.event.info) {
            span?.attributes.push([name, value]);
          }
          break;
        }
        case 'spanClose': {
          const span = spanOf(event, 'spanClose');
          if (span !== undefined) span.closed = true;
          break;
        }
        case 'outcome':
          invocation.done = true;
          break;
      }
    };
  },
};

const QUEUE_SEND = { name: 'queue_send', attributes: [], closed: true };
const QUEUE_METRICS = { name: 'queue_metrics', attributes: [], closed: true };

const EXPECTED = {
  spanMetrics: [QUEUE_METRICS],
  spanSend: [QUEUE_SEND],
  spanSendBatch: [QUEUE_SEND],
  spanSendFailed: [QUEUE_SEND],
  spanSendBatchFailed: [QUEUE_SEND],
  spanSendInvalid: [],
};

// The service binding to each spans.js entrypoint, by entrypoint name.
const CALLS = {
  spanMetrics: () => env.SPAN_METRICS,
  spanSend: () => env.SPAN_SEND,
  spanSendBatch: () => env.SPAN_SEND_BATCH,
  spanSendFailed: () => env.SPAN_SEND_FAILED,
  spanSendBatchFailed: () => env.SPAN_SEND_BATCH_FAILED,
  spanSendInvalid: () => env.SPAN_SEND_INVALID,
};

// Waits until every name in `names` has an invocation with an outcome, or
// until the timeout, and returns the names still missing. It polls with its
// own timers, so that nothing resolves the test's promises from a tail
// event's request.
async function waitForInvocations(names) {
  const missing = () =>
    names.filter((name) => invocations.get(name)?.done !== true);
  const start = Date.now();
  while (missing().length > 0 && Date.now() - start < ARRIVAL_TIMEOUT_MS) {
    await new Promise((resolve) => setTimeout(resolve, POLL_MS));
  }
  return missing();
}

export const queueSpans = {
  async test() {
    const expected = Object.keys(EXPECTED);
    for (const name of expected) {
      const response = await CALLS[name]().fetch('http://queue-spans/');
      deepStrictEqual(await response.text(), 'ok', name);
    }
    const missing = await waitForInvocations(expected);
    if (missing.length > 0) {
      throw new Error(
        `No outcome within ${ARRIVAL_TIMEOUT_MS} ms from: ${missing.join(', ')}`
      );
    }
    const actual = {};
    for (const name of expected) {
      actual[name] = [...invocations.get(name).spans.values()].filter((s) =>
        s.name.startsWith('queue_')
      );
    }
    deepStrictEqual(actual, EXPECTED);
    deepStrictEqual(
      [...invocations.keys()].filter((name) => !expected.includes(name)),
      [],
      'unexpected invocations'
    );
    deepStrictEqual(orphans, [], 'orphans');
  },
};
