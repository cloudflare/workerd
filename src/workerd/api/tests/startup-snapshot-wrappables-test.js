// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Live API objects across a startup snapshot. A case Worker's top level creates objects whose
// native side has to travel through the snapshot (Headers, URL, TextEncoder, crypto, navigator,
// the text/data/JSON bindings; node:fs in startup-snapshot-wrappables-fs-test.js, file system
// handles in startup-snapshot-wrappables-webfs-test.js) and at request time reports whether they
// still hold their state and still work. Negative cases leave an object the snapshot cannot carry
// reachable, or do not qualify for the pipeline, and must start as plain Workers. The runner
// asserts the reports. Under the startup-snapshot autogate every service here goes through the
// zygote; without it they are plain Workers and the same assertions hold with snapshotUsed false.

import { deepStrictEqual, strictEqual } from 'node:assert';
import {
  DurableObject,
  WorkerEntrypoint,
  env,
  tracing,
} from 'cloudflare:workers';
// Whether a Worker was started from a startup snapshot is asked at request time: at module scope
// the answer would be the zygote's and be baked into the snapshot.
import unsafe from 'workerd:unsafe';

const MODE = env.MODE;

// Top-level state every case creates. The snapshot carries a JSG resource's C++ side either as a
// snapshotClone() (Headers, and the LegacyUrlHandle under a URL without url_standard) or by
// recreating a stateless type (Crypto, SubtleCrypto, Navigator). URL and TextEncoder are the
// bootstrap's TypeScript classes, and so is TextDecoder under the TS_TEXT_DECODER autogate, which
// only @all-autogates, the variant that runs the pipeline, turns on (an idle TextDecoder holds no
// native state or a flushed TextDecoderState whose SnapshotTransfer clones it, while a mid-stream
// one refuses).
const headers = new Headers({ 'x-a': '1', 'content-type': 'text/plain' });
headers.append('x-a', '2');
const url = new URL('https://example.com/p/a/t/h?query=string&x=1#hash');
const encoder = new TextEncoder();
// Without TS_TEXT_DECODER these are ICU/LegacyDecoders; under it, they are TypeScript
// TextDecoders (flushedDecoder also retains an idle TextDecoderState across the snapshot).
const decoder = new TextDecoder('utf-8', { fatal: true });
const flushedDecoder = new TextDecoder('utf-8', { fatal: true });
flushedDecoder.decode(new Uint8Array([0xc3]), { stream: true });
flushedDecoder.decode(new Uint8Array([0xa9]));
const legacyDecoder = new TextDecoder('windows-1252');
const cryptoAtTopLevel = crypto;
const subtle = crypto.subtle;
const navigatorAtTopLevel = navigator;
// The text/data/JSON bindings are baked into the snapshot together with env itself.
const textAtTopLevel = env.TEXT;
const jsonAtTopLevel = env.JSON;
const dataAtTopLevel = env.DATA;

// Per-case top-level state.
let controller = null;
let params = null;
let kept = null;
// The C++ streams cases: a promise the top level leaves pending, and the stream parked on it.
let gate = null;
let resolveGate = null;
let stream = null;
let pending = null;
// The performance cases.
let performanceAtTopLevel = null;
let nowAtTopLevel = 0;
// The span case.
let span = null;
let endedSpan = null;
// The body-init case: the bodies whose conversion ran.
const convertedBodies = [];
// The finalization case's registry and what its cleanup callback did. The handler reads this
// object, which keeps the registry reachable: an unreachable registry never runs its callback.
const finalization = { registry: null, cleaned: [], headers: null };

