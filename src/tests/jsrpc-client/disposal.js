// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Disposal as the caller sees it: disposing stubs, dup(), promises before
// and after they settle, and the stubs inside a call's result. A callee-side
// target's disposal is seen as the disposal of the Probe it holds.

import { RpcStub } from 'cloudflare:workers';
import {
  awaitAtEnd,
  checkOutcomes,
  checkRows,
  checkSyncOutcomes,
  describeValue,
  kPromiseDisposed,
  kStubDisposed,
  syncOutcomeOf,
} from 'helpers';
import { Probe, takeSeen } from 'fixtures';
import { disposeCancelsCall } from 'which-impl';

// A disposed stub still answers names, and every call or read through it
// rejects. Disposing again does nothing; dup() throws.
export const disposedStub = {
  async test(controller, env) {
    const counter = await env.ENTRY.counter(1);
    const property = counter.increment;
    counter[Symbol.dispose]();
    checkSyncOutcomes('disposedStub sync', [
      ['dispose again', () => counter[Symbol.dispose](), 'undefined'],
      ['stub.x', () => counter.increment, 'RpcProperty'],
      ['stub.x()', () => counter.increment(), 'RpcPromise'],
      // TODO(bug?): a KJ assertion (`JsRpcStub has none of capnpClient,
      // rpcChannel, nor channelNumber?`), logged as an internal error,
      // where a disposed stub's calls give kStubDisposed.
      [
        'dup()',
        () => counter.dup(),
        'throws Error: internal error; reference = *',
      ],
    ]);
    await checkOutcomes('disposedStub', [
      ['stub.x()', () => counter.increment(), kStubDisposed],
      ['await stub.x', () => counter.value, kStubDisposed],
      ['stub.x.y()', () => counter.self.increment(), kStubDisposed],
      [
        'stub.x().y()',
        () => awaitAtEnd(counter.self.increment()).foo(),
        kStubDisposed,
      ],
      [
        'a property read before disposal, called',
        () => property(),
        kStubDisposed,
      ],
      ['stub() ', () => counter(), kStubDisposed],
    ]);
  },
};

// dup() gives an independent stub to the same target. The target is
// disposed once every stub to it is.
export const dup = {
  async test(controller, env) {
    takeSeen();
    const probe = new Probe();
    const counter = await env.ENTRY.counter(1, probe);
    const copy = counter.dup();
    const copyOfCopy = copy.dup();
    counter[Symbol.dispose]();
    const rows = [
      ['a dup is a new stub', String(copy !== counter), 'true'],
      [
        'a dup works after the original is disposed',
        describeValue(await copy.increment()),
        '2',
      ],
    ];
    copy[Symbol.dispose]();
    rows.push(
      [
        'a dup of a dup still works',
        describeValue(await copyOfCopy.increment()),
        '3',
      ],
      ['the target is not disposed yet', String(probe.localDisposals), '0']
    );
    copyOfCopy[Symbol.dispose]();
    await probe.localDisposed;
    rows.push([
      'seen',
      takeSeen().join(', '),
      'increment(1), increment(1), Counter disposed',
    ]);
    checkRows('dup', rows);
  },
};

// Disposing a settled promise disposes its result: a stub, or the stubs in
// an object. The promise still gives the result, whose stubs are disposed;
// pipelining on it rejects.
export const disposedPromise = {
  async test(controller, env) {
    const probe = new Probe();
    const promise = env.ENTRY.counter(1, probe);
    const counter = await promise;
    promise[Symbol.dispose]();
    await probe.localDisposed;
    const holderProbe = new Probe();
    const holderPromise = env.ENTRY.holder(1, holderProbe);
    const holder = await holderPromise;
    holderPromise[Symbol.dispose]();
    await holderProbe.localDisposed;
    const numberPromise = env.ENTRY.number();
    await numberPromise;
    numberPromise[Symbol.dispose]();

    checkSyncOutcomes('disposedPromise sync', [
      ['dispose again', () => promise[Symbol.dispose](), 'undefined'],
      ['promise.x', () => promise.increment, 'RpcProperty'],
    ]);
    await checkOutcomes('disposedPromise', [
      ['the result, a stub', () => counter.increment(), kStubDisposed],
      ['a stub in the result', () => holder.counter.increment(), kStubDisposed],
      ['await promise', async () => (await promise) === counter, 'true'],
      ['promise.x()', () => promise.increment(), kPromiseDisposed],
      ['await promise.x', () => promise.value, kPromiseDisposed],
      ['promise()', () => promise(), kPromiseDisposed],
      ['await a disposed primitive promise', () => numberPromise, '42'],
      [
        'pipeline on a disposed primitive promise',
        () => numberPromise.x(),
        kPromiseDisposed,
      ],
    ]);
  },
};

