// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Top-level addEventListener() on the global scope across a startup snapshot. A case Worker's
// top level registers listeners; at request time it fires the matching events and reports which
// listeners ran, in which order. Every listener appends to the module-level `calls` array, so a
// report also shows that the restored listeners still share the baked module state. The runner
// asserts the reports. Under the startup-snapshot autogate every service here goes through the
// zygote; without it they are plain Workers and the same assertions hold with snapshotUsed false.
// startup-snapshot-listeners-ts-test.wd-test runs the same cases under the ts-event-target
// autogate, which the runner's USING_TS_IMPL binding says.

import { deepStrictEqual, strictEqual } from 'node:assert';
import { env } from 'cloudflare:workers';
// Whether a Worker was started from a startup snapshot is asked at request time: at module scope
// the answer would be the zygote's and be baked into the snapshot.
import unsafe from 'workerd:unsafe';

const MODE = env.MODE;

const calls = [];

// Settled by the rejection listeners; created per request by the `rejections` case.
let onUnhandled = null;
let onHandled = null;

// The identity passed to removeEventListener() at request time must be the object the top level
// registered, so it is kept at module scope.
const first = () => calls.push('first');

// The abortListener case's controller, which the restored Worker aborts.
let controller = null;

switch (MODE) {
  case 'runner':
  case 'control':
    break;
  case 'error':
    addEventListener('error', (event) => {
      calls.push(event.message);
      event.preventDefault();
    });
    break;
  case 'rejections':
    addEventListener('unhandledrejection', (event) => {
      event.preventDefault();
      calls.push(`unhandled:${event.reason.message}`);
      onUnhandled?.();
    });
    addEventListener('rejectionhandled', () => {
      calls.push('handled');
      onHandled?.();
    });
    break;
  case 'listeners':
    addEventListener('ping', first);
    addEventListener('ping', {
      handleEvent() {
        calls.push('second');
      },
    });
    addEventListener('ping', () => calls.push('third'), { once: true });
    // A once-listener the top level already consumed must not come back.
    addEventListener('fired', () => calls.push('fired'), { once: true });
    dispatchEvent(new Event('fired'));
    break;
  case 'signal':
    addEventListener('ping', () => calls.push('signal'), {
      signal: new AbortController().signal,
    });
    break;
  case 'passive':
    // preventDefault() in a passive listener has no effect.
    addEventListener(
      'ping',
      (event) => {
        event.preventDefault();
        calls.push('passive');
      },
      { passive: true }
    );
    break;
  case 'capture':
    // A capture listener fires before the non-capture one registered ahead of it, and only a
    // removeEventListener() with capture true removes it.
    addEventListener('ping', () => calls.push('bubble'));
    addEventListener('ping', first, { capture: true });
    break;
  case 'replaced': {
    // Code that wraps the global addEventListener, then replaces it with something that is not
    // a function. The restored Worker must not call either.
    const original = addEventListener;
    globalThis.addEventListener = (type, listener, options) => {
      calls.push('wrapper');
      original.call(globalThis, type, listener, options);
    };
    addEventListener('ping', () => calls.push('wrapped'));
    globalThis.addEventListener = 'not a function';
    break;
  }
  case 'handleEvent': {
    // An object listener's handleEvent is the one it had when it was registered.
    const listener = {
      handleEvent() {
        calls.push('registered');
      },
    };
    addEventListener('ping', listener);
    listener.handleEvent = () => calls.push('reassigned');
    break;
  }
  case 'abortListener':
    // A listener on one of the runtime's targets. The C++ EventTarget keeps it in the C++
    // signal, whose snapshotClone() then refuses the signal; the TypeScript one keeps it on the
    // signal's wrapper, which the snapshot heap carries.
    controller = new AbortController();
    controller.signal.addEventListener('abort', () => calls.push('abort'));
    break;
  case 'performanceListener':
    // The same for Performance, an EventTarget under enable_global_performance_classes.
    performance.addEventListener('ping', () => calls.push('performance'));
    break;
  default:
    throw new Error(`unknown MODE ${MODE}`);
}

// Resolves when `settle` is invoked, or to 'timeout' so a lost listener fails the assertion
// instead of hanging the request.
function waitFor(settle) {
  return Promise.race([
    new Promise((resolve) => settle(() => resolve('settled'))),
    scheduler.wait(1000).then(() => 'timeout'),
  ]);
}