switch (MODE) {
  case 'unclonable':
    // A signal that has aborted. The C++ AbortSignal is neither stateless nor clonable, as it
    // holds its reason, a JavaScript value, so the zygote rejects the snapshot. The TypeScript
    // AbortSignal is an ordinary object, which the snapshot heap carries with its reason.
    controller = AbortSignal.abort('unclonable');
    break;
  case 'midstream-decoder':
    // A decoder with the first byte of a two-byte character pending.
    kept = new TextDecoder();
    kept.decode(new Uint8Array([0xc3]), { stream: true });
    break;
  case 'cjk-legacy-decoder':
    // A CJK decoder with disable_text_decoder_cjk_decoder: under @all-autogates (which enables
    // TS_TEXT_DECODER and the snapshot pipeline), an idle legacy CJK decoder has no native #state
    // and crosses snapshots as a pure JS object.
    kept = new TextDecoder('shift_jis');
    break;
  case 'midstream-cjk-legacy-decoder':
    // Same CJK decoder left mid-stream: under @all-autogates its Rust TextDecoderState refuses
    // the snapshot via can_snapshot() returning false while mid_stream.
    kept = new TextDecoder('shift_jis');
    kept.decode(new Uint8Array([0x82]), { stream: true });
    break;
  case 'searchparams':
    // A searchParams the top level keeps: a JavaScript object over its URL's LegacyUrlHandle,
    // which travels with the URL.
    params = url.searchParams;
    break;
  case 'cpp-streams-pending-pull':
    // A C++ stream whose pull() returns a promise the top level leaves pending: the controller
    // chains a C++ continuation onto it, whose opaque data no snapshot can carry. Not an async
    // pull(): a suspended async function fails the zygote earlier and for its own reason.
    gate = new Promise((resolve) => (resolveGate = resolve));
    stream = new ReadableStream({
      pull(c) {
        return gate.then((chunk) => {
          c.enqueue(chunk);
          c.close();
        });
      },
    });
    break;
  case 'cpp-streams-pending-cancel':
    // cancel() returns a promise the top level leaves pending: as with pull(), the C++ side chains
    // a continuation onto it.
    gate = new Promise((resolve) => (resolveGate = resolve));
    stream = new ReadableStream({
      cancel() {
        return gate;
      },
    });
    pending = stream.cancel();
    break;
  case 'performance':
    // Touching the global creates the Performance object, which the snapshot clones.
    performanceAtTopLevel = performance;
    nowAtTopLevel = performance.now();
    break;
  case 'performance-entries':
    // A recorded entry is a jsg::Ref the clone cannot carry.
    performance.mark('top-level');
    break;
  case 'span':
    // Outside a request tracing.startSpan() returns a span that records nothing, which the
    // snapshot clones. Nothing the top level does to such a span leaves state behind.
    span = tracing.startSpan('top-level');
    span.setAttribute('key', 'value');
    endedSpan = tracing.startSpan('ended');
    endedSpan.end();
    break;
  case 'body-init':
    // Bodies whose conversion checks for an iterable, and for an object that overrides how it
    // converts to a string. Converting one must leave no handle behind.
    for (const body of [
      { a: 1 },
      {
        toString() {
          convertedBodies.push('custom');
          return 'custom';
        },
      },
      ['a', 'b'],
      new Set(['a', 'b']),
      {
        [Symbol.iterator]() {
          convertedBodies.push('iterable');
          return ['a', 'b'].values();
        },
      },
      (function* () {
        yield 'a';
      })(),
      (async function* () {
        yield 'a';
      })(),
    ]) {
      try {
        new Request('https://example.com/', { method: 'POST', body });
      } catch {
        // Some bodies can't be used outside a request. They have been converted by then.
      }
    }
    break;
  case 'abort':
    // An AbortController and its signal, both wrapped at the top level: the restored controller
    // must still own the restored signal.
    controller = new AbortController();
    kept = controller.signal;
    break;
  case 'abort-removed-listener': {
    // Removing the listener leaves its abort algorithm entry marked removed on the signal until
    // the next registration. A removed entry must not stop the signal from being cloned.
    // The controller and its signal are kept; the EventTarget is not, as it cannot cross the
    // snapshot.
    controller = new AbortController();
    kept = controller.signal;
    const target = new EventTarget();
    const listener = () => {};
    target.addEventListener('x', listener, { signal: kept });
    target.removeEventListener('x', listener);
    break;
  }
  case 'gc':
    // Wrappers created and dropped before the snapshot: their collection in the zygote must not
    // disturb what is transferred.
    churn();
    kept = new Headers({ kept: 'yes' });
    collect();
    break;
  case 'finalization':
    // A FinalizationRegistry cleanup the top level leaves due: its target is garbage as soon as
    // it is registered. The zygote runs the callback before recording anything, so what it
    // creates travels with the snapshot. No collect() here: finding the target is the
    // pipeline's job.
    finalization.registry = new FinalizationRegistry((held) => {
      finalization.cleaned.push(held);
      finalization.headers = new Headers({ 'x-held': held });
    });
    finalization.registry.register({}, 'b');
    break;
}