// Disposing a promise before it settles. Without rpc_dispose_cancels_call the
// call completes and its result is disposed as it arrives, so the promise
// gives a disposed stub, or an object whose stubs are disposed. With the
// flag, the call is canceled: see cancellation.js.
export const disposedBeforeSettling = {
  async test(controller, env) {
    if (disposeCancelsCall) return;
    const probe = new Probe();
    const promise = env.ENTRY.counter(1, probe);
    promise[Symbol.dispose]();
    const counter = await promise;
    await probe.localDisposed;
    const holderProbe = new Probe();
    const holderPromise = env.ENTRY.holder(1, holderProbe);
    holderPromise[Symbol.dispose]();
    const holder = await holderPromise;
    await holderProbe.localDisposed;
    await checkOutcomes('disposedBeforeSettling', [
      ['the result', () => counter, 'RpcStub'],
      ['a call on the result', () => counter.increment(), kStubDisposed],
      ['pipelining', () => promise.increment(), kPromiseDisposed],
      ['an object result', () => holder.value, '1'],
      ['a stub in it', () => holder.counter.increment(), kStubDisposed],
      ['a function in it', () => holder.nested.deep.triple(1), kStubDisposed],
    ]);
  },
};

// A call's result, when it is an object other than a stub, gets a
// non-enumerable Symbol.dispose that disposes the stubs in it. A stub result
// keeps its own.
export const resultDisposer = {
  async test(controller, env) {
    const describeDisposer = (value) => {
      const own = Object.getOwnPropertyDescriptor(value, Symbol.dispose);
      if (!own) return 'none';
      return `${typeof own.value} enumerable=${own.enumerable} writable=${own.writable} configurable=${own.configurable}`;
    };
    const kAdded = 'function enumerable=false writable=true configurable=true';
    const data = await env.ENTRY.data();
    const array = await env.ENTRY.array();
    const map = await env.ENTRY.map();
    const counter = await env.ENTRY.counter(1);
    const holder = await env.ENTRY.holder(1);
    const fn = await env.ENTRY.fn();
    const nested = await env.ENTRY.nested;
    checkRows('resultDisposer', [
      ['plain object', describeDisposer(data), kAdded],
      ['nested plain object', describeDisposer(data.nested), 'none'],
      ['array', describeDisposer(array), kAdded],
      ['Map', describeDisposer(map), kAdded],
      ['stub', describeDisposer(counter), 'none'],
      ['object holding stubs', describeDisposer(holder), kAdded],
      ['a property read', describeDisposer(nested), kAdded],
      ['a function', describeDisposer(fn), 'none'],
      ['keys', JSON.stringify(Object.keys(data)), '["value","nested"]'],
      [
        'the disposer returns',
        describeValue(data[Symbol.dispose]()),
        'undefined',
      ],
      [
        'disposing twice',
        syncOutcomeOf(() => data[Symbol.dispose]()),
        'undefined',
      ],
    ]);
    counter[Symbol.dispose]();
    holder[Symbol.dispose]();
    fn[Symbol.dispose]();
    nested[Symbol.dispose]();
  },
};

// The result's disposer disposes every stub in it, and a dup() made before
// survives it. Disposing one stub first is fine.
export const resultStubs = {
  async test(controller, env) {
    const probe = new Probe();
    const holder = await env.ENTRY.holder(1, probe);
    const copy = holder.counter.dup();
    const triple = holder.nested.deep.triple;
    holder.nested.deep.triple[Symbol.dispose]();
    holder[Symbol.dispose]();
    await checkOutcomes('resultStubs', [
      ['a stub in the result', () => holder.counter.increment(), kStubDisposed],
      ['a dup made before', () => copy.increment(), '2'],
      ['a stub disposed before', () => triple(1), kStubDisposed],
    ]);
    copy[Symbol.dispose]();
    await probe.localDisposed;
  },
};

// A result whose callee-side object had a disposer: the caller's disposer
// runs it. Without one, the callee's result is released at once.
export const calleeDisposer = {
  async test(controller, env) {
    takeSeen();
    const probe = new Probe();
    const result = await env.ENTRY.disposable(probe);
    const rows = [
      ['the result', describeValue(result), '{value: "disposable"}'],
      ['the callee has not disposed it', String(probe.localDisposals), '0'],
    ];
    result[Symbol.dispose]();
    await probe.localDisposed;
    rows.push(['seen', takeSeen().join(', '), 'disposable disposed']);

    // Disposing the promise of such a call does the same.
    const secondProbe = new Probe();
    const promise = env.ENTRY.disposable(secondProbe);
    await promise;
    promise[Symbol.dispose]();
    await secondProbe.localDisposed;
    rows.push(['seen (promise)', takeSeen().join(', '), 'disposable disposed']);
    checkRows('calleeDisposer', rows);
  },
};

// `using` needs Symbol.dispose, which an RpcProperty and a binding lack.
const kNotDisposable =
  'throws TypeError: Symbol(Symbol.dispose) is not a function';

export const usingDeclarations = {
  async test(controller, env) {
    const probe = new Probe();
    {
      using counter = await env.ENTRY.counter(1, probe);
      await counter.increment();
    }
    await probe.localDisposed;
    const outcome = syncOutcomeOf(() => {
      using _property = env.ENTRY.add;
    });
    const bindingOutcome = syncOutcomeOf(() => {
      using _binding = env.ENTRY;
    });
    const local = syncOutcomeOf(() => {
      using _stub = new RpcStub({});
    });
    checkRows('usingDeclarations', [
      ['using an RpcProperty', outcome, kNotDisposable],
      ['using a binding', bindingOutcome, kNotDisposable],
      ['using a local stub', local, 'undefined'],
    ]);
    takeSeen();
  },
};
