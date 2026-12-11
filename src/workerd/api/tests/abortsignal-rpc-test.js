// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// End-to-end tests defining the expected behavior of AbortSignal over JS RPC
// (`enable_abortsignal_rpc`). AbortSignal is a DOM/Fetch API with no standard RPC spec; these
// tests pin down our contract:
//
// - Passing a signal over RPC (in either direction, nested in values/Requests, or across hops)
//   creates a linked signal on the receiver; cloning outside RPC still throws DataCloneError.
// - Aborts propagate with structured-cloned reasons, firing listeners and canceling native I/O;
//   unserializable reasons never make abort() throw and arrive as a DataCloneError.
// - Holding a signal never keeps a callee's or relay's RPC session open.
// - Aborts can outlive the RPC call (notably for Durable Objects); sender disconnect is not an
//   abort.
//
// The receivers live in abortsignal-rpc-test-callee.js (in separate services/isolates), and
// abortsignal-rpc-test-tail.js reports each callee session's outcome.
import { deepStrictEqual, ok, rejects, strictEqual, throws } from 'node:assert';
import { RpcTarget } from 'cloudflare:workers';

// How long a test waits for something it expects before failing. Everything here happens in a
// few milliseconds; the bound only turns a missing event into a failure rather than a hang.
const BOUND_MS = 5_000;

async function within(promise, what) {
  let timer;
  const bound = new Promise((resolve, reject) => {
    timer = setTimeout(
      () => reject(new Error(`${what} did not happen within ${BOUND_MS} ms`)),
      BOUND_MS
    );
  });
  try {
    return await Promise.race([promise, bound]);
  } finally {
    clearTimeout(timer);
  }
}

// For state that changes without an event this side can wait on, such as an abort arriving at a
// request that has already ended, or a session ending: polls `read()` a bounded number of times
// until `done()`, and returns the last value read.
async function eventually(read, done, attempts = 500) {
  let value;
  for (let i = 0; i < attempts; i++) {
    value = await read();
    if (done(value)) break;
    await scheduler.wait(10);
  }
  return value;
}

// The callee's session for `method` ended, with `outcome`, while this test still holds every
// signal it sent. A session kept open by a signal's capabilities ends only after the test does.
// Sessions end within milliseconds of their last call returning; this gives up after about the
// same five seconds as within().
async function assertSessionEnded(env, method, outcome = 'ok') {
  const actual = await eventually(
    () => env.RESULTS.outcome(method),
    (o) => o !== undefined
  );
  strictEqual(
    actual ?? 'still open',
    outcome,
    `the session of ${method}() should have ended as ${outcome}, but is ${actual ?? 'still open'}`
  );
}

// JsRpcPromise is callable, so `rejects()` would call it rather than await it.
function awaitCall(promise) {
  return (async () => await promise)();
}

function getActor(env, name) {
  return env.ACTOR.get(env.ACTOR.idFromName(name));
}

// Resolves with what this side saw once `signal` aborts.
function observeAbort(signal) {
  const seen = { events: 0 };
  const done = new Promise((resolve) => {
    signal.addEventListener('abort', () => {
      seen.events++;
      resolve({ aborted: signal.aborted, reason: signal.reason, seen });
    });
  });
  return within(done, 'the abort');
}

// What a receiver that was listening saw: one 'abort' event and one onabort call, with the
// signal aborted and throwIfAborted() throwing the reason.
function assertObservedAbort(result, reason) {
  strictEqual(result.aborted, true);
  deepStrictEqual(result.reason, reason);
  strictEqual(result.throwsReason, true);
  if (!result.alreadyAborted) {
    deepStrictEqual(result.seen, { events: 1, onabort: 1 });
  }
}

// ---------------------------------------------------------------------------------------------
// Transfer

export const alreadyAbortedSignalArrivesAborted = {
  async test(ctrl, env) {
    const result = await env.CALLEE.waitsForAbort(AbortSignal.abort('before'));
    strictEqual(result.alreadyAborted, true);
    strictEqual(result.reason, 'before');
    strictEqual(result.throwsReason, true);
    // A signal that is aborted when it arrives fires no event.
    deepStrictEqual(result.seen, { events: 0, onabort: 0 });
  },
};