// Creates and drops wrappers, then collects them.
function churn() {
  for (let i = 0; i < 50; i++) {
    new Headers({ n: String(i) });
    new URL(`https://example.com/${i}`);
    new TextEncoder();
  }
  collect();
}

// Collects garbage. The zygote has no gc(): V8 installs the --expose-gc extension only in an
// isolate that is not building a snapshot. There, external memory pressure makes V8 start a
// major collection and, once the allocation limit is overshot, finish it synchronously.
function collect() {
  if (typeof gc === 'function') {
    gc();
    return;
  }
  for (let i = 0; i < 8; i++) new ArrayBuffer(16 << 20);
}

// What the shared top-level state looks like at request time. Every value must be true.
async function checks() {
  const keys = [...headers.keys()];
  headers.set('x-b', '3');
  const hrefAtTopLevel = url.href;
  url.hash = '#other';
  const digest = await subtle.digest('SHA-256', encoder.encode('abc'));
  const hex = [...new Uint8Array(digest)]
    .map((b) => b.toString(16).padStart(2, '0'))
    .join('');
  const result = {
    headersGet: headers.get('x-a') === '1, 2',
    headersKeys: keys.join() === 'content-type,x-a',
    headersMutable: headers.get('x-b') === '3',
    urlHref:
      hrefAtTopLevel === 'https://example.com/p/a/t/h?query=string&x=1#hash',
    urlSearchParams: url.searchParams.get('query') === 'string',
    urlMutable:
      url.href === 'https://example.com/p/a/t/h?query=string&x=1#other',
    encoder: encoder.encode('héllo').length === 6,
    decoder:
      decoder.fatal && decoder.decode(encoder.encode('héllo')) === 'héllo',
    flushedDecoder:
      flushedDecoder.fatal &&
      flushedDecoder.decode(new Uint8Array([0xc3]), { stream: true }) === '' &&
      flushedDecoder.decode(new Uint8Array([0xa9])) === 'é',
    legacyDecoder:
      legacyDecoder.encoding === 'windows-1252' &&
      legacyDecoder.decode(new Uint8Array([0x80])) === '€',
    randomUUID: /^[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}$/.test(
      cryptoAtTopLevel.randomUUID()
    ),
    digest:
      hex ===
      'ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad',
    userAgent: navigatorAtTopLevel.userAgent === 'Cloudflare-Workers',
    // The global scope's own objects are the ones the top level captured, as without a snapshot.
    cryptoIdentity: cryptoAtTopLevel === crypto,
    subtleIdentity: subtle === crypto.subtle,
    navigatorIdentity: navigatorAtTopLevel === navigator,
    textBinding: env.TEXT === 'hello' && env.TEXT === textAtTopLevel,
    jsonBinding: env.JSON === jsonAtTopLevel && env.JSON.answer === 42,
    dataBinding:
      env.DATA === dataAtTopLevel &&
      env.DATA instanceof ArrayBuffer &&
      new Uint8Array(env.DATA).join() === '97,98,99',
  };
  switch (MODE) {
    case 'unclonable':
      result.controller = controller.aborted;
      result.reason = controller.reason === 'unclonable';
      break;
    case 'searchparams':
      result.params = params.get('query') === 'string';
      // The URL and its searchParams still share one query.
      params.set('x', '2');
      result.paramsShared =
        params === url.searchParams && url.search === '?query=string&x=2';
      break;
    case 'midstream-decoder':
      result.midStreamDecoder = kept.decode(new Uint8Array([0xa9])) === 'é';
      break;
    case 'cjk-legacy-decoder':
      result.cjkLegacyDecoder =
        kept.encoding === 'shift_jis' &&
        kept.decode(new Uint8Array([0x82, 0xa0])) === 'あ';
      break;
    case 'midstream-cjk-legacy-decoder':
      result.midStreamCjkLegacyDecoder =
        kept.decode(new Uint8Array([0xa0])) === 'あ';
      break;
    case 'body-init': {
      const encode = (chunks) => chunks.map((chunk) => encoder.encode(chunk));
      result.bodiesConverted = convertedBodies.join() === 'custom,iterable';
      result.bodyInitObject =
        (await new Response({ a: 1 }).text()) === '[object Object]';
      result.bodyInitCustom =
        (await new Response({ toString: () => 'custom' }).text()) === 'custom';
      result.bodyInitIterable =
        (await new Response(new Set(encode(['a', 'b']))).text()) === 'ab';
      break;
    }
    case 'abort':
      result.abortSignalIdentity = controller.signal === kept;
      result.abortNotYet = !kept.aborted;
      controller.abort('now');
      result.abortWorks = kept.aborted && kept.reason === 'now';
      break;
    case 'abort-removed-listener': {
      let fired = 0;
      const target = new EventTarget();
      target.addEventListener('x', () => fired++, { signal: kept });
      controller.abort('now');
      target.dispatchEvent(new Event('x'));
      result.abortRemovedListener =
        controller.signal === kept &&
        kept.aborted &&
        kept.reason === 'now' &&
        fired === 0;
      break;
    }
    case 'gc':
      collect();
      result.keptAfterGc = kept.get('kept') === 'yes';
      churn();
      result.keptAfterChurn = kept.get('kept') === 'yes';
      break;
    case 'finalization': {
      // Started from the snapshot, the callback ran in the zygote. A plain Worker runs it once
      // a collection has found the target and the handler has yielded (cleanup tasks run
      // between runs of JavaScript).
      const ranInZygote = finalization.cleaned.length === 1;
      if (!ranInZygote) {
        collect();
        await scheduler.wait(1);
      }
      result.cleanupInZygote =
        !unsafe.startedFromStartupSnapshot() || ranInZygote;
      result.cleanupRan = finalization.cleaned.join() === 'b';
      result.headersFromCleanup =
        finalization.headers !== null &&
        finalization.headers.get('x-held') === 'b';
      break;
    }
    case 'cpp-streams-pending-pull':
      resolveGate(new TextEncoder().encode('ok'));
      result.pendingPullRead = (await new Response(stream).text()) === 'ok';
      break;
    case 'cpp-streams-pending-cancel':
      resolveGate();
      await pending;
      result.pendingCancelSettled = true;
      break;
    case 'performance':
      result.performanceIdentity = performanceAtTopLevel === performance;
      result.performanceNow = performance.now() >= nowAtTopLevel;
      result.performanceMark =
        performance.mark('request').name === 'request' &&
        performance.getEntriesByName('request').length === 1;
      break;
    case 'performance-entries':
      result.performanceEntries =
        performance.getEntriesByName('top-level').length === 1;
      break;
    case 'span': {
      const context = span.spanContext();
      const requestSpan = tracing.startSpan('request');
      result.spanType =
        span instanceof tracing.Span && endedSpan instanceof tracing.Span;
      result.spanDistinct = span !== endedSpan;
      result.spanNotTraced = !span.isTraced && !endedSpan.isTraced;
      result.spanContext =
        context.traceId === '0'.repeat(32) &&
        context.spanId === '0'.repeat(16) &&
        context.traceFlags === 0;
      // Every mutator returns the span it was called on.
      result.spanChaining =
        span.setAttribute('key', 'value') === span &&
        span.setAttributes({ a: 1, b: true }) === span &&
        span.updateName('renamed') === span &&
        span.setStatus({ code: 'error', message: 'failed' }) === span;
      span.recordException(new Error('boom'));
      span.end();
      endedSpan.end();
      result.spanEnded = !span.isTraced && !endedSpan.isTraced;
      // The runtime takes the span as an argument and hands the same object back.
      result.spanActive =
        tracing.withActiveSpan(span, () => tracing.getActiveSpan()) === span;
      // A span of this request is another object of the same type.
      result.spanOfRequest =
        requestSpan !== span &&
        Object.getPrototypeOf(requestSpan) === Object.getPrototypeOf(span);
      requestSpan.end();
      break;
    }
    case 'bindings':
      // Capability bindings. The RPC calls go through the wildcard property handler of the
      // Fetcher template and of a subclass's.
      result.rpc = (await env.RPC.ping()) === 'pong';
      result.durableObject =
        (await env.NS.get(env.NS.idFromName('a')).ping()) === 'pong';
      break;
  }
  return result;
}

