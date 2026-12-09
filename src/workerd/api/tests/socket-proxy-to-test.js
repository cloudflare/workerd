// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import { WorkerEntrypoint } from 'cloudflare:workers';
import { rejects, strictEqual, throws } from 'assert';

async function readAll(readable) {
  const dec = new TextDecoder();
  let result = '';
  for await (const chunk of readable) {
    result += dec.decode(chunk, { stream: true });
  }
  return result + dec.decode();
}

// Waits for a promise that another request settles. handle_cross_request_promise_resolution runs
// the waiter's continuation back in its own request, but the other request's work isn't I/O of
// this one, so without a connection open the runtime would cancel this request as hung meanwhile.
async function whileConnected(env, promise) {
  const keepAlive = env.SILENT.connect('silent.example:1');
  try {
    return await promise;
  } finally {
    await keepAlive.close();
  }
}

// The outcome of each entrypoint's request. This worker is its own tail worker.
const outcomes = new Map();
function outcomeEntry(entrypoint) {
  if (!outcomes.has(entrypoint)) {
    outcomes.set(entrypoint, Promise.withResolvers());
  }
  return outcomes.get(entrypoint);
}

export default {
  tail(events) {
    for (const event of events) {
      if (event.entrypoint !== undefined) {
        outcomeEntry(event.entrypoint).resolve(event.outcome);
      }
    }
  },
};

// Sends back everything it receives, and ends its side once its peer has ended theirs.
export class Echo extends WorkerEntrypoint {
  async connect(socket) {
    await socket.readable.pipeTo(socket.writable);
  }
}

// Says hello and ends its side, then checks that the hello comes back before its peer ends
// theirs.
//
// It reads concurrently with writing, as any client of a relay has to: the tunnels between Workers
// are unbuffered pipes, so its write completes only once the bytes have made it all the way round
// the loop and back to its own reader.
export class Greeter extends WorkerEntrypoint {
  async connect(socket) {
    const received = readAll(socket.readable);
    const writer = socket.writable.getWriter();
    await writer.write(new TextEncoder().encode('hello'));
    await writer.close();
    strictEqual(await received, 'hello');
  }
}

// Neither sends anything nor ends its side, for as long as its peer is connected.
export class Silent extends WorkerEntrypoint {
  async connect(socket) {
    for await (const _ of socket.readable) {
      // Discard input
    }
  }
}

// Relays its socket to an Echo and returns before a single byte has crossed the relay: the
// handler is synchronous, and nothing is relayed until it has returned.
export class Relay extends WorkerEntrypoint {
  connect(socket) {
    socket.proxyTo(this.env.ECHO.connect('echo.example:1'));
  }
}

// What the socket's `closed` reported in AbortedRelay: null if it resolved, else the reason.
let abortedRelaysClosed = Promise.withResolvers();

// Relays its socket to a Silent peer, which would never end the relay, and aborts the relay once
// the handler has returned. A timer turn, unlike a microtask, runs after the runtime has recorded
// that the handler returned.
export class AbortedRelay extends WorkerEntrypoint {
  connect(socket) {
    socket.closed.then(
      () => abortedRelaysClosed.resolve(null),
      (e) => abortedRelaysClosed.resolve(e)
    );
    const controller = new AbortController();
    socket.proxyTo(this.env.SILENT.connect('silent.example:1'), {
      signal: controller.signal,
    });
    setTimeout(() => controller.abort(new Error('relay aborted')), 0);
  }
}

// Ends the connection at once.
export class Hangup extends WorkerEntrypoint {
  connect(socket) {}
}

// Has no connect() handler, so connecting to it fails.
export class NoConnect extends WorkerEntrypoint {}

// The outcome of the proxyTo() that ThrowingHandler tries after it has thrown.
let lateProxyTo = Promise.withResolvers();

// Throws, then tries to relay its socket once it has. A handler that throws has finished, and its
// connection is neutered, just like one that returns.
export class ThrowingHandler extends WorkerEntrypoint {
  connect(socket) {
    this.ctx.waitUntil(
      new Promise((resolve) => setTimeout(resolve, 0))
        .then(() => {
          const other = this.env.SILENT.connect('silent.example:1');
          try {
            socket.proxyTo(other);
          } finally {
            other.close();
          }
        })
        .then(
          () => lateProxyTo.resolve(null),
          (e) => lateProxyTo.resolve(e)
        )
    );
    throw new Error('handler failed');
  }
}

// Like the Greeter, but says hello only once told to, and reports what came back rather than
// checking it. It reports as soon as the hello is back, not at the end of the stream: once the relay
// ends, it drops the connection, which cancels this handler.
let greetingRequested = Promise.withResolvers();
let echoedGreeting = Promise.withResolvers();
export class GreetingRecorder extends WorkerEntrypoint {
  async connect(socket) {
    await greetingRequested.promise;
    const reader = socket.readable.getReader();
    const writer = socket.writable.getWriter();
    // A failed write shows in what is received.
    const written = writer
      .write(new TextEncoder().encode('hello'))
      .catch(() => {});
    const dec = new TextDecoder();
    let received = '';
    try {
      while (received.length < 'hello'.length) {
        const { value, done } = await reader.read();
        if (done) break;
        received += dec.decode(value, { stream: true });
      }
    } catch (e) {
      received += `error: ${e.message}`;
    }
    echoedGreeting.resolve(received);
    await written;
    await writer.close();
  }
}