// A signal that is already aborted carries its reason inline, written by the call's own
// serializer, so the reason follows the rules for any other argument: a function arrives as a
// stub, and a Symbol fails the call. (The DataCloneError fallback in
// unserializableReasonStillAborts is for aborts sent over a link that already exists.)
export const alreadyAbortedReasonIsSerializedLikeAnArgument = {
  async test(ctrl, env) {
    const result = await awaitCall(
      env.CALLEE.waitsForAbort(AbortSignal.abort(() => 'a function'))
    );
    strictEqual(result.aborted, true);
    strictEqual(result.alreadyAborted, true);
    strictEqual(typeof result.reason, 'function');

    await rejects(
      awaitCall(
        env.CALLEE.waitsForAbort(AbortSignal.abort(Symbol('a symbol')))
      ),
      { name: 'DataCloneError' }
    );
  },
};

// An abort the sender issues while the call is still on its way is delivered either with the
// signal or right after it, never lost.
export const abortRacingTheCallIsDelivered = {
  async test(ctrl, env) {
    const controller = new AbortController();
    const call = env.CALLEE.waitsForAbort(controller.signal);
    controller.abort('racing');
    assertObservedAbort(await within(call, 'the call'), 'racing');
  },
};

export const signalsInsideValuesAbort = {
  async test(ctrl, env) {
    const inObject = new AbortController();
    const inArray = new AbortController();
    const inRequest = new AbortController();
    const call = env.CALLEE.waitsForAbortInValue({
      nested: { signal: inObject.signal },
      list: [inArray.signal],
      request: new Request('http://example.com/', {
        signal: inRequest.signal,
      }),
    });
    inObject.abort('object');
    inArray.abort('array');
    inRequest.abort('request');
    const { fromObject, fromArray, fromRequest } = await within(
      call,
      'the call'
    );
    assertObservedAbort(fromObject, 'object');
    assertObservedAbort(fromArray, 'array');
    assertObservedAbort(fromRequest, 'request');
  },
};

// A value passed over RPC is a structured clone, which keeps object identity: a signal passed
// twice in one call arrives as one signal, which aborts once.
export const sameSignalTwiceInOneCall = {
  async test(ctrl, env) {
    const controller = new AbortController();
    const call = env.CALLEE.waitsForBothAborts(
      controller.signal,
      controller.signal
    );
    controller.abort('both');
    const { distinct, a, b } = await within(call, 'the call');
    strictEqual(distinct, false);
    assertObservedAbort(a, 'both');
    assertObservedAbort(b, 'both');
  },
};

class CustomError extends Error {
  constructor(message) {
    super(message);
    this.name = 'CustomError';
    this.code = 42;
  }
}

// The receiver's reason is a structured clone of the sender's, as for any value passed over RPC.
export const abortReasonsSurviveTransfer = {
  async test(ctrl, env) {
    const cases = [
      ['a string', 'a string'],
      [42, 42],
      [
        { code: 'E_ABORT', detail: [1, 2] },
        { code: 'E_ABORT', detail: [1, 2] },
      ],
    ];
    for (const [reason, expected] of cases) {
      const controller = new AbortController();
      const call = env.CALLEE.waitsForAbort(controller.signal);
      controller.abort(reason);
      assertObservedAbort(await within(call, 'the call'), expected);
    }

    const errors = [
      [new RangeError('out of range'), RangeError],
      [new DOMException('dom', 'TimeoutError'), DOMException],
      // A subclass arrives as the built-in error it extends, like any error passed over RPC.
      [new CustomError('custom'), Error],
    ];
    for (const [reason, type] of errors) {
      const controller = new AbortController();
      const call = env.CALLEE.waitsForAbort(controller.signal);
      controller.abort(reason);
      const result = await within(call, 'the call');
      strictEqual(result.aborted, true);
      strictEqual(result.throwsReason, true);
      ok(result.reason instanceof type, String(result.reason));
      strictEqual(result.reason.message, reason.message);
      if (type !== Error) strictEqual(result.reason.name, reason.name);
    }

    // Aborting without a reason sends the sender's default AbortError.
    const controller = new AbortController();
    const call = env.CALLEE.waitsForAbort(controller.signal);
    controller.abort();
    const result = await within(call, 'the call');
    ok(result.reason instanceof DOMException);
    strictEqual(result.reason.name, 'AbortError');
    strictEqual(result.reason.message, 'The operation was aborted');
  },
};

