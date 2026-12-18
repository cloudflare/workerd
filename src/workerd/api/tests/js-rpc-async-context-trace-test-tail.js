// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Streaming tail worker for js-rpc-async-context-trace-test.js. It records each invocation's
// spans and checks how the caller's jsRpcCall spans nest.

import assert from 'node:assert';

// invocationId -> { spans: Map(spanId -> { name, parentId, attrs }), ended }. `ended` settles once
// the invocation's tail stream delivers its outcome, the stream's last event.
const invocations = new Map();

export default {
  tailStream(onsetEvent) {
    const { promise: ended, resolve: end } = Promise.withResolvers();
    const data = { spans: new Map(), ended };
    invocations.set(onsetEvent.invocationId, data);

    return (event) => {
      const type = event.event.type;
      if (type === 'spanOpen') {
        data.spans.set(event.event.spanId, {
          name: event.event.name,
          parentId: event.spanContext.spanId,
          attrs: {},
        });
      } else if (type === 'attributes') {
        const span = data.spans.get(event.spanContext.spanId);
        if (span) {
          for (const { name, value } of event.event.info) {
            span.attrs[name] = value;
          }
        }
      } else if (type === 'outcome') {
        end();
      }
    };
  },
};

function jsRpcCalls(data) {
  return [...data.spans.entries()]
    .filter(([, span]) => span.name === 'jsRpcCall')
    .map(([spanId, span]) => ({
      spanId,
      session: data.spans.get(span.parentId),
      ...span,
    }));
}

export const test = {
  async test() {
    // Tail events can still be in flight when the caller's test() returns. Wait until every tail
    // stream has delivered its outcome, including streams that start while waiting.
    let count;
    do {
      count = invocations.size;
      await Promise.all([...invocations.values()].map((data) => data.ended));
    } while (invocations.size > count);

    // The caller is the invocation that made the outgoing call to invoke().
    const isOutgoing = (span, method) =>
      span.attrs['jsrpc.method'] === method &&
      span.attrs['jsrpc.target_kind'] === 'fetcher';
    const callerCalls = [...invocations.values()]
      .map(jsRpcCalls)
      .find((calls) => calls.some((span) => isOutgoing(span, 'invoke')));
    assert.ok(callerCalls, 'Could not find the caller invocation');

    const invoke = callerCalls.find((span) => isOutgoing(span, 'invoke'));
    const callbackDispatch = callerCalls.find(
      (span) => span.attrs['jsrpc.target_kind'] === 'transient'
    );
    const ping = callerCalls.find((span) => isOutgoing(span, 'ping'));
    assert.ok(callbackDispatch, 'Missing the dispatch of the callback');
    assert.ok(ping, 'Missing the call the callback made');

    assert.strictEqual(
      callbackDispatch.parentId,
      invoke.spanId,
      'The callback dispatch should nest under the call that passed the callback'
    );
    // An outgoing call on a service binding nests under a span for its session.
    assert.strictEqual(ping.session.name, 'jsRpcSession');
    assert.strictEqual(
      ping.session.parentId,
      callbackDispatch.spanId,
      'The call the callback made should nest under the callback dispatch'
    );
    assert.strictEqual(
      callbackDispatch.attrs['test.active_span_of'],
      'callback',
      "The callback's active span should be its dispatch"
    );
  },
};