async function exercise() {
  switch (MODE) {
    case 'control':
    case 'listeners':
    case 'signal':
      dispatchEvent(new Event('ping'));
      dispatchEvent(new Event('ping'));
      removeEventListener('ping', first);
      dispatchEvent(new Event('ping'));
      dispatchEvent(new Event('fired'));
      break;
    case 'capture':
      dispatchEvent(new Event('ping'));
      removeEventListener('ping', first);
      dispatchEvent(new Event('ping'));
      removeEventListener('ping', first, true);
      dispatchEvent(new Event('ping'));
      break;
    case 'passive':
      calls.push(
        String(dispatchEvent(new Event('ping', { cancelable: true })))
      );
      break;
    case 'replaced':
    case 'handleEvent':
      dispatchEvent(new Event('ping'));
      break;
    case 'abortListener':
      controller.abort();
      // The abort steps removed the signal's listeners, which on the TypeScript arm the C++
      // signal finds on its restored wrapper: an 'abort' dispatched now reaches none.
      controller.signal.dispatchEvent(new Event('abort'));
      calls.push(String(controller.signal.aborted));
      break;
    case 'performanceListener':
      performance.dispatchEvent(new Event('ping'));
      break;
    case 'error':
      reportError(new Error('boom'));
      break;
    case 'rejections': {
      const unhandled = waitFor((settle) => (onUnhandled = settle));
      const rejected = Promise.reject(new Error('rejected'));
      calls.push(await unhandled);
      const handled = waitFor((settle) => (onHandled = settle));
      rejected.catch(() => {});
      calls.push(await handled);
      break;
    }
  }
}

// Which EventTarget the global scope and the runtime's targets inherit from, asked of the
// restored Worker: the TypeScript one on its arm, which re-parents them in the bootstrap.
function inheritance() {
  const workerGlobalScope = Object.getPrototypeOf(
    Object.getPrototypeOf(globalThis)
  );
  return {
    workerGlobalScope: workerGlobalScope.constructor.name,
    globalIsTarget: globalThis instanceof EventTarget,
    workerGlobalScopeExtendsTarget:
      Object.getPrototypeOf(workerGlobalScope) === EventTarget.prototype,
    abortSignalExtendsTarget:
      Object.getPrototypeOf(AbortSignal) === EventTarget,
  };
}

async function fetch() {
  await exercise();
  return Response.json({
    mode: MODE,
    snapshotUsed: unsafe.startedFromStartupSnapshot(),
    // Whether AbortSignal is the TypeScript implementation, under the ts-abort-signal autogate,
    // which takes effect with ts-event-target. User code cannot read an autogate, but unlike a
    // JSG class, a TypeScript class's source text is not [native code].
    tsAbortSignal: !Function.prototype.toString
      .call(AbortSignal)
      .includes('[native code]'),
    calls,
    inheritance: inheritance(),
  });
}

async function test(ctrl, env) {
  // The runner went through the same pipeline as the cases: whether it was started from a
  // snapshot says whether the pipeline is on in this variant.
  const pipelineOn = unsafe.startedFromStartupSnapshot();
  const usingTsImpl = env.USING_TS_IMPL === true;

  // Cases whose top level the zygote can run: started from the snapshot when the pipeline is on.
  const transferable = {
    control: [],
    error: ['Uncaught Error: boom'],
    rejections: ['unhandled:rejected', 'settled', 'handled', 'settled'],
    listeners: [
      'fired',
      'first',
      'second',
      'third',
      'first',
      'second',
      'second',
    ],
    passive: ['passive', 'true'],
    capture: ['first', 'bubble', 'first', 'bubble', 'bubble'],
    replaced: ['wrapper', 'wrapped'],
    handleEvent: ['registered'],
  };
  // Cases with listeners on the runtime's targets, which only the TypeScript arm can snapshot.
  const transferableOnTsArm = {
    abortListener: ['abort', 'true'],
    performanceListener: ['performance'],
  };
  // Cases whose top level gives a signal an abort algorithm. The C++ AbortSignal's
  // snapshotClone() refuses such a signal, which fails the zygote, and the Worker is started as a
  // plain Worker, which runs the top level itself. The TypeScript AbortSignal keeps it in an
  // ordinary object, which the snapshot heap carries; the case's report says which it got.
  const transferableWithTsAbortSignal = {
    signal: ['signal', 'signal', 'signal'],
  };

  // expectedSnapshotUsed is a boolean, or a function of the case's report.
  const run = async (name, expectedSnapshotUsed, expectedCalls) => {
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
    deepStrictEqual(r.calls, expectedCalls, `${name}: calls`);
    deepStrictEqual(
      r.inheritance,
      {
        workerGlobalScope: 'WorkerGlobalScope',
        globalIsTarget: usingTsImpl,
        workerGlobalScopeExtendsTarget: usingTsImpl,
        abortSignalExtendsTarget: usingTsImpl,
      },
      `${name}: inheritance`
    );
  };
  for (const [name, expectedCalls] of Object.entries(transferable)) {
    await run(name, pipelineOn, expectedCalls);
  }
  for (const [name, expectedCalls] of Object.entries(transferableOnTsArm)) {
    await run(name, pipelineOn && usingTsImpl, expectedCalls);
  }
  for (const [name, expectedCalls] of Object.entries(
    transferableWithTsAbortSignal
  )) {
    await run(name, (r) => pipelineOn && r.tsAbortSignal, expectedCalls);
  }
}

// Only the runner has a test handler: workerd test runs test() of every service that exports one.
export default MODE === 'runner' ? { fetch, test } : { fetch };