// A reason that structured clone can't copy still aborts the receiver, and abort() still runs to
// completion here: per spec, abort() never throws.
export const unserializableReasonStillAborts = {
  async test(ctrl, env) {
    for (const reason of [
      () => 'a function',
      Symbol('a symbol'),
      new RpcTarget(),
      // Serializing this throws a function, which can't be serialized either.
      {
        get value() {
          throw () => 'thrown by a getter';
        },
      },
    ]) {
      const controller = new AbortController();
      const call = env.CALLEE.waitsForAbort(controller.signal);
      let localEvents = 0;
      controller.signal.addEventListener('abort', () => localEvents++);

      controller.abort(reason);
      strictEqual(controller.signal.aborted, true);
      strictEqual(controller.signal.reason, reason);
      strictEqual(localEvents, 1);

      const result = await within(call, 'the call');
      strictEqual(result.aborted, true);
      strictEqual(result.throwsReason, true);
      ok(result.reason instanceof DOMException, String(result.reason));
      strictEqual(result.reason.name, 'DataCloneError');
    }
  },
};

// A stack trace hook that throws doesn't stop the abort either: the DataCloneError the clone
// receives carries no stack for the hook to format.
export const unserializableReasonWithThrowingStackHook = {
  async test(ctrl, env) {
    const controller = new AbortController();
    const call = env.CALLEE.waitsForAbort(controller.signal);
    const original = Error.prepareStackTrace;
    Error.prepareStackTrace = () => {
      throw new Error('the stack trace hook threw');
    };
    try {
      controller.abort(() => 'a function');
    } finally {
      Error.prepareStackTrace = original;
    }
    strictEqual(controller.signal.aborted, true);

    const result = await within(call, 'the call');
    strictEqual(result.aborted, true);
    ok(result.reason instanceof DOMException, String(result.reason));
    strictEqual(result.reason.name, 'DataCloneError');
  },
};

export const cloningOutsideRpcFails = {
  async test(ctrl, env) {
    throws(() => structuredClone(new AbortController().signal), {
      name: 'DataCloneError',
      message: 'AbortSignal can only be serialized for RPC.',
    });

    // A signal received over RPC can't be cloned outside RPC either, nor stored.
    deepStrictEqual(
      await env.CALLEE.clonesSignal(new AbortController().signal),
      {
        name: 'DataCloneError',
        message: 'AbortSignal can only be serialized for RPC.',
      }
    );
    const stored = await getActor(env, 'stores').storesSignal(
      new AbortController().signal
    );
    strictEqual(stored.name, 'DataCloneError');
  },
};

export const sendingRequiresTheFlag = {
  async test(ctrl, env) {
    deepStrictEqual(await env.UNFLAGGED.sendsSignal(), {
      name: 'DataCloneError',
      message: 'AbortSignal serialization is not enabled.',
    });
  },
};

// ---------------------------------------------------------------------------------------------
// Delivery while the receiver is running

export const abortReachesListeningActor = {
  async test(ctrl, env) {
    const actor = getActor(env, 'listening');
    const controller = new AbortController();
    const call = actor.listensAndWaits(controller.signal);
    await within(actor.started(), 'the actor starting');
    controller.abort(new Error('while listening'));
    const result = await within(call, 'the call');
    strictEqual(result.alreadyAborted, false);
    strictEqual(result.reason.message, 'while listening');
    strictEqual(result.throwsReason, true);
    deepStrictEqual(result.seen, { events: 1, onabort: 1 });
  },
};

export const abortCancelsNativeWait = {
  async test(ctrl, env) {
    const controller = new AbortController();
    const call = env.CALLEE.nativeWaitWithSignal(controller.signal);
    controller.abort(new Error('cancel the wait'));
    deepStrictEqual(await within(call, 'the wait ending'), {
      name: 'Error',
      message: 'cancel the wait',
    });
  },
};