export async function report(extraChecks = {}) {
  return {
    mode: MODE,
    snapshotUsed: unsafe.startedFromStartupSnapshot(),
    // Whether this Worker's streams are the TypeScript implementation: under the TS_WEB_STREAMS
    // autogate they are for every Worker, the cpp-streams cases included. User code cannot read
    // an autogate, but unlike a JSG class, a TypeScript class's source text is not [native code].
    tsStreams: !Function.prototype.toString
      .call(ReadableStream)
      .includes('[native code]'),
    // The same for AbortSignal, under the TS_ABORT_SIGNAL autogate, which takes effect with
    // TS_EVENT_TARGET.
    tsAbortSignal: !Function.prototype.toString
      .call(AbortSignal)
      .includes('[native code]'),
    envKeys: Object.keys(env),
    checks: { ...(await checks()), ...extraChecks },
  };
}

async function fetch() {
  return Response.json(await report());
}

export class Rpc extends WorkerEntrypoint {
  ping() {
    return 'pong';
  }
}

export class Counter extends DurableObject {
  ping() {
    return 'pong';
  }
}

async function test(ctrl, env) {
  // Only the @all-autogates variant runs the pipeline, and TEST_WORKERD is on exactly there. The
  // runner went through the same pipeline as the cases, so it must have started from the
  // snapshot exactly when the pipeline is on; otherwise its top level is not transferable, and
  // every case would be checked against a pipeline that is off.
  const pipelineOn = unsafe.isTestAutogateEnabled();
  strictEqual(
    unsafe.startedFromStartupSnapshot(),
    pipelineOn,
    'runner: snapshotUsed'
  );
  // Cases whose top level the zygote can carry: started from the snapshot when the pipeline is
  // on.
  const transferable = [
    'control',
    'state',
    'state-url-standard',
    'abort',
    'body-init',
    'abort-removed-listener',
    'gc',
    'finalization',
    'bindings',
    // C++ streams: the pipeline takes a Worker without typescript_implemented_streams all the
    // same; only a C++ stream with a parked pull() would fail its zygote, and this module scope
    // has none.
    'cpp-streams',
    'performance',
    'span',
    // File system handles: see startup-snapshot-wrappables-webfs-test.js.
    'webfs-tmp',
    'webfs-bundle',
    // node:fs and node:url: the module scope reaches UrlUtil, a Rust JSG resource
    // (src/rust/api/url.rs) marked snapshot_stateless.
    'fs',
    'cjk-legacy-decoder',
    'searchparams',
  ];
  // Cases that fail the zygote: always plain Workers.
  const fallback = [
    'midstream-decoder',
    'midstream-cjk-legacy-decoder',
    // A recorded performance entry is JavaScript state the clone cannot carry.
    'performance-entries',
  ];
  // Streams the top level leaves awaiting a promise. A C++ stream chains a C++ continuation onto
  // it, which the snapshot cannot carry, so the case is a plain Worker. Under the TS_WEB_STREAMS
  // autogate the case gets TypeScript streams, whose continuations are JavaScript reactions the
  // snapshot carries; the case's report says which it got.
  const pendingStreams = [
    'cpp-streams-pending-pull',
    'cpp-streams-pending-cancel',
  ];

  // expectedSnapshotUsed is a boolean, or a function of the case's report.
  const run = async (name, expectedSnapshotUsed) => {
    const response = await env[name].fetch('http://case/');
    const r = await response.json();
    strictEqual(r.mode, name);
    strictEqual(
      r.snapshotUsed,
      typeof expectedSnapshotUsed === 'function'
        ? expectedSnapshotUsed(r)
        : expectedSnapshotUsed,
      `${name}: snapshotUsed`
    );
    for (const [check, value] of Object.entries(r.checks)) {
      strictEqual(value, true, `${name}: ${check}`);
    }
    return r;
  };
  for (const name of transferable) {
    const r = await run(name, pipelineOn);
    if (name === 'bindings') {
      // Every binding of the config is present, in the config's order.
      deepStrictEqual(
        r.envKeys,
        ['MODE', 'TEXT', 'RPC', 'JSON', 'NS', 'DATA'],
        'bindings: envKeys'
      );
    }
  }
  for (const name of fallback) {
    await run(name, false);
  }
  for (const name of pendingStreams) {
    await run(name, (r) => pipelineOn && r.tsStreams);
  }
  // An aborted signal, which only the TypeScript AbortSignal carries.
  await run('unclonable', (r) => pipelineOn && r.tsAbortSignal);
}

// Only the runner has a test handler: workerd test runs test() of every service that exports one.
export default MODE === 'runner' ? { fetch, test } : { fetch };
