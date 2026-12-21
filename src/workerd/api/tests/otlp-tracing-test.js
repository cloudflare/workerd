// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// Tests the config's `tracing.otlp`: the spans of an invocation are POSTed to the designated
// service as an OTLP/HTTP protobuf request.
import * as assert from 'node:assert';

const SPAN_KIND_SERVER = 2;
const SPAN_KIND_CLIENT = 3;
const STATUS_CODE_ERROR = 2;

export default {
  async fetch(request, env, ctx) {
    const url = new URL(request.url);
    if (url.pathname === '/leaf') {
      return new Response('leaf');
    }
    if (url.pathname === '/throw') {
      throw new Error('handler failed');
    }
    if (url.pathname === '/record-exception') {
      ctx.tracing.enterSpan('exception-span', (span) => {
        span.recordException('message only');
        span.recordException({ code: 'ECONNRESET' });
      });
      return new Response('ok');
    }
    await ctx.tracing.enterSpan('my-span', async (span) => {
      span.setAttribute('answer', 42);
      span.setAttribute('ratio', 0.5);
      span.setAttribute('cached', false);
      span.setAttribute('tags', ['a', null, 'b']);
      span.setAttribute('flags', [true]);
      span.setAttribute('scores', [1.5, undefined]);
      span.setAttribute('none', []);
      span.setAttribute('url.full', 'https://example.com:8443/user?a=1');
      span.recordException(new Error('handled'));
      await (await env.SELF.fetch('http://traced/leaf?secret=1')).text();
    });
    return new Response('not here', { status: 503 });
  },
};

export class TestObject {
  constructor(state, env) {
    this.state = state;
    this.env = env;
  }

  async fetch() {
    await (await this.env.SELF.fetch('http://traced/leaf')).text();
    return new Response(this.state.id.toString());
  }
}

export class EphemeralObject extends TestObject {}

// The requests the collector has received, once there are at least `count` of them. Spans are
// posted after the response that ends their invocation, so the test has to wait for them.
async function collected(env, count) {
  for (;;) {
    const response = await env.COLLECTOR.fetch('http://collector/requests');
    const requests = await response.json();
    if (requests.length >= count) return requests;
    await scheduler.wait(10);
  }
}