export const abortCancelsFetch = {
  async test(ctrl, env) {
    const controller = new AbortController();
    const call = env.CALLEE.fetchWithSignal(controller.signal);
    controller.abort(new Error('cancel the fetch'));
    deepStrictEqual(await within(call, 'the fetch ending'), {
      name: 'Error',
      message: 'cancel the fetch',
    });
  },
};

export const abortReachesAnyOfReceivedSignal = {
  async test(ctrl, env) {
    const controller = new AbortController();
    const call = env.CALLEE.waitsForAnyAbort(controller.signal);
    controller.abort('via any');
    assertObservedAbort(await within(call, 'the call'), 'via any');
  },
};

// The receiver passes the signal on to a third party while it waits for that call.
export const abortReachesForwardedSignal = {
  async test(ctrl, env) {
    const controller = new AbortController();
    const call = env.CALLEE.relays(controller.signal);
    controller.abort('forwarded');
    const { inner, outer } = await within(call, 'the call');
    assertObservedAbort(outer, 'forwarded');
    assertObservedAbort(inner, 'forwarded');
  },
};

// Same as above, except the relay never adds a local abort listener before forwarding.
export const abortReachesForwardedSignalWithoutLocalListener = {
  async test(ctrl, env) {
    const controller = new AbortController();
    const call = env.CALLEE.relaysWithoutListening(controller.signal);
    controller.abort('forwarded without listener');
    assertObservedAbort(
      await within(call, 'the call'),
      'forwarded without listener'
    );
  },
};

export const abortReachesRpcTargetMethod = {
  async test(ctrl, env) {
    const target = await env.CALLEE.getTarget();
    const controller = new AbortController();
    const call = target.waitsForAbort(controller.signal);
    controller.abort('via a target');
    assertObservedAbort(await within(call, 'the call'), 'via a target');
    target[Symbol.dispose]();
    await assertSessionEnded(env, 'getTarget');
  },
};

export const manyConcurrentSignals = {
  async test(ctrl, env) {
    const controllers = Array.from({ length: 20 }, () => new AbortController());
    const calls = controllers.map((c) => env.CALLEE.waitsForAbort(c.signal));
    controllers.forEach((c, i) => c.abort(`signal ${i}`));
    const results = await within(Promise.all(calls), 'the calls');
    results.forEach((result, i) => assertObservedAbort(result, `signal ${i}`));
    // An aborted signal lets go of the triggers of its clones.
    for (const c of controllers) {
      strictEqual(c.signal.getNativeRegistrationCountForTest(), 0);
    }
  },
};

// ---------------------------------------------------------------------------------------------
// Session lifetime: the link between a signal and its clone never keeps a session open, so a
// session ends, with an 'ok' outcome, as soon as its calls have returned.

export const ignoredSignalDoesNotHoldSession = {
  async test(ctrl, env) {
    const controller = new AbortController();
    strictEqual(await env.CALLEE.ignores(controller.signal), true);
    await assertSessionEnded(env, 'ignores');
    controller.abort('after the session');
  },
};

export const ignoredSignalInsideValueDoesNotHoldSession = {
  async test(ctrl, env) {
    const controller = new AbortController();
    strictEqual(
      await env.CALLEE.ignoresInObject({ signal: controller.signal }),
      true
    );
    await assertSessionEnded(env, 'ignoresInObject');
  },
};

export const listenerDoesNotHoldSession = {
  async test(ctrl, env) {
    const controller = new AbortController();
    strictEqual(
      await env.CALLEE.listensAndReturns(controller.signal),
      'listening'
    );
    await assertSessionEnded(env, 'listensAndReturns');
  },
};

// The callee returns the signal, which sends it back as a new signal of its own, and leaves the
// callee holding the trigger for the caller's new clone.
export const echoedSignalDoesNotHoldSession = {
  async test(ctrl, env) {
    const controller = new AbortController();
    const echoed = await env.CALLEE.echoes(controller.signal);
    ok(echoed instanceof AbortSignal);
    ok(echoed !== controller.signal);
    strictEqual(echoed.aborted, false);
    await assertSessionEnded(env, 'echoes');
  },
};

