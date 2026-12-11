// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The receiving end of abortsignal-rpc-test.js: a stateless entrypoint, a Durable Object, and an
// entrypoint for a service with `disable_abortsignal_rpc`. It runs in its own services, so it
// has its own isolate, and the "results" tail worker reports the outcome of every session it
// serves.
import { WorkerEntrypoint, DurableObject, RpcTarget } from 'cloudflare:workers';

function state(signal) {
  return { aborted: signal.aborted, reason: signal.reason };
}

// Resolves once `signal` aborts, with what the receiver observed: whether it was already aborted
// when this was called, its reason, how many 'abort' events and onabort calls it saw, and whether
// throwIfAborted() throws the reason itself. Waiting on the event, with an 'abort' listener,
// arms the signal's RPC subscription, which keeps the request waiting on I/O meanwhile.
function observeAbort(signal) {
  const seen = { events: 0, onabort: 0 };
  const alreadyAborted = signal.aborted;
  signal.onabort = () => {
    seen.onabort++;
  };
  const aborted = new Promise((resolve) => {
    if (alreadyAborted) {
      resolve();
    }
    signal.addEventListener('abort', () => {
      seen.events++;
      resolve();
    });
  });
  return {
    seen,
    done: aborted.then(() => {
      let throwsReason = false;
      try {
        signal.throwIfAborted();
      } catch (e) {
        throwsReason = e === signal.reason;
      }
      return {
        alreadyAborted,
        aborted: signal.aborted,
        reason: signal.reason,
        throwsReason,
        seen,
      };
    }),
  };
}

// The error a native operation hooked to a signal rejected with, as plain data.
function describeError(e) {
  return { name: e?.name, message: e?.message ?? String(e) };
}

// A signal the stateless Callee keeps after the request that received it has ended.
let heldSignal;

class SignalTarget extends RpcTarget {
  async ignores(signal) {
    return signal instanceof AbortSignal;
  }

  async waitsForAbort(signal) {
    return await observeAbort(signal).done;
  }
}

export class Callee extends WorkerEntrypoint {
  // Each method whose session outcome a test checks has a name of its own, so the tail worker can
  // tell the sessions apart.
  async ignores(signal) {
    return signal instanceof AbortSignal;
  }

  async ignoresInObject(value) {
    return value.signal instanceof AbortSignal;
  }

  async listensAndReturns(signal) {
    signal.addEventListener('abort', () => {});
    return 'listening';
  }

  async echoes(value) {
    return value;
  }

  async holds(signal) {
    heldSignal = signal;
    return 'held';
  }

  async heldState() {
    return state(heldSignal);
  }

  async waitsForAbort(signal) {
    return await observeAbort(signal).done;
  }

  async waitsForAbortInValue(value) {
    const [fromObject, fromArray, fromRequest] = await Promise.all([
      observeAbort(value.nested.signal).done,
      observeAbort(value.list[0]).done,
      observeAbort(value.request.signal).done,
    ]);
    return { fromObject, fromArray, fromRequest };
  }

  async waitsForBothAborts(first, second) {
    // Observing one signal twice would replace the first observer's onabort handler.
    const a = observeAbort(first).done;
    const b = first === second ? a : observeAbort(second).done;
    return { distinct: first !== second, a: await a, b: await b };
  }

  async waitsForAnyAbort(signal) {
    const local = new AbortController();
    return await observeAbort(AbortSignal.any([local.signal, signal])).done;
  }

  async nativeWaitWithSignal(signal) {
    try {
      await scheduler.wait(60_000, { signal });
      return 'completed';
    } catch (e) {
      return describeError(e);
    }
  }

  async fetchWithSignal(signal) {
    try {
      const response = await this.env.STALLER.fetch('http://staller/', {
        signal,
      });
      return `completed with ${response.status}`;
    } catch (e) {
      return describeError(e);
    }
  }

  // Forwards the signal to another Callee and waits for that call, so this request is still
  // running when the abort arrives.
  async relays(signal) {
    const own = observeAbort(signal);
    const inner = await this.env.SELF.waitsForAbort(signal);
    return { inner, outer: await own.done };
  }

  // Forwards the signal without adding a local listener: re-serializing alone must propagate
  // the abort.
  async relaysWithoutListening(signal) {
    return await this.env.SELF.waitsForAbort(signal);
  }

  async getTarget() {
    return new SignalTarget();
  }

  // Obtains a stub from another session and forwards it to the caller, exercising
  // AttachmentMembrane in JsRpcStub::serialize().
  async forwardTarget() {
    return await this.env.SELF.getTargetForForward();
  }

  async getTargetForForward() {
    return new SignalTarget();
  }