// Relays two sockets of its own and responds at once, without passing anything to waitUntil().
export class FetchRelay extends WorkerEntrypoint {
  fetch() {
    const echo = this.env.ECHO.connect('echo.example:1');
    echo.proxyTo(this.env.GREETING_RECORDER.connect('recorder.example:1'));
    return new Response('relaying');
  }
}

// proxyTo() returns nothing; the relay settles both sockets' `closed` once both directions are
// done. The Greeter's hello goes to the Echo worker and back after the Greeter has ended its side,
// so each direction must end on its own, even though neither socket allows half-open connections.
export const proxyToSettlesClosedOnceBothDirectionsFinish = {
  async test(ctrl, env) {
    const echo = env.ECHO.connect('echo.example:1');
    const greeter = env.GREETER.connect('greeter.example:1');

    strictEqual(echo.proxyTo(greeter), undefined);
    // The relay holds both sockets' streams.
    throws(() => echo.readable.getReader(), { name: 'TypeError' });
    throws(() => greeter.writable.getWriter(), { name: 'TypeError' });

    await Promise.all([echo.closed, greeter.closed]);
  },
};

// A connect() handler's connection stays open until its relay ends, however soon the handler
// returns. Two round trips cross the relay after the Relay handler has returned. Each write
// completes only once its bytes are read back, as for the Greeter, so the reads run alongside it.
export const proxyToOutlivesTheConnectHandler = {
  async test(ctrl, env) {
    const socket = env.RELAY.connect('relay.example:1');
    const reader = socket.readable.getReader();
    const writer = socket.writable.getWriter();
    const enc = new TextEncoder();
    const dec = new TextDecoder();

    for (const message of ['ping', 'pong']) {
      const written = writer.write(enc.encode(message));
      let received = '';
      while (received.length < message.length) {
        const { value, done } = await reader.read();
        strictEqual(done, false);
        received += dec.decode(value, { stream: true });
      }
      strictEqual(received, message);
      await written;
    }

    await writer.close();
    strictEqual((await reader.read()).done, true);
    await socket.closed;
  },
};

// Aborting the signal fails the relay, even though neither direction would ever finish on its
// own: nothing is ever sent between the Echo and the Silent peer, and neither ends its side.
export const proxyToFailsWhenAborted = {
  async test(ctrl, env) {
    const echo = env.ECHO.connect('echo.example:1');
    const silent = env.SILENT.connect('silent.example:1');
    const controller = new AbortController();

    echo.proxyTo(silent, { signal: controller.signal });
    controller.abort(new Error('relay aborted'));

    await rejects(echo.closed, { message: 'relay aborted' });
    await rejects(silent.closed, { message: 'relay aborted' });
  },
};

// An abort fails the relay, and closes both sockets, while a write the application made before
// handing the socket to proxyTo() is still pending.
export const proxyToCanBeAbortedWithAWritePending = {
  async test(ctrl, env) {
    const echo = env.ECHO.connect('echo.example:1');
    const silent = env.SILENT.connect('silent.example:1');
    const writer = echo.writable.getWriter();
    // Swallow the write's outcome; this test is about proxyTo().
    writer.write(new TextEncoder().encode('data')).catch(() => {});
    writer.releaseLock();

    const controller = new AbortController();
    echo.proxyTo(silent, { signal: controller.signal });
    controller.abort(new Error('relay aborted'));

    await rejects(echo.closed, { message: 'relay aborted' });
    await rejects(silent.closed, { message: 'relay aborted' });
  },
};

// A signal that has already been aborted fails the relay and closes both sockets.
export const proxyToFailsWithAnAlreadyAbortedSignal = {
  async test(ctrl, env) {
    const echo = env.ECHO.connect('echo.example:1');
    const silent = env.SILENT.connect('silent.example:1');

    echo.proxyTo(silent, {
      signal: AbortSignal.abort(new Error('relay aborted')),
    });

    await rejects(echo.closed, { message: 'relay aborted' });
    await rejects(silent.closed, { message: 'relay aborted' });
  },
};

// The relay keeps a connect() handler's connection open after the handler has returned (see
// proxyToOutlivesTheConnectHandler), and a relay that fails then lets the connection go, even
// though the far side of the relay would never end it. The failure is reported through the
// handler's socket's `closed`, and doesn't fail the handler's request. A peer over a service binding
// sees the end of the stream.
export const proxyToFailureEndsTheConnectHandlersConnection = {
  async test(ctrl, env) {
    abortedRelaysClosed = Promise.withResolvers();
    const socket = env.ABORTED_RELAY.connect('relay.example:1');
    await socket.opened;
    strictEqual(await readAll(socket.readable), '');
    await socket.closed;

    const reason = await whileConnected(env, abortedRelaysClosed.promise);
    strictEqual(reason?.message, 'relay aborted');

    // The handler's request isn't over, and so isn't reported, until this end lets go too.
    await socket.close();
    strictEqual(
      await whileConnected(env, outcomeEntry('AbortedRelay').promise),
      'ok'
    );
  },
};

