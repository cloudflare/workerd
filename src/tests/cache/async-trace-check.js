// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Checks the --async-trace output of async-trace-scenario.js: put() takes its
// operation out of adoption (TraceContext::detachAsync()), so the fetch()
// made in the same turn is the only operation its awaitIo() can adopt, and
// no turn resumes under put()'s operation. The span itself, and its parent,
// are the user spans spans-tail.js checks; this is what only the async trace
// shows.

import { deepStrictEqual, strictEqual } from 'node:assert';

export default {
  async test(ctrl, env) {
    const response = await env.TRACE_DIR.fetch('http://trace-dir/trace.ndjson');
    strictEqual(response.status, 200);
    const events = (await response.text())
      .trimEnd()
      .split('\n')
      .map((line) => JSON.parse(line));
    const puts = events.filter((e) => e.e === 'init' && e.name === 'cache_put');
    strictEqual(puts.length, 1, 'one cache_put operation');
    const [put] = puts;
    const inContext = events.filter((e) => e.ctx === put.ctx);
    const fetches = inContext.filter(
      (e) => e.e === 'init' && e.kind === 'operation' && e.name === 'fetch'
    );
    strictEqual(fetches.length, 1, 'one fetch operation');
    const causes = new Set(
      inContext.filter((e) => e.e === 'turn').map((e) => e.cause)
    );
    const end = inContext.find((e) => e.e === 'ctx_end');
    deepStrictEqual(
      {
        fetchResumes: causes.has(fetches[0].id),
        putResumes: causes.has(put.id),
        ambiguousBindings: end.ambiguousBindings,
      },
      { fetchResumes: true, putResumes: false, ambiguousBindings: 0 }
    );
  },
};
