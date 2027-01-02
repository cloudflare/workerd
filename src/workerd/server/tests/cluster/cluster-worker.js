// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Test worker for the cluster integration test. Exposes a Counter Durable Object
// and a top-level fetch() that routes requests to the DO by name. Requests that
// fail are reported as JSON `{ error }` with status 500 rather than letting the
// exception propagate, so the test can assert on the message.
//
// The DO supports the following request paths:
//   /increment       Increments and returns the current counter value.
//   /get             Returns the current counter value without incrementing it,
//                    along with `restores`, the number of times this DO's
//                    [restore]() method has run.
//   /identity        Returns information identifying this instance (NODE_ID env)
//                    along with the DO id, so the test can verify which instance
//                    served the request.
//   /store-stub      Stores a stub to the DO named by the `target` query param in
//                    this DO's storage, then reads it back without calling it.
//                    Returns the target's id.
//   /call-stored-stub
//                    Loads the stub stored by /store-stub and calls /get on it.
//                    Returns the target's response.
//   /hold-stub       Obtains a stub to the DO named by the `target` query param,
//                    calls /identity on it, and keeps the stub on this instance
//                    for as long as this instance lives. (A stub is owned by the
//                    request context that created it, so a module-level variable
//                    would not keep it alive past the request; an instance field
//                    of a long-lived DO does.) Returns the target's response.
//   /call-held-stub  Calls /identity on the stub kept by /hold-stub for the DO
//                    named by the `target` query param, or the path given by
//                    `path`, or with `rpc` set its identity() method. Returns
//                    the target's response. A failure is reported with the
//                    error's `retryable`.
//   /hold-stubs      Like /hold-stub, `n` stubs at once, each to the DO named
//                    by `target`, kept for /call-stub-n. Returns the node each
//                    reached.
//   /call-stub-n     Calls /identity, or the path given by `path`, on the stub
//                    /hold-stubs keeps at index `i`. Returns the target's
//                    response, or `{ error }` with status 500.
//   /hold            Waits one second before responding, so that the test can
//                    break the DO while this request is still in flight.
//   /hold-increment  Waits `ms` (default 1000), then increments.
//   /holding         Returns the combined count of waiting /hold-increment
//                    requests and running /chain requests.
//   /chain?targets=T Waits `ms` (default 0) and, if `wait` and `gate` are set,
//                    waits on `/gate-wait?tag=<wait>` of the DO named `gate`,
//                    then sends /chain with the rest of the DO names `targets`
//                    lists, separated by commas, to the first, then
//                    increments: a call through other DOs, or itself, back to
//                    it. A target `name:ms` waits `ms` there, and `name:wait`
//                    waits on `gate` under `name`.
//   /gate-wait?tag=T Records `tag` and waits until `/gate-open` runs on this
//                    DO.
//   /gate-status     Returns the tags that have reached `/gate-wait`.
//   /gate-open       Releases all current and future `/gate-wait` calls.
//   /poke?target=T   Calls /increment on the DO named `target`, `parallel` calls
//                    at once (default 1), until `ms` (default 1000) have passed.
//                    Returns each call's `{ status, nodeId, count }`, or
//                    `{ error }` for one that threw.
//   /break           Aborts the DO via ctx.abort(). The request fails.
//   /set-alarm       Sets the DO's alarm `ms` (default 60000) from now.
//   /alarms          Returns `fired`, the NODE_ID of each instance that ran the
//                    DO's alarm, in order.
//   /facet-get?path=P
//                    Returns the counter of the Tally facet at P (0 if unset).
//   /facet-add?path=P
//                    Increments the counter of the Tally facet at P, names
//                    separated by commas, creating the facets on the way.
//   /facet-delete?path=P
//                    Deletes the facet at P with its descendants.
//   /facet-clone?src=S&dst=D
//                    Clones facet S onto facet D.
//   /facet-invalid   Calls a Tally facet with the `facet` query param (default
//                    empty string), catches any error, and returns `{ nonce,
//                    error }` along with `nodeId` and `id`.
//   /nonce           Returns this DO instance's in-memory `nonce` along with
//                    `nodeId` and `id`.
//   /arm-constructor-failure
//                    Sets a storage flag that makes the *next* instantiation of
//                    this DO throw from its constructor (the flag is cleared and
//                    committed before throwing, so the instantiation after that
//                    succeeds), then aborts the DO so that the next request
//                    re-instantiates it.
//
// Persistent-stub paths. Kind `rpc` names a CounterAdder RpcTarget, vended by
// the DO given by the `target` query param via its [restore]() method, that
// mutates the target's counter:
//   /vend-stub?kind=K&target=T
//                    Asks the target (over RPC) to vend a persistent stub of the
//                    given kind, stores it in this DO's storage under `kind`, and
//                    reads it back without calling it.
//   /use-stub?kind=K[&amount=N]
//                    Loads the stub stored by /vend-stub and calls add(amount)
//                    on it. Returns the result.
//   /vend-to-consumer
//                    Vends an `rpc` stub of *this* DO and hands it, via props,
//                    to a Consumer entrypoint in the same process, which keeps
//                    only the stub's channel (props carry no live capability).
//                    The Consumer waits until DO "sink" has its `go` flag set,
//                    then calls the stub and records the result in "sink".
//   /set-go          Sets this DO's `go` flag (read by Consumer via /get).
//   /record?value=V  Stores V (JSON) as this DO's `recorded` value.
//
// The top-level fetch() additionally honors a `delay` query parameter (ms): it
// waits that long *before* calling the DO. This lets a test put a request in
// flight on a node and SIGTERM that node while the request has not yet routed
// to the DO's leader. With `stream` set, it calls the DO with a POST whose body
// is a stream, which the stub cannot send again: the call is not retried.
// `maxRetries` and `retryTimeoutMs` set the stub's retry options of those
// names.
//
// Its /rpc-identity calls the DO's identity() method over JS RPC rather than
// fetch(). A failure is reported with the error's `retryable`.
//
// Paths under /on-hibernate/ go to the worker in cluster-on-hibernate-worker.js.

