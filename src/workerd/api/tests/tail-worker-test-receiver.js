// Copyright (c) 2017-2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import * as assert from 'node:assert';

let resposeMap = new Map();
let completedTraces = new Set();

export default {
  // https://developers.cloudflare.com/workers/observability/logs/tail-workers/
  tailStream(event, env, ctx) {
    // Onset event, must be singleton

    // Set inner spanId to zero to have deterministic output.
    event.event.spanId = '0000000000000000';

    resposeMap.set(event.spanContext.traceId, JSON.stringify(event.event));
    return (event) => {
      let cons = resposeMap.get(event.spanContext.traceId);
      resposeMap.set(
        event.spanContext.traceId,
        cons + JSON.stringify(event.event)
      );
      if (event.event.type === 'outcome') {
        completedTraces.add(event.spanContext.traceId);
      }
    };
  },
};

export const test = {
  async test() {
    // The shared tail worker we configured only produces onset and outcome events, so every trace is identical here.
    // Number of traces based on how often main tail worker is invoked from previous tests
    let numTraces = 55;

    // Prior tests resolve once their handler returns, while outcome propagation across
    // subject -> log -> receiver (plus debug per-request GC passes during drain) can exceed a
    // single 50ms wait. Poll until all expected traces report their outcome, bounded at ~5s so
    // a missing trace or outcome still fails the assertion below.
    for (let i = 0; i < 100; i++) {
      await scheduler.wait(50);
      if (
        resposeMap.size >= numTraces &&
        completedTraces.size >= resposeMap.size
      ) {
        break;
      }
    }

    let basicTrace =
      '{"type":"onset","executionModel":"stateless","spanId":"0000000000000000","scriptTags":[],"info":{"type":"trace","traces":[]}}{"type":"return"}{"type":"outcome","outcome":"ok","cpuTime":0,"wallTime":0}';
    assert.deepStrictEqual(
      Array.from(resposeMap.values()),
      Array.from({ length: numTraces }, () => basicTrace)
    );
  },
};