// A signal passed to a forwarded RpcTarget stub crosses the relay's AttachmentMembrane as well as
// both sessions' CompletionMembranes. Holding the signal after disposing the stub must not keep
// either the relay session or the target session open.
export const forwardedStubSignalDoesNotHoldRelaySession = {
  async test(ctrl, env) {
    const controller = new AbortController();
    const target = await env.CALLEE.forwardTarget();
    strictEqual(await target.ignores(controller.signal), true);
    target[Symbol.dispose]();
    await assertSessionEnded(env, 'forwardTarget');
    await assertSessionEnded(env, 'getTargetForForward');
  },
};

export const ignoredSignalDoesNotHoldActorSession = {
  async test(ctrl, env) {
    const controller = new AbortController();
    strictEqual(
      await getActor(env, 'ignores').actorIgnores(controller.signal),
      true
    );
    await assertSessionEnded(env, 'actorIgnores');
  },
};

// An actor's listener waits for the abort as background work of the actor, which keeps the
// request that armed it draining until a newer request takes that work over (see
// listenerWaitEndsWithAbort). The trigger the caller holds mustn't keep the session open past that.
export const listeningActorDoesNotHoldSession = {
  async test(ctrl, env) {
    const actor = getActor(env, 'listens');
    const controller = new AbortController();
    strictEqual(await actor.listens(controller.signal), 'listening');
    strictEqual(await actor.ping(), 'pong');
    await assertSessionEnded(env, 'listens');

    // The listener still hears the abort.
    controller.abort('after the session');
    const result = await within(actor.abortObserved(), 'the abort');
    assertObservedAbort(result, 'after the session');
  },
};

// An actor's listener waits for the abort the way an accepted WebSocket waits for messages: as
// background work of the actor, so the request that armed it drains until the abort arrives. A
// sender that goes away ends the wait too (see signalFromEndedRequestNeverAborts).
export const listenerWaitEndsWithAbort = {
  async test(ctrl, env) {
    const actor = getActor(env, 'listens-until-abort');
    const controller = new AbortController();
    strictEqual(await actor.listensUntilAbort(controller.signal), 'listening');
    controller.abort('ends the wait');
    await assertSessionEnded(env, 'listensUntilAbort');
    assertObservedAbort(await actor.abortObserved(), 'ends the wait');
  },
};

export const returnedSignalDoesNotHoldActorSession = {
  async test(ctrl, env) {
    const actor = getActor(env, 'returns');
    const signal = await actor.ownSignal();
    ok(signal instanceof AbortSignal);
    strictEqual(signal.aborted, false);
    await assertSessionEnded(env, 'ownSignal');
  },
};

// ---------------------------------------------------------------------------------------------
// Abort after the request that received the signal has returned

// A stateless callee can't run anything once its request is over, but the signal it kept still
// reports the abort.
export const abortAfterStatelessCalleeReturned = {
  async test(ctrl, env) {
    const controller = new AbortController();
    strictEqual(await env.CALLEE.holds(controller.signal), 'held');
    await assertSessionEnded(env, 'holds');
    controller.abort('after return');
    const held = await eventually(
      () => env.CALLEE.heldState(),
      (s) => s.aborted
    );
    strictEqual(held.reason, 'after return');
  },
};

export const abortAfterActorReturnedIsObservable = {
  async test(ctrl, env) {
    const actor = getActor(env, 'holds');
    const controller = new AbortController();
    strictEqual(await actor.actorHolds(controller.signal), 'held');
    await assertSessionEnded(env, 'actorHolds');
    controller.abort('after actor return');
    const held = await eventually(
      () => actor.heldState(),
      (s) => s.aborted
    );
    strictEqual(held.reason, 'after actor return');
  },
};

// An actor's later request starts listening on a signal an earlier one received.
export const listenerAddedInLaterActorRequestFires = {
  async test(ctrl, env) {
    const actor = getActor(env, 'listens later');
    const controller = new AbortController();
    strictEqual(await actor.actorHoldsForLater(controller.signal), 'held');
    strictEqual(await actor.listensLater(), false);
    controller.abort('heard later');
    assertObservedAbort(
      await within(actor.abortObserved(), 'the abort'),
      'heard later'
    );
  },
};