import {
  DurableObject,
  RpcTarget,
  WorkerEntrypoint,
  restore,
} from 'cloudflare:workers';

export default {
  // cluster-cron.wd-test's trigger: each occurrence logged by the node
  // that runs it, its schedule's leader.
  scheduled(controller) {
    console.error(`TICK ${controller.scheduledTime}`);
  },

  async fetch(request, env) {
    const url = new URL(request.url);
    if (url.pathname === '/cron-clock') {
      return env.CRON.fetch(`http://cron/clock${url.search}`, {
        method: 'POST',
      });
    }
    if (url.pathname.startsWith('/on-hibernate/')) {
      return env.ON_HIBERNATE.fetch(request);
    }

    // One turn of the node's event loop, as long as the caller makes it:
    // JavaScript that yields to nothing for `n` million iterations. `took` is
    // how long the turn took by the node's clock, which a Worker reads anew
    // only once it awaits something: from the request's start to the timer's.
    if (url.pathname === '/spin') {
      const start = Date.now();
      const n = Number(url.searchParams.get('n'));
      let sum = 0;
      for (let i = 0; i < n; i++) {
        for (let j = 0; j < 1_000_000; j++) {
          sum = (sum * 31 + j) | 0;
        }
      }
      await scheduler.wait(1);
      return Response.json({ sum, took: Date.now() - start });
    }

    // A turn of the node's event loop that never ends.
    if (url.pathname === '/wedge') {
      let sum = 0;
      for (;;) {
        sum = (sum * 31 + 1) | 0;
      }
    }

    if (url.pathname.startsWith('/kv/')) {
      if (url.pathname === '/kv/clock' || url.pathname === '/kv/gc') {
        const r = await env.KV_WORKER.fetch(
          `http://kv${url.pathname.slice(3)}${url.search}`,
          { method: 'POST' }
        );
        return Response.json({}, { status: r.status });
      }
      return kv(url, env.KV);
    }
    if (url.pathname.startsWith('/r2/')) return r2(url, env.R2);

    // The DO name to act on is given via the `name` query parameter (defaults
    // to "default"). All instances using the same name will route to the same
    // DO id. With `lone` set the name ends with a lone surrogate, which a URL
    // cannot carry.
    const name =
      (url.searchParams.get('name') ?? 'default') +
      (url.searchParams.has('lone') ? '\uD800' : '');

    // Synthesize a stub URL for the DO.
    const id = env.COUNTER.idFromName(name);
    let options;
    for (const [param, option] of [
      ['maxRetries', 'maxRetries'],
      ['retryTimeoutMs', 'timeoutMs'],
    ]) {
      const value = url.searchParams.get(param);
      if (value !== null) {
        options ??= { retry: {} };
        options.retry[option] = Number(value);
      }
    }
    const stub = env.COUNTER.get(id, options);

    const delay = url.searchParams.get('delay');
    if (delay !== null) {
      await scheduler.wait(Number(delay));
    }

    if (url.pathname === '/evict') {
      try {
        const { default: unsafe } = await import('workerd:unsafe');
        await unsafe.evict(stub, { webSockets: 'close' });
        return Response.json({ evicted: true });
      } catch (err) {
        return Response.json({ error: String(err) }, { status: 500 });
      }
    }

    if (url.pathname === '/delete-all') {
      try {
        const { default: unsafe } = await import('workerd:unsafe');
        await unsafe.deleteAllDurableObjects();
        return Response.json({ deleted: true });
      } catch (err) {
        return Response.json({ error: String(err) }, { status: 500 });
      }
    }

    if (url.pathname === '/rpc-identity') {
      try {
        return Response.json(await stub.identity());
      } catch (err) {
        return Response.json(
          { error: String(err), retryable: err.retryable },
          { status: 500 }
        );
      }
    }

    // Forward to the DO with the same path and query.
    const forwardUrl = new URL(url.pathname + url.search, 'http://do/');
    const init = url.searchParams.has('stream')
      ? { method: 'POST', body: new Blob(['streamed']).stream() }
      : { method: request.method, headers: request.headers };
    try {
      return await stub.fetch(forwardUrl.toString(), init);
    } catch (err) {
      return Response.json({ error: String(err) }, { status: 500 });
    }
  },
};