// A relay outside a connect() handler is kept going after its request has finished, as a
// waitUntil() task would be. The GreetingRecorder says hello only once the FetchRelay's response
// has been read in full, so its hello crosses the relay after the FetchRelay's request is over.
export const proxyToOutlivesTheRequest = {
  async test(ctrl, env) {
    greetingRequested = Promise.withResolvers();
    echoedGreeting = Promise.withResolvers();
    const response = await env.FETCH_RELAY.fetch('http://relay.example/');
    strictEqual(await response.text(), 'relaying');
    greetingRequested.resolve();
    strictEqual(await whileConnected(env, echoedGreeting.promise), 'hello');
  },
};

// proxyTo() refuses, before it has taken either socket, any socket it can't relay, and the relay
// leaves neither socket usable once it has ended.
export const proxyToRefusesSocketsItCannotRelay = {
  async test(ctrl, env) {
    const echo = env.ECHO.connect('echo.example:1');
    const greeter = env.GREETER.connect('greeter.example:1');

    throws(() => echo.proxyTo(echo), {
      name: 'TypeError',
      message: 'A socket cannot be proxied to itself.',
    });

    const reader = greeter.readable.getReader();
    throws(() => echo.proxyTo(greeter), {
      name: 'TypeError',
      message:
        'proxyTo() cannot relay a socket whose readable or writable is locked.',
    });
    reader.releaseLock();

    const closed = env.SILENT.connect('silent.example:1');
    await closed.close();
    throws(() => echo.proxyTo(closed), {
      name: 'TypeError',
      message: 'proxyTo() cannot relay a socket that is closed or closing.',
    });

    // None of the refusals took anything from `echo` or `greeter`.
    echo.proxyTo(greeter);
    throws(() => echo.proxyTo(greeter), {
      name: 'TypeError',
      message: 'The socket is already being relayed by proxyTo().',
    });
    await Promise.all([echo.closed, greeter.closed]);

    const other = env.SILENT.connect('silent.example:1');
    for (const ended of [echo, greeter]) {
      throws(() => other.proxyTo(ended), {
        name: 'TypeError',
        message: 'proxyTo() cannot relay a socket that is closed or closing.',
      });
    }
    await other.close();
  },
};

// proxyTo() also refuses sockets that are done without having been closed, rather than failing the
// relay and tearing down the other socket.
export const proxyToRefusesSocketsThatHaveEnded = {
  async test(ctrl, env) {
    const other = env.SILENT.connect('silent.example:1');
    const refusal = {
      name: 'TypeError',
      message: 'proxyTo() cannot relay a socket that is closed or closing.',
    };

    // The peer has disconnected.
    const hungUp = env.HANGUP.connect('hangup.example:1');
    await hungUp.closed;
    throws(() => other.proxyTo(hungUp), refusal);

    // The connection attempt failed.
    const failed = env.NO_CONNECT.connect('noconnect.example:1');
    await rejects(failed.opened);
    throws(() => other.proxyTo(failed), refusal);

    // The app has closed the writable of a half-open socket.
    const halfClosed = env.SILENT.connect('silent.example:1', {
      allowHalfOpen: true,
    });
    await halfClosed.writable.close();
    throws(() => other.proxyTo(halfClosed), refusal);

    // None of the refusals took anything from `other`.
    strictEqual(other.readable.locked, false);
    strictEqual(other.writable.locked, false);
    await other.close();
  },
};

// A connect() handler that throws has finished, so proxyTo() refuses its socket afterwards.
export const proxyToRefusesAThrowingHandlersSocketAfterward = {
  async test(ctrl, env) {
    lateProxyTo = Promise.withResolvers();
    const socket = env.THROWING_HANDLER.connect('throwing.example:1');
    const error = await whileConnected(env, lateProxyTo.promise);
    strictEqual(error?.name, 'TypeError');
    strictEqual(
      error.message,
      'proxyTo() cannot relay the socket passed to a connect() handler once the handler has ' +
        'finished, since its connection closes then.'
    );
    await socket.close();
  },
};

// A relayed socket's connection belongs to the relay, so it can't be upgraded under it.
export const proxyToRefusesStartTlsOnARelayedSocket = {
  async test(ctrl, env) {
    const echo = env.ECHO.connect('echo.example:1', {
      secureTransport: 'starttls',
    });
    const greeter = env.GREETER.connect('greeter.example:1');

    echo.proxyTo(greeter);
    throws(() => echo.startTls(), {
      name: 'TypeError',
      message: 'startTls() cannot be called on a socket relayed by proxyTo().',
    });
    await Promise.all([echo.closed, greeter.closed]);
  },
};