// With `rpc_dispose_cancels_call`, disposing a call's promise cancels the call, but an actor's
// method keeps running. A signal is how the caller stops it, whether it aborts before or after
// disposing.
export const abortAfterDisposingCallReachesActor = {
  async test(ctrl, env) {
    for (const abortFirst of [false, true]) {
      const actor = getActor(env, `dispose ${abortFirst}`);
      const controller = new AbortController();
      const call = actor.listensAndWaits(controller.signal);
      await within(actor.started(), 'the actor starting');
      if (abortFirst) controller.abort('stop');
      call[Symbol.dispose]();
      await rejects(awaitCall(call), { name: 'AbortError' });
      if (!abortFirst) controller.abort('stop');
      assertObservedAbort(
        await within(actor.abortObserved(), 'the abort'),
        'stop'
      );
    }
  },
};

export const abortAfterActorResetIsHarmless = {
  async test(ctrl, env) {
    const id = env.ACTOR.idFromName('reset');
    const controller = new AbortController();
    strictEqual(
      await env.ACTOR.get(id).listensBeforeReset(controller.signal),
      'listening'
    );
    await rejects(awaitCall(env.ACTOR.get(id).reset()), {
      message: /actor reset/,
    });
    controller.abort('after reset');
    strictEqual(await env.ACTOR.get(id).ping(), 'pong');
  },
};

// ---------------------------------------------------------------------------------------------
// Signals sent back to the caller

export const actorAbortsSignalItReturned = {
  async test(ctrl, env) {
    const actor = getActor(env, 'aborts its own');
    const signal = await actor.ownSignalToAbort();
    const observed = observeAbort(signal);
    await actor.abortOwn('from the actor');
    const result = await observed;
    strictEqual(result.reason, 'from the actor');
    strictEqual(result.seen.events, 1);
  },
};

// The actor sends the signal it received back to its sender, which gets a new signal that
// follows the original through the actor's clone.
export const signalEchoedByActorFollowsOriginal = {
  async test(ctrl, env) {
    const actor = getActor(env, 'echoes');
    const controller = new AbortController();
    const echoed = await actor.actorEchoes(controller.signal);
    ok(echoed !== controller.signal);
    const observed = observeAbort(echoed);
    controller.abort('original');
    const result = await observed;
    strictEqual(result.reason, 'original');
    strictEqual(result.seen.events, 1);
  },
};

// ---------------------------------------------------------------------------------------------
// The sender going away

// Once the request that sent a signal has ended, nothing can abort it any more. Its clone never
// aborts, and the actor holding it carries on.
export const signalFromEndedRequestNeverAborts = {
  async test(ctrl, env) {
    strictEqual(await env.EPHEMERAL.sendsToActor('ephemeral'), 'listening');
    await assertSessionEnded(env, 'listensForEphemeral');
    const actor = getActor(env, 'ephemeral');
    deepStrictEqual(await actor.heldState(), {
      aborted: false,
      reason: undefined,
    });
    strictEqual(await actor.eventsSoFar(), 0);
    strictEqual(await actor.ping(), 'pong');
  },
};

// An abort sent just before the sender's request ends still reaches the actor holding the signal.
export const abortAsSenderEndsReachesActor = {
  async test(ctrl, env) {
    strictEqual(
      await env.EPHEMERAL.abortsAsItReturns(
        'abort-as-sender-ends',
        'as the sender ended'
      ),
      'returned'
    );
    assertObservedAbort(
      await within(
        getActor(env, 'abort-as-sender-ends').abortObserved(),
        'the abort'
      ),
      'as the sender ended'
    );
  },
};

// A caller that aborts a running actor method's signal, disposes the call, and ends its request
// right away still stops the method.
export const abortThenDisposeStopsActorMethod = {
  async test(ctrl, env) {
    strictEqual(
      await env.EPHEMERAL.abortsAndDisposes(
        'abort-then-dispose',
        'no longer needed'
      ),
      'disposed'
    );
    assertObservedAbort(
      await within(
        getActor(env, 'abort-then-dispose').abortObserved(),
        'the abort'
      ),
      'no longer needed'
    );
  },
};
