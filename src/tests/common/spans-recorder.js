// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The recording half of a suite's streaming tail worker: a SpansRecorder
// keeps, for each invocation the tail sees, its trace ID, its own
// attributes, its logs, and its spans with their attributes in the order
// they were set, keyed by span ID in the order they opened; and it waits for
// the invocations a test expects. The suite's tail worker decides how
// invocations are keyed and what it checks.
//
// Tail events can arrive after the call that caused them has returned, and
// the streams of different invocations interleave in any order. So a test
// waits, with waitFor(), for an outcome from every invocation it expects.
// waitFor() has no deadline of its own: a missing invocation leaves the test
// waiting until its bazel timeout, and the test's log names what it was
// still waiting for.

// How often waitFor() looks for the outcomes it waits for.
const POLL_MS = 10;

export class SpansRecorder {
  // Key to { traceId, attributes, spans: Map(spanId -> span), logs, done }.
  invocations = new Map();
  // Events for spans that were never seen open: { invocation, kind }.
  orphans = [];

  #value;
  #parent;

  // `value` maps each attribute's value as it is recorded, as integers
  // arrive as BigInts. `parent(parentName, parentId)` returns the fields a
  // span records about the span it opened under, where parentName is
  // '<invocation>' for the invocation's own span and '<unknown>' for a span
  // never seen open; by default a span records none.
  constructor({ value = (v) => v, parent = () => ({}) } = {}) {
    this.#value = value;
    this.#parent = parent;
  }

  // Records the invocation that `onset` starts under `key`, by default its
  // entrypoint's name, and returns the handler for the rest of its events.
  record(onset, key = onset.event.entrypoint ?? '<no entrypoint>') {
    const topLevelSpanId = onset.event.spanId;
    const invocation = {
      traceId: onset.spanContext.traceId,
      attributes: [],
      spans: new Map(),
      logs: [],
      done: false,
    };
    this.invocations.set(key, invocation);
    const spanOf = (event, kind) => {
      const span = invocation.spans.get(event.spanContext.spanId);
      if (span === undefined) this.orphans.push({ invocation: key, kind });
      return span;
    };
    return (event) => {
      switch (event.event.type) {
        case 'spanOpen': {
          // A spanOpen's spanContext is its parent's.
          const parentId = event.spanContext.spanId;
          const parentName =
            parentId === topLevelSpanId
              ? '<invocation>'
              : (invocation.spans.get(parentId)?.name ?? '<unknown>');
          invocation.spans.set(event.event.spanId, {
            name: event.event.name,
            ...this.#parent(parentName, parentId),
            attributes: [],
          });
          break;
        }
        case 'attributes': {
          const target =
            event.spanContext.spanId === topLevelSpanId
              ? invocation
              : spanOf(event, 'attributes');
          for (const { name, value } of event.event.info) {
            target?.attributes.push([name, this.#value(value)]);
          }
          break;
        }
        case 'log':
          invocation.logs.push([event.event.level, event.event.message]);
          break;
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
  }

  // The keys of the recorded invocations that are not in `names`.
  unexpected(names) {
    return [...this.invocations.keys()].filter((key) => !names.includes(key));
  }

  // Resolves once every key in `names` has an invocation with an outcome,
  // and `others()` lists nothing else still awaited. Logs what it is still
  // waiting for when it starts waiting and whenever that changes. It polls
  // with its own timers, so that nothing resolves the test's promises from a
  // tail event's request, and the timers keep the test's request alive.
  async waitFor(names, others = () => []) {
    let logged = '';
    for (;;) {
      const awaited = [
        ...names.filter((key) => this.invocations.get(key)?.done !== true),
        ...others(),
      ];
      if (awaited.length === 0) return;
      const list = awaited.join(', ');
      if (list !== logged) {
        console.log(`Waiting for outcomes from: ${list}`);
        logged = list;
      }
      await new Promise((resolve) => setTimeout(resolve, POLL_MS));
    }
  }
}