  // Clones the signal outside RPC.
  async clonesSignal(signal) {
    try {
      structuredClone(signal);
      return 'cloned';
    } catch (e) {
      return describeError(e);
    }
  }
}

// Served by a service with `disable_abortsignal_rpc`.
export class UnflaggedSender extends WorkerEntrypoint {
  async sendsSignal() {
    try {
      await this.env.CALLEE.ignores(new AbortController().signal);
      return 'sent';
    } catch (e) {
      return describeError(e);
    }
  }
}

// A stateless caller whose request ends while the signal it sent is still held by an actor.
export class EphemeralCaller extends WorkerEntrypoint {
  async sendsToActor(name) {
    const controller = new AbortController();
    const actor = this.env.ACTOR.get(this.env.ACTOR.idFromName(name));
    return await actor.listensForEphemeral(controller.signal);
  }

  // Aborts the signal an actor holds and returns at once, so the request ends right after the
  // abort is sent.
  async abortsAsItReturns(name, reason) {
    const controller = new AbortController();
    const actor = this.env.ACTOR.get(this.env.ACTOR.idFromName(name));
    await actor.listensAsCallerEnds(controller.signal);
    controller.abort(reason);
    return 'returned';
  }

  // Aborts the signal passed to a call that is still running, disposes the call, and returns at
  // once: the way a caller stops a Durable Object method it no longer needs.
  async abortsAndDisposes(name, reason) {
    const controller = new AbortController();
    const actor = this.env.ACTOR.get(this.env.ACTOR.idFromName(name));
    const call = actor.waitsUntilDisposedCallerAborts(controller.signal);
    await actor.started();
    controller.abort(reason);
    call[Symbol.dispose]();
    return 'disposed';
  }
}

export class CalleeActor extends DurableObject {
  #signal;
  #observed;
  #started = Promise.withResolvers();
  #ownController;

  async actorIgnores(signal) {
    return signal instanceof AbortSignal;
  }

  async actorEchoes(value) {
    this.#signal = value;
    return value;
  }

  // Keeps the signal without observing it.
  async actorHolds(signal) {
    this.#signal = signal;
    return 'held';
  }

  // Keeps the signal and listens for its abort after returning.
  async listens(signal) {
    this.#signal = signal;
    this.#observed = observeAbort(signal);
    return 'listening';
  }

  // The same as listens(), for tests that don't check the session's outcome, so that their
  // sessions don't count as the one listens()'s test waits for.
  async listensForEphemeral(signal) {
    return await this.listens(signal);
  }

  async listensAsCallerEnds(signal) {
    return await this.listens(signal);
  }

  async waitsUntilDisposedCallerAborts(signal) {
    return await this.listensAndWaits(signal);
  }

  async listensUntilAbort(signal) {
    return await this.listens(signal);
  }

  async listensBeforeReset(signal) {
    return await this.listens(signal);
  }

  // The same as actorHolds(), for the test that listens later.
  async actorHoldsForLater(signal) {
    return await this.actorHolds(signal);
  }

  // Starts listening, in a request of its own, on the signal actorHolds() kept.
  async listensLater() {
    this.#observed = observeAbort(this.#signal);
    return this.#signal.aborted;
  }

  // Listens on the signal and waits for its abort before returning.
  async listensAndWaits(signal) {
    this.#signal = signal;
    this.#observed = observeAbort(signal);
    this.#started.resolve();
    return await this.#observed.done;
  }

  async started() {
    await this.#started.promise;
  }

  // What the listener registered by listens(), listensLater() or listensAndWaits() saw once the
  // signal aborted.
  async abortObserved() {
    return await this.#observed.done;
  }

  // How many 'abort' events the listener has seen so far.
  async eventsSoFar() {
    return this.#observed.seen.events;
  }

  async heldState() {
    return state(this.#signal);
  }

  // Returns a signal this actor can abort later.
  async ownSignal() {
    this.#ownController = new AbortController();
    return this.#ownController.signal;
  }

  // The same as ownSignal(), for the test that aborts it, so that its session doesn't count as
  // the one returnedSignalDoesNotHoldActorSession waits for.
  async ownSignalToAbort() {
    return await this.ownSignal();
  }

  async abortOwn(reason) {
    this.#ownController.abort(reason);
  }

  async storesSignal(signal) {
    try {
      await this.ctx.storage.put('signal', signal);
      return 'stored';
    } catch (e) {
      return describeError(e);
    }
  }

  async reset() {
    this.ctx.abort(new Error('actor reset'));
  }

  async ping() {
    return 'pong';
  }
}

// Answers after a minute, so a fetch to it only ends early when its signal aborts.
export default {
  async fetch() {
    await scheduler.wait(60_000);
    return new Response('too late');
  },
};