// The KV binding, by query parameters: /kv/put?key=K&value=V (or &size=N
// for N 'x's)[&metadata=JSON]
// [&ttl=S], /kv/get?key=K[&cacheTtl=S], /kv/delete?key=K and /kv/list?prefix=P[&limit=N]
// [&cursor=C]. Answers JSON.
async function kv(url, ns) {
  const q = Object.fromEntries(url.searchParams);
  switch (url.pathname) {
    case '/kv/put': {
      const options = {};
      if (q.metadata) options.metadata = JSON.parse(q.metadata);
      if (q.ttl) options.expirationTtl = Number(q.ttl);
      const value = q.size ? 'x'.repeat(Number(q.size)) : q.value;
      await ns.put(q.key, value, options);
      return Response.json({});
    }
    case '/kv/get': {
      const options = q.cacheTtl ? { cacheTtl: Number(q.cacheTtl) } : {};
      return Response.json(await ns.getWithMetadata(q.key, options));
    }
    case '/kv/delete':
      await ns.delete(q.key);
      return Response.json({});
    case '/kv/list': {
      const options = { prefix: q.prefix, cursor: q.cursor };
      if (q.limit) options.limit = Number(q.limit);
      return Response.json(await ns.list(options));
    }
  }
  return Response.json({ error: 'no such path' }, { status: 404 });
}

