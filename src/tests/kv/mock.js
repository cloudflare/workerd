// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The KV service behind the namespace under test. Each HTTP request the
// binding sends is recorded when it arrives, in arrival order, with its
// method, URL and headers (as the receiving Headers object lists them). Its
// body is filled in once read, or `bodyError` if reading it failed, and only
// then is it answered, with the response queued for it when it arrived: the
// next one a test queued through reset() or takeLog(). With no response
// queued, the answer is an empty 200. takeLog() waits for every body to be
// read, or for its request to end.
//
// A queued response is { status, statusText, headers, body, gzip }: `gzip`
// replaces `body` with that text gzip-compressed and a
// `Content-Encoding: gzip` header, so the binding has to decode it.
//
// A request for a key starting with `unlogged` is answered at once with an
// empty 200, without being recorded and without its body being read. It
// serves a test whose request the binding abandons, which may or may not
// reach the mock first, so that whether it does cannot leak into the log.
//
// The `delete` RPC method serves deleteBulk() and records its arguments.

import { WorkerEntrypoint } from 'cloudflare:workers';

let queue = [];
let log = [];
let reads = [];

function hex(bytes) {
  return Array.from(bytes, (b) => b.toString(16).padStart(2, '0')).join('');
}

function recordBody(entry, bytes) {
  try {
    entry.body = new TextDecoder('utf-8', {
      fatal: true,
      ignoreBOM: true,
    }).decode(bytes);
  } catch {
    entry.bodyHex = hex(bytes);
  }
}

// zlib writes the host OS into byte 9 of a gzip header (3 on Linux, 19 on
// macOS, 10 on Windows). Decoders ignore it, but a body that fails to parse
// shows it in the error message, so it is set to Unix's to make the bytes the
// same on every platform.
const GZIP_OS_OFFSET = 9;
const GZIP_OS_UNIX = 3;

async function gzip(text) {
  const stream = new Blob([text])
    .stream()
    .pipeThrough(new CompressionStream('gzip'));
  const bytes = new Uint8Array(await new Response(stream).arrayBuffer());
  bytes[GZIP_OS_OFFSET] = GZIP_OS_UNIX;
  return bytes;
}

async function makeResponse(spec) {
  const headers = new Headers(spec.headers ?? {});
  const init = { status: spec.status ?? 200, headers };
  if (spec.statusText !== undefined) init.statusText = spec.statusText;
  if (spec.gzip !== undefined) {
    headers.set('Content-Encoding', 'gzip');
    init.encodeBody = 'manual';
    return new Response(await gzip(spec.gzip), init);
  }
  return new Response(spec.body ?? null, init);
}

class BadClientRequestError extends Error {
  constructor(message, operation) {
    super(`KV ${operation} failed: 400 ${message}`);
  }
}

class KVInternalError extends Error {
  constructor(message, operation) {
    super(`KV ${operation} failed: 500 ${message}`);
  }
}

export default class KvMock extends WorkerEntrypoint {
  async fetch(request) {
    if (new URL(request.url).pathname.startsWith('/unlogged')) {
      return new Response(null);
    }
    const entry = {
      method: request.method,
      url: request.url,
      headers: [...request.headers],
    };
    log.push(entry);
    const spec = queue.shift() ?? {};
    const read = request.arrayBuffer().then(
      (buffer) => recordBody(entry, new Uint8Array(buffer)),
      (e) => {
        entry.bodyError = `${e?.name}: ${e?.message}`;
      }
    );
    reads.push(read);
    await read;
    return await makeResponse(spec);
  }

  delete(...args) {
    log.push({ rpc: 'delete', args });
    const keys = args[0];
    if (keys === 'error') {
      throw new KVInternalError('failed to delete a single key', 'DELETE');
    }
    if (Array.isArray(keys) && keys.length > 100) {
      throw new BadClientRequestError(
        'You can delete maximum of 100 keys per request',
        'DELETE'
      );
    }
    if (Array.isArray(keys) && keys.includes('error')) {
      throw new KVInternalError(
        'failed to delete a single key from batch',
        'DELETE'
      );
    }
  }

  reset(responses) {
    queue = responses;
    log = [];
    reads = [];
  }

  // Returns the requests recorded since the last reset() or takeLog() and
  // starts a new log, with `next` queued. A body whose request ended before
  // it was read (as when the binding abandons the request) is recorded as
  // a bodyError.
  async takeLog(next = []) {
    for (let n = -1; n !== reads.length;) {
      n = reads.length;
      await Promise.allSettled(reads);
    }
    for (const entry of log) {
      if (entry.rpc === undefined && !('body' in entry || 'bodyHex' in entry)) {
        entry.bodyError ??= 'the request ended before its body was read';
      }
    }
    const result = { requests: log, unusedResponses: queue.length };
    this.reset(next);
    return result;
  }

  echo(value) {
    return value;
  }
}