export const test = {
  async test(ctrl, env) {
    const response = await env.SELF.fetch('http://traced/outer?x=1');
    assert.strictEqual(response.status, 503);
    await response.text();

    // One request per invocation: the nested /leaf invocation finishes first.
    const requests = await collected(env, 2);
    assert.strictEqual(requests.length, 2);
    const [leaf, outer] = requests;
    for (const request of requests) {
      assert.strictEqual(request.contentType, 'application/x-protobuf');
      for (const span of request.spans) {
        assert.strictEqual(span.flags & 1, 1);
        assert.strictEqual(
          span.attributes['cloudflare.durable_object.id'],
          undefined
        );
      }
      assert.deepStrictEqual(request.resource, {
        'service.name': 'traced',
        'telemetry.sdk.name': 'workers-runtime',
        'telemetry.sdk.language': 'js',
      });
    }

    assert.deepStrictEqual(
      outer.spans.map((span) => span.name),
      ['fetch', 'my-span', 'GET']
    );
    const [fetch, mySpan, root] = outer.spans;

    // The root describes the invocation. A 5xx response makes it an error.
    assert.strictEqual(root.kind, SPAN_KIND_SERVER);
    assert.strictEqual(root.parentSpanId, undefined);
    assert.strictEqual(root.attributes['faas.trigger'], 'http');
    assert.strictEqual(root.attributes['http.request.method'], 'GET');
    assert.strictEqual(root.attributes['url.full'], 'http://traced/outer?x=1');
    assert.strictEqual(root.attributes['url.scheme'], 'http');
    assert.strictEqual(root.attributes['url.path'], '/outer');
    assert.strictEqual(root.attributes['url.query'], 'x=1');
    assert.strictEqual(root.attributes['server.address'], 'traced');
    assert.strictEqual(root.attributes['server.port'], undefined);
    assert.strictEqual(root.attributes['network.protocol.name'], 'http');
    assert.strictEqual(root.attributes['http.response.status_code'], 503);
    assert.strictEqual(root.attributes['cloudflare.outcome'], 'ok');
    assert.strictEqual(
      root.attributes['cloudflare.invocation.sequence.number'],
      1
    );
    assert.deepStrictEqual(root.status, {
      code: STATUS_CODE_ERROR,
      message: '',
    });
    assert.strictEqual(root.attributes['error.type'], '503');

    // A span the worker opened, with each kind of attribute value.
    assert.strictEqual(mySpan.parentSpanId, root.spanId);
    assert.strictEqual(mySpan.traceId, root.traceId);
    assert.strictEqual(mySpan.attributes.answer, 42);
    assert.strictEqual(mySpan.attributes.ratio, 0.5);
    assert.strictEqual(mySpan.attributes.cached, false);
    assert.deepStrictEqual(mySpan.attributes.tags, ['a', null, 'b']);
    assert.deepStrictEqual(mySpan.attributes.flags, [true]);
    assert.deepStrictEqual(mySpan.attributes.scores, [1.5, null]);
    assert.deepStrictEqual(mySpan.attributes.none, []);
    // It has the URL attributes the worker set and no others.
    assert.strictEqual(
      mySpan.attributes['url.full'],
      'https://example.com:8443/user?a=1'
    );
    for (const key of [
      'url.scheme',
      'url.path',
      'url.query',
      'server.address',
      'server.port',
      'network.protocol.name',
    ]) {
      assert.strictEqual(mySpan.attributes[key], undefined, key);
    }
    // Recording an exception adds an event without changing an UNSET span status.
    assert.strictEqual(mySpan.status, undefined);
    assert.deepStrictEqual(
      mySpan.events.map((event) => event.name),
      ['exception']
    );
    assert.strictEqual(mySpan.events[0].attributes['exception.type'], 'Error');
    assert.strictEqual(
      mySpan.events[0].attributes['exception.message'],
      'handled'
    );

    // The subrequest made inside it.
    assert.strictEqual(fetch.kind, SPAN_KIND_CLIENT);
    assert.strictEqual(fetch.parentSpanId, mySpan.spanId);
    assert.strictEqual(
      fetch.attributes['url.full'],
      'http://traced/leaf?secret=1'
    );
    assert.strictEqual(fetch.attributes['url.scheme'], 'http');
    assert.strictEqual(fetch.attributes['server.address'], 'traced');
    assert.strictEqual(fetch.attributes['server.port'], undefined);
    assert.strictEqual(fetch.attributes['url.path'], '/leaf');
    assert.strictEqual(fetch.attributes['url.query'], 'secret=1');
    assert.strictEqual(fetch.attributes['network.protocol.name'], 'http');

    // The invocation the subrequest started continues the trace under the fetch span.
    assert.deepStrictEqual(
      leaf.spans.map((span) => span.name),
      ['GET']
    );
    assert.strictEqual(leaf.spans[0].traceId, root.traceId);
    assert.strictEqual(leaf.spans[0].parentSpanId, fetch.spanId);
    assert.strictEqual(leaf.spans[0].status, undefined);

    // An uncaught exception is recorded on the root and derives an error status from the outcome.
    await assert.rejects(env.SELF.fetch('http://traced/throw'));
    const [, , thrown] = await collected(env, 3);
    assert.deepStrictEqual(
      thrown.spans.map((span) => span.name),
      ['GET']
    );
    const [thrownRoot] = thrown.spans;
    assert.strictEqual(
      thrownRoot.attributes['cloudflare.outcome'],
      'exception'
    );
    assert.strictEqual(thrownRoot.attributes['error.type'], 'exception');
    assert.deepStrictEqual(thrownRoot.status, {
      code: STATUS_CODE_ERROR,
      message: '',
    });
    assert.deepStrictEqual(
      thrownRoot.events.map((event) => event.name),
      ['exception']
    );
    const { attributes } = thrownRoot.events[0];
    assert.strictEqual(attributes['exception.type'], 'Error');
    assert.strictEqual(attributes['exception.message'], 'handler failed');
    assert.match(attributes['exception.stacktrace'], /at Object\.fetch/);

    // Durable and ephemeral namespaces use different actor ID representations. Both attach the
    // ID to the invocation and its children, without leaking it into a stateless subrequest.
    let count = 3;
    for (const [namespace, id, className] of [
      [env.OBJECTS, env.OBJECTS.idFromName('otlp'), 'TestObject'],
      [env.EPHEMERAL_OBJECTS, 'local-otlp', 'EphemeralObject'],
    ]) {
      const response = await namespace.get(id).fetch('http://object/');
      assert.strictEqual(await response.text(), id.toString());
      count += 2;
      const requests = (await collected(env, count)).slice(count - 2);
      assert.strictEqual(requests.length, 2);
      const object = requests.find(
        (request) => request.resource['cloudflare.entrypoint'] === className
      );
      assert.ok(object);
      assert.deepStrictEqual(
        object.spans.map((span) => span.name),
        ['fetch', 'GET']
      );
      const [child, root] = object.spans;
      assert.strictEqual(root.kind, SPAN_KIND_SERVER);
      assert.strictEqual(child.kind, SPAN_KIND_CLIENT);
      assert.strictEqual(child.parentSpanId, root.spanId);
      for (const span of object.spans) {
        assert.strictEqual(
          span.attributes['cloudflare.durable_object.id'],
          id.toString()
        );
      }
      const leaf = requests.find((request) => request !== object);
      assert.strictEqual(leaf.spans[0].parentSpanId, child.spanId);
      for (const span of leaf.spans) {
        assert.strictEqual(
          span.attributes['cloudflare.durable_object.id'],
          undefined
        );
      }
    }

    // Empty exception fields are omitted from exception event attributes.
    const exceptionResponse = await env.SELF.fetch(
      'http://traced/record-exception'
    );
    assert.strictEqual(exceptionResponse.status, 200);
    await exceptionResponse.text();
    count += 1;
    const exceptionRequest = (await collected(env, count)).at(-1);
    const exceptionSpan = exceptionRequest.spans.find(
      (span) => span.name === 'exception-span'
    );
    assert.ok(exceptionSpan);
    assert.deepStrictEqual(
      exceptionSpan.events.map((event) => event.name),
      ['exception', 'exception']
    );
    assert.deepStrictEqual(exceptionSpan.events[0].attributes, {
      'exception.message': 'message only',
    });
    // `code` is not exported yet, so neither exception.type nor exception.message is emitted.
    assert.deepStrictEqual(exceptionSpan.events[1].attributes, {});
  },
};