// The R2 binding, by query parameters: /r2/put?key=K&size=N[&meta=M] (N
// bytes, each its index mod 251, with M bytes of customMetadata), /r2/get?key=K[&offset=O&length=L] (answers the bytes'
// length and whether they are right), /r2/list?prefix=P, /r2/delete?key=K,
// and a multipart upload's /r2/create?key=K, /r2/part?key=K&upload=U&n=N
// &size=S and /r2/complete?key=K&upload=U&parts=JSON. Answers JSON.
async function r2(url, bucket) {
  const q = Object.fromEntries(url.searchParams);
  // Built and compared with native copies and hashes: a loop over each
  // byte of a multipart object holds the node's thread for seconds in
  // debug builds, past its lease.
  const bytes = (size, from = 0) => {
    const out = new Uint8Array(size);
    for (let i = 0; i < Math.min(size, 251); i++) out[i] = (from + i) % 251;
    for (let n = 251; n < size; n *= 2) out.copyWithin(n, 0, n);
    return out;
  };
  const digest = async (b) =>
    new Uint8Array(await crypto.subtle.digest('SHA-256', b)).join();
  switch (url.pathname) {
    case '/r2/put': {
      const customMetadata = { m: 'x'.repeat(Number(q.meta ?? 0)) };
      try {
        const put = await bucket.put(q.key, bytes(Number(q.size)), {
          customMetadata,
        });
        return Response.json({ etag: put.etag });
      } catch (e) {
        return Response.json({ error: e.message }, { status: 400 });
      }
    }
    case '/r2/get': {
      const range = q.length
        ? { offset: Number(q.offset), length: Number(q.length) }
        : undefined;
      const got = await bucket.get(q.key, { range });
      if (got === null) return Response.json(null);
      const value = new Uint8Array(await got.arrayBuffer());
      const want = bytes(value.length, Number(q.offset ?? 0));
      const right = (await digest(value)) === (await digest(want));
      return Response.json({ size: got.size, length: value.length, right });
    }
    case '/r2/list': {
      // Keys, each listed with the version a head answers.
      const listed = await bucket.list({ prefix: q.prefix });
      for (const o of listed.objects) {
        const head = await bucket.head(o.key);
        if (head.version !== o.version) return Response.json({ o, head });
      }
      return Response.json(listed.objects.map((o) => o.key));
    }
    case '/r2/delete':
      await bucket.delete(q.key);
      return Response.json({});
    case '/r2/create': {
      const upload = await bucket.createMultipartUpload(q.key);
      return Response.json({ upload: upload.uploadId });
    }
    case '/r2/part': {
      const upload = bucket.resumeMultipartUpload(q.key, q.upload);
      const size = Number(q.size);
      const n = Number(q.n);
      return Response.json(
        await upload.uploadPart(n, bytes(size, (n - 1) * size))
      );
    }
    case '/r2/complete': {
      const upload = bucket.resumeMultipartUpload(q.key, q.upload);
      const object = await upload.complete(JSON.parse(q.parts));
      return Response.json({ size: object.size, etag: object.etag });
    }
  }
  return Response.json({ error: 'no such path' }, { status: 404 });
}

// RpcTarget vended by Counter's [restore]() that mutates the counter's storage.
// It runs in the Counter's context on whichever node leads the Counter.
class CounterAdder extends RpcTarget {
  constructor(counter) {
    super();
    this.counter = counter;
  }

  async add(amount) {
    const count =
      ((await this.counter.state.storage.get('count')) ?? 0) + amount;
    await this.counter.state.storage.put('count', count);
    return { count, nodeId: this.counter.env.NODE_ID ?? '<unknown>' };
  }
}

// See /vend-to-consumer. The stub in `props` was minted by ctx.restore() in this
// process and arrives here without its live capability, so the first call on it
// restores through the channel object the minting DO created, not through a
// decoded token.
export class Consumer extends WorkerEntrypoint {
  useLater() {
    const adder = this.ctx.props.adder;
    const sink = this.env.COUNTER.get(this.env.COUNTER.idFromName('sink'));
    this.ctx.waitUntil(
      (async () => {
        for (;;) {
          const state = await (await sink.fetch('http://do/get')).json();
          if (state.go) break;
          await scheduler.wait(50);
        }
        let result;
        try {
          result = await adder.add(1);
        } catch (err) {
          result = { error: String(err) };
        }
        await sink.fetch(
          'http://do/record?value=' + encodeURIComponent(JSON.stringify(result))
        );
      })()
    );
  }
}

const BREAK_ON_CONSTRUCT = 'break-on-construct';

// The Tally facet `name` of the actor whose state is `ctx`.
function tally(ctx, name) {
  return ctx.facets.get(name, () => ({ class: ctx.exports.Tally }));
}

// A facet: a counter of its own, and facets beneath it.
export class Tally extends DurableObject {
  async get(path) {
    if (path.length > 0) {
      const [name, ...rest] = path;
      return tally(this.ctx, name).get(rest);
    }
    const count = (await this.ctx.storage.get('count')) ?? 0;
    return { count, nodeId: this.env.NODE_ID };
  }

  async add(path) {
    if (path.length > 0) {
      const [name, ...rest] = path;
      return tally(this.ctx, name).add(rest);
    }
    const count = ((await this.ctx.storage.get('count')) ?? 0) + 1;
    await this.ctx.storage.put('count', count);
    return { count, nodeId: this.env.NODE_ID };
  }

  async remove(path) {
    const [name, ...rest] = path;
    if (rest.length === 0) {
      this.ctx.facets.delete(name);
    } else {
      await tally(this.ctx, name).remove(rest);
    }
  }
}

export class Counter extends DurableObject {
  constructor(state, env) {
    super(state, env);
    this.state = state;
    this.env = env;
    // Per-instance in-memory token so tests can verify the DO was not aborted.
    this.nonce = crypto.randomUUID();
    // See /hold-stub. Maps target DO name -> stub.
    this.heldStubs = new Map();
    // See /holding.
    this.holding = 0;
    // See /gate-wait, /gate-status, /gate-open.
    this.gateArrived = new Set();
    this.gateWaiters = [];
    this.gateOpen = false;

    state.blockConcurrencyWhile(async () => {
      if (await state.storage.get(BREAK_ON_CONSTRUCT)) {
        // One-shot: make sure the cleared flag is durable before breaking, so
        // the next instantiation succeeds.
        await state.storage.delete(BREAK_ON_CONSTRUCT);
        await state.storage.sync();
        throw new Error('constructor failed on purpose');
      }
    });
  }

  async fetch(request) {
    const url = new URL(request.url);
    const nodeId = this.env.NODE_ID ?? '<unknown>';
    const idHex = this.state.id.toString();

    if (url.pathname === '/log') {
      console.log(`log from ${idHex}`);
      return Response.json({ id: idHex });
    }
    if (url.pathname === '/increment') {
      let count = (await this.state.storage.get('count')) ?? 0;
      count += 1;
      await this.state.storage.put('count', count);
      return Response.json({
        count,
        nodeId,
        id: idHex,
      });
    } else if (url.pathname === '/get') {
      const count = (await this.state.storage.get('count')) ?? 0;
      const restores = (await this.state.storage.get('restores')) ?? 0;
      const go = (await this.state.storage.get('go')) ?? false;
      const recorded = await this.state.storage.get('recorded');
      return Response.json({
        count,
        restores,
        go,
        recorded,
        nodeId,
        id: idHex,
      });
    } else if (url.pathname === '/identity') {
      return Response.json({ nodeId, id: idHex, name: this.state.id.name });
    } else if (url.pathname === '/store-stub') {
      // Only stubs from the ctx.exports self-binding are storable.
      const target = url.searchParams.get('target');
      const ns = this.state.exports.Counter;
      const targetId = ns.idFromName(target);
      await this.state.storage.put('stub', ns.get(targetId));
      // Read it back so that the stub is also deserialized, but do not call it.
      const stub = await this.state.storage.get('stub');
      return Response.json({
        nodeId,
        id: idHex,
        targetId: targetId.toString(),
        hasStub: typeof stub?.fetch === 'function',
      });
    } else if (url.pathname === '/call-stored-stub') {
      const stub = await this.state.storage.get('stub');
      const response = await stub.fetch('http://do/get');
      return Response.json({
        nodeId,
        id: idHex,
        target: await response.json(),
      });
    } else if (url.pathname === '/hold-stub') {
      const target = url.searchParams.get('target');
      const stub = this.env.COUNTER.get(this.env.COUNTER.idFromName(target));
      this.heldStubs.set(target, stub);
      const response = await stub.fetch('http://do/identity');
      return Response.json({
        nodeId,
        id: idHex,
        target: await response.json(),
      });
    } else if (url.pathname === '/call-held-stub') {
      const target = url.searchParams.get('target');
      const stub = this.heldStubs.get(target);
      if (stub === undefined) {
        return Response.json({ error: 'no held stub' }, { status: 400 });
      }
      try {
        const result = url.searchParams.has('rpc')
          ? await stub.identity()
          : await (
              await stub.fetch(
                'http://do' + (url.searchParams.get('path') ?? '/identity')
              )
            ).json();
        return Response.json({ nodeId, id: idHex, target: result });
      } catch (err) {
        return Response.json(
          { error: String(err), retryable: err.retryable === true },
          { status: 500 }
        );
      }
    } else if (url.pathname === '/hold-stubs') {
      const target = url.searchParams.get('target');
      const n = Number(url.searchParams.get('n'));
      this.heldStubList = Array.from({ length: n }, () =>
        this.env.COUNTER.get(this.env.COUNTER.idFromName(target))
      );
      const reached = await Promise.all(
        this.heldStubList.map(
          async (stub) =>
            (await (await stub.fetch('http://do/identity')).json()).nodeId
        )
      );
      return Response.json({ nodeId, id: idHex, reached });
    } else if (url.pathname === '/call-stub-n') {
      const stub = this.heldStubList[Number(url.searchParams.get('i'))];
      try {
        const response = await stub.fetch(
          'http://do' + (url.searchParams.get('path') ?? '/identity')
        );
        if (!response.ok) return response;
        return Response.json({
          nodeId,
          id: idHex,
          target: await response.json(),
        });
      } catch (err) {
        return Response.json({ error: String(err) }, { status: 500 });
      }
    } else if (url.pathname === '/vend-stub') {
      const kind = url.searchParams.get('kind');
      const target = url.searchParams.get('target');
      const ns = this.state.exports.Counter;
      const stub = await ns.get(ns.idFromName(target)).vend(kind);
      await this.state.storage.put(kind, stub);
      // Read it back so that the stub is also deserialized, but do not call it.
      const loaded = await this.state.storage.get(kind);
      return Response.json({
        nodeId,
        id: idHex,
        hasStub: loaded !== undefined,
      });
    } else if (url.pathname === '/use-stub') {
      const kind = url.searchParams.get('kind');
      const stub = await this.state.storage.get(kind);
      const result = await stub.add(
        Number(url.searchParams.get('amount') ?? '1')
      );
      return Response.json({ nodeId, id: idHex, result });
    } else if (url.pathname === '/vend-to-consumer') {
      const adder = await this.state.restore({ kind: 'rpc' });
      const consumer = this.state.exports.Consumer({ props: { adder } });
      await consumer.useLater();
      return Response.json({ nodeId, id: idHex });
    } else if (url.pathname === '/set-go') {
      await this.state.storage.put('go', true);
      return Response.json({ nodeId, id: idHex });
    } else if (url.pathname === '/record') {
      await this.state.storage.put(
        'recorded',
        JSON.parse(url.searchParams.get('value'))
      );
      return Response.json({ nodeId, id: idHex });
    } else if (url.pathname === '/hold') {
      await scheduler.wait(1000);
      return Response.json({ nodeId, id: idHex });
    } else if (url.pathname === '/hold-increment') {
      this.holding++;
      try {
        await scheduler.wait(Number(url.searchParams.get('ms') ?? '1000'));
      } finally {
        this.holding--;
      }
      const count = ((await this.state.storage.get('count')) ?? 0) + 1;
      await this.state.storage.put('count', count);
      return Response.json({ count, nodeId, id: idHex });
    } else if (url.pathname === '/holding') {
      return Response.json({ holding: this.holding, nodeId, id: idHex });
    } else if (url.pathname === '/gate-wait') {
      const tag = url.searchParams.get('tag');
      if (tag) this.gateArrived.add(tag);
      if (!this.gateOpen) {
        await new Promise((resolve) => this.gateWaiters.push(resolve));
      }
      return Response.json({ nodeId, id: idHex });
    } else if (url.pathname === '/gate-status') {
      return Response.json({
        arrived: [...this.gateArrived],
        nodeId,
        id: idHex,
      });
    } else if (url.pathname === '/gate-open') {
      this.gateOpen = true;
      for (const resolve of this.gateWaiters.splice(0)) resolve();
      return Response.json({ nodeId, id: idHex });
    } else if (url.pathname === '/chain') {
      this.holding++;
      try {
        await scheduler.wait(Number(url.searchParams.get('ms') ?? '0'));
        const wait = url.searchParams.get('wait');
        const gate = url.searchParams.get('gate');
        if (wait && gate) {
          const stub = this.env.COUNTER.get(this.env.COUNTER.idFromName(gate));
          const held = await stub.fetch(
            `http://do/gate-wait?tag=${encodeURIComponent(wait)}`
          );
          if (!held.ok) return held;
          await held.arrayBuffer();
        }
        const [next, ...rest] = (url.searchParams.get('targets') ?? '')
          .split(',')
          .filter((t) => t !== '');
        if (next !== undefined) {
          const [target, ms = '0'] = next.split(':');
          const stub = this.env.COUNTER.get(
            this.env.COUNTER.idFromName(target)
          );
          const params = new URLSearchParams({ targets: rest.join(',') });
          if (ms === 'wait') {
            params.set('wait', target);
          } else {
            params.set('ms', ms);
          }
          if (gate) params.set('gate', gate);
          const response = await stub.fetch(`http://do/chain?${params}`);
          if (!response.ok) return response;
          // Until its body is read, the called DO counts as busy, and a drain
          // waits for it until it cancels the requests in flight.
          await response.arrayBuffer();
        }
        const count = ((await this.state.storage.get('count')) ?? 0) + 1;
        await this.state.storage.put('count', count);
        return Response.json({ count, nodeId, id: idHex });
      } finally {
        this.holding--;
      }
    } else if (url.pathname === '/poke') {
      const target = url.searchParams.get('target');
      const stub = this.env.COUNTER.get(this.env.COUNTER.idFromName(target));
      const until = Date.now() + Number(url.searchParams.get('ms') ?? '1000');
      const parallel = Number(url.searchParams.get('parallel') ?? '1');
      const calls = [];
      await Promise.all(
        Array.from({ length: parallel }, async () => {
          while (Date.now() < until) {
            try {
              const response = await stub.fetch('http://do/increment');
              const body = await response.json();
              calls.push({ status: response.status, ...body });
            } catch (e) {
              calls.push({ error: String(e) });
            }
          }
        })
      );
      return Response.json({ nodeId, calls });
    } else if (url.pathname === '/set-alarm') {
      const ms = Number(url.searchParams.get('ms') ?? '60000');
      const rearmCount = Number(url.searchParams.get('rearmCount') ?? '0');
      if (rearmCount > 0) {
        const rearmMs = Number(url.searchParams.get('rearmMs') ?? String(ms));
        await this.state.storage.put('rearm', {
          remaining: rearmCount,
          ms: rearmMs,
        });
      }
      const workMs = Number(url.searchParams.get('workMs') ?? '0');
      if (workMs > 0) {
        await this.state.storage.put('workMs', workMs);
      }
      await this.state.storage.setAlarm(Date.now() + ms);
      return Response.json({ nodeId, id: idHex });
    } else if (url.pathname === '/delete-alarm') {
      await this.state.storage.deleteAlarm();
      return Response.json({ nodeId, id: idHex });
    } else if (url.pathname === '/alarms') {
      const fired = (await this.state.storage.get('fired')) ?? [];
      return Response.json({ nodeId, id: idHex, fired });
    } else if (url.pathname === '/facet-get') {
      const [name, ...rest] = url.searchParams.get('path').split(',');
      return Response.json(await tally(this.ctx, name).get(rest));
    } else if (url.pathname === '/facet-add') {
      const [name, ...rest] = url.searchParams.get('path').split(',');
      return Response.json(await tally(this.ctx, name).add(rest));
    } else if (url.pathname === '/facet-delete') {
      const [name, ...rest] = url.searchParams.get('path').split(',');
      if (rest.length === 0) {
        this.ctx.facets.delete(name);
      } else {
        await tally(this.ctx, name).remove(rest);
      }
      return Response.json({ nodeId, id: idHex });
    } else if (url.pathname === '/facet-clone') {
      const src = url.searchParams.get('src');
      const dst = url.searchParams.get('dst');
      this.ctx.facets.clone(src, dst);
      return Response.json({ nodeId, id: idHex });
    } else if (url.pathname === '/facet-invalid') {
      const facetName = url.searchParams.get('facet') ?? '';
      let error = null;
      try {
        await tally(this.ctx, facetName).get([]);
      } catch (err) {
        error = String(err);
      }
      return Response.json({ nodeId, id: idHex, nonce: this.nonce, error });
    } else if (url.pathname === '/nonce') {
      return Response.json({ nodeId, id: idHex, nonce: this.nonce });
    } else if (url.pathname === '/break') {
      this.state.abort('broken on purpose');
    } else if (url.pathname === '/arm-constructor-failure') {
      await this.state.storage.put(BREAK_ON_CONSTRUCT, true);
      await this.state.storage.sync();
      this.state.abort('armed constructor failure');
    }

    return new Response('Not found', { status: 404 });
  }

  // Records which node ran each alarm, optionally waiting or re-arming re-entrantly.
  async alarm() {
    const workMs = Number((await this.state.storage.get('workMs')) ?? 0);
    if (workMs > 0) {
      await scheduler.wait(workMs);
    }
    const fired = (await this.state.storage.get('fired')) ?? [];
    fired.push(this.env.NODE_ID);
    await this.state.storage.put('fired', fired);
    const rearm = await this.state.storage.get('rearm');
    if (rearm && rearm.remaining > 0) {
      await this.state.storage.put('rearm', {
        remaining: rearm.remaining - 1,
        ms: rearm.ms,
      });
      await this.state.storage.setAlarm(Date.now() + rearm.ms);
    }
  }

  // See /call-held-stub.
  identity() {
    return {
      nodeId: this.env.NODE_ID ?? '<unknown>',
      id: this.state.id.toString(),
    };
  }

  // RPC method used by /vend-stub on the *target* DO.
  vend(kind) {
    return this.state.restore({ kind });
  }

  async [restore](params) {
    const restores = ((await this.state.storage.get('restores')) ?? 0) + 1;
    await this.state.storage.put('restores', restores);

    if (params.kind === 'rpc') return new CounterAdder(this);
    throw new Error(`unexpected restore params: ${JSON.stringify(params)}`);
  }
}
