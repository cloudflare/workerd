// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// What send(), sendBatch() and metrics() send and give back: content-type,
// body and serializer errors, the order in which arguments convert and
// messages serialize, delaySeconds conversion, the V8 serialization format,
// the shape of the values they resolve with, and the errors a response gives.
//
// Run by three workers whose date-gated flags differ (queue-modules.capnp):
// the one with LEGACY_FLAGS turns each of them off, and the one with
// NO_ERROR_CODES turns off only queue_expose_error_codes, as for Workers
// dated between queues_json_messages and queue_expose_error_codes.
//
// That a Durable Object's send() and sendBatch() wait for its output gate is
// not pinned here, as the suite has no Durable Object: api/output-gate-test.c++
// covers it, calling the binding from JavaScript ("queue sends wait for
// output gate").

import { deepStrictEqual } from 'node:assert';
import { env } from 'cloudflare:workers';
import { reset, respondWith, takeRequests } from 'backend';
import {
  OUT_OF_RANGE as OUT_OF_RANGE_MESSAGE,
  notOfType,
  nullStruct,
} from 'jsg-messages';

const legacy = env.LEGACY_FLAGS === true;
const exposeErrorCodes = !legacy && env.NO_ERROR_CODES !== true;

// An error's class, name and message, so that a DOMException and an Error of
// the same name tell apart.
function describe(e) {
  return { type: e.constructor.name, name: e.name, message: e.message };
}

// An error's class and name, for an error whose message is V8's wording
// (JSON.stringify(), JSON.parse(), the structured clone serializer), which
// neither queue.c++ nor JSG controls.
function describeV8(e) {
  return { type: e.constructor.name, name: e.name };
}

// How a call settles: thrown, rejected or resolved, with the error's class,
// name and message, or the value. `describeError` picks what of an error is
// pinned.
async function settle(fn, describeError = describe) {
  let promise;
  try {
    promise = fn();
  } catch (e) {
    return { thrown: describeError(e) };
  }
  try {
    return { resolved: await promise };
  } catch (e) {
    return { rejected: describeError(e) };
  }
}

// A failure before anything is sent: a rejection under
// capture_async_api_throws, a throw without it. The error is an instance of
// `type`, the class it is named for unless given.
function early(name, message, type = name) {
  const e = { type, name };
  if (message !== undefined) e.message = message;
  return legacy ? { thrown: e } : { rejected: e };
}

// A failure once the request is under way, which rejects either way.
function late(name, message, type = name) {
  return { rejected: { type, name, message } };
}

// The value a successful send or sendBatch resolves with, whose metrics are
// `metrics`.
function sent(metrics) {
  return { resolved: { metadata: { metrics } } };
}

// Metrics as C++ JSG wraps them: a timestamp of 0 means none, which
// fast_jsg_struct sets as an own property of undefined and which is absent
// without it.
function metricsOf(backlogCount, backlogBytes) {
  const metrics = { backlogCount, backlogBytes };
  if (!legacy) metrics.oldestMessageTimestamp = undefined;
  return metrics;
}

const OK = sent(metricsOf(0, 0));

// The number of bytes of a body as backend.js records it.
function byteLength(body) {
  if (body.startsWith('hex:')) return (body.length - 4) / 2;
  return new TextEncoder().encode(body).length;
}

function message(body, extra = {}) {
  return {
    method: 'POST',
    path: '/message',
    contentType: 'application/octet-stream',
    format: null,
    delay: null,
    batchCount: null,
    batchBytes: null,
    largestMsg: null,
    body,
    ...extra,
  };
}

// A batch request, whose CF-Queue-Batch-* and CF-Queue-Largest-Msg headers
// count its messages' bytes before base64, unless `extra` gives them.
function batch(messages, extra = {}) {
  const sizes = messages.map((m) => byteLength(m.body));
  return {
    method: 'POST',
    path: '/batch',
    contentType: 'application/json',
    format: null,
    delay: null,
    batchCount: String(messages.length),
    batchBytes: String(sizes.reduce((a, b) => a + b, 0)),
    largestMsg: String(Math.max(...sizes)),
    body: messages,
    ...extra,
  };
}

const METRICS_REQUEST = {
  method: 'GET',
  path: '/metrics',
  contentType: null,
  format: null,
  delay: null,
  batchCount: null,
  batchBytes: null,
  largestMsg: null,
  body: '',
};

// A message sent without a content type: V8-serialized, or JSON under
// queues_json_messages. `v8Hex` is its V8 serialization, `json` its JSON.
function defaultMessage(v8Hex, json) {
  return legacy ? message(v8Hex) : message(json, { format: 'json' });
}

// Runs each case, [name, call, outcome, requests], from a clean backend,
// and leaves it clean for the other tests, which read its batches.
// `describeError` picks what of an error is pinned.
async function runCases(cases, describeError = describe) {
  try {
    for (const [name, fn, outcome, requests] of cases) {
      reset();
      const actual = await settle(fn, describeError);
      deepStrictEqual(
        { outcome: actual, requests: takeRequests() },
        { outcome, requests },
        name
      );
    }
  } finally {
    reset();
  }
}

const UNDEFINED_BODY = early('TypeError', 'Message body cannot be undefined');

function unsupported(type) {
  return early('TypeError', `Unsupported queue message content type: ${type}`);
}

function notString(type) {
  return early(
    'TypeError',
    `Content Type "text" requires a value of type string, but received: ${type}`
  );
}

function notView(type) {
  return early(
    'TypeError',
    'Content Type "bytes" requires a value of type ArrayBufferView, but ' +
      `received: ${type}`
  );
}

// send() lowercases a content type and sends the lowercased one. sendBatch()
// validates a message's lowercased, but serializes it by the one given, so a
// content type that isn't lowercase fails there. That is a bug, kept on
// purpose: a port keeps sendBatch() failing on 'TEXT' until it is fixed on
// its own. An undefined body fails before the content type is validated.
export const contentTypeErrors = {
  async test() {
    const q = env.QUEUE;
    await runCases([
      [
        'send TEXT',
        () => q.send('a', { contentType: 'TEXT' }),
        OK,
        [message('a', { format: 'text' })],
      ],
      [
        'sendBatch TEXT',
        () => q.sendBatch([{ body: 'a', contentType: 'TEXT' }]),
        unsupported('TEXT'),
        [],
      ],
      [
        'send xml',
        () => q.send('a', { contentType: 'xml' }),
        unsupported('xml'),
        [],
      ],
      [
        'sendBatch xml',
        () => q.sendBatch([{ body: 'a', contentType: 'xml' }]),
        unsupported('xml'),
        [],
      ],
      [
        'send null content type',
        () => q.send('a', { contentType: null }),
        unsupported('null'),
        [],
      ],
      [
        'send text of a number',
        () => q.send(1, { contentType: 'text' }),
        notString('number'),
        [],
      ],
      [
        'sendBatch text of a number',
        () => q.sendBatch([{ body: 1, contentType: 'text' }]),
        notString('number'),
        [],
      ],
      [
        'send bytes of a string',
        () => q.send('s', { contentType: 'bytes' }),
        notView('string'),
        [],
      ],
      [
        'send bytes of an ArrayBuffer',
        () => q.send(new ArrayBuffer(1), { contentType: 'bytes' }),
        notView('object'),
        [],
      ],
      [
        'sendBatch bytes of a string',
        () => q.sendBatch([{ body: 's', contentType: 'bytes' }]),
        notView('string'),
        [],
      ],
      [
        'send text of a String object',
        () => q.send(new String('a'), { contentType: 'text' }),
        notString('object'),
        [],
      ],
      [
        'sendBatch text of a String object',
        () => q.sendBatch([{ body: new String('a'), contentType: 'text' }]),
        notString('object'),
        [],
      ],
      ['send undefined', () => q.send(undefined), UNDEFINED_BODY, []],
      [
        'sendBatch undefined second body',
        () =>
          q.sendBatch([
            { body: 'a', contentType: 'text' },
            { body: undefined },
          ]),
        UNDEFINED_BODY,
        [],
      ],
      [
        'send undefined of an unsupported content type',
        () => q.send(undefined, { contentType: 'xml' }),
        UNDEFINED_BODY,
        [],
      ],
      [
        'sendBatch undefined of an unsupported content type',
        () => q.sendBatch([{ body: undefined, contentType: 'xml' }]),
        UNDEFINED_BODY,
        [],
      ],
    ]);
  },
};

// A body that its serializer refuses fails the call before anything is
// sent: what a toJSON() throws, or the TypeError JSON.stringify() gives for a
// BigInt, for json, and a DataCloneError DOMException for a value V8 can't
// clone under v8. The last two have V8's wording, so only their class and
// name are pinned. In a batch, the messages before it serialize first.
export const serializerErrors = {
  async test() {
    const q = env.QUEUE;
    const throwingJson = () => ({
      toJSON() {
        throw new Error('toJSON failed');
      },
    });
    const TOJSON = early('Error', 'toJSON failed');
    const BIGINT = early('TypeError');
    const DATA_CLONE = early('DataCloneError', undefined, 'DOMException');
    await runCases([
      [
        'send json of a throwing toJSON',
        () => q.send(throwingJson(), { contentType: 'json' }),
        TOJSON,
        [],
      ],
      [
        'sendBatch json of a throwing toJSON',
        () => q.sendBatch([{ body: throwingJson(), contentType: 'json' }]),
        TOJSON,
        [],
      ],
    ]);
    await runCases(
      [
        [
          'send json of a BigInt',
          () => q.send(1n, { contentType: 'json' }),
          BIGINT,
          [],
        ],
        [
          'sendBatch json of a BigInt',
          () => q.sendBatch([{ body: 1n, contentType: 'json' }]),
          BIGINT,
          [],
        ],
        [
          'send v8 of a function',
          () => q.send(() => 1, { contentType: 'v8' }),
          DATA_CLONE,
          [],
        ],
        [
          'sendBatch v8 of a function',
          () => q.sendBatch([{ body: () => 1, contentType: 'v8' }]),
          DATA_CLONE,
          [],
        ],
        [
          'send v8 of a symbol',
          () => q.send(Symbol('s'), { contentType: 'v8' }),
          DATA_CLONE,
          [],
        ],
        [
          'sendBatch v8 of a symbol',
          () => q.sendBatch([{ body: Symbol('s'), contentType: 'v8' }]),
          DATA_CLONE,
          [],
        ],
      ],
      describeV8
    );

    try {
      reset();
      const log = [];
      const messages = [
        {
          body: {
            toJSON() {
              log.push('toJSON 0');
              return 0;
            },
          },
          contentType: 'json',
        },
        {
          body: {
            toJSON() {
              log.push('toJSON 1');
              throw new Error('toJSON failed');
            },
          },
          contentType: 'json',
        },
        {
          body: {
            toJSON() {
              log.push('toJSON 2');
              return 2;
            },
          },
          contentType: 'json',
        },
      ];
      deepStrictEqual(
        {
          outcome: await settle(() => q.sendBatch(messages)),
          log,
          requests: takeRequests(),
        },
        { outcome: TOJSON, log: ['toJSON 0', 'toJSON 1'], requests: [] },
        'sendBatch serializes in order and stops at the failing message'
      );
    } finally {
      reset();
    }
  },
};

// C++ JSG converts every argument before the method runs, each struct's
// fields in declaration order, each field's value as it is read. So send()'s
// options convert before its body is checked, and sendBatch() converts every
// message and its options before it serializes message 0, then checks
// message 1.
export const argumentOrder = {
  async test() {
    try {
      reset();
      let log = [];
      const options = {
        get contentType() {
          log.push('get contentType');
          return {
            toString() {
              log.push('toString contentType');
              return 'text';
            },
          };
        },
        get delaySeconds() {
          log.push('get delaySeconds');
          return {
            valueOf() {
              log.push('valueOf delaySeconds');
              return 1;
            },
          };
        },
      };
      deepStrictEqual(
        {
          outcome: await settle(() => env.QUEUE.send(undefined, options)),
          log,
          requests: takeRequests(),
        },
        {
          outcome: UNDEFINED_BODY,
          log: [
            'get contentType',
            'toString contentType',
            'get delaySeconds',
            'valueOf delaySeconds',
          ],
          requests: [],
        },
        'send'
      );

      reset();
      log = [];
      const loggingMessage = (i, body, contentType) => ({
        get body() {
          log.push(`get body ${i}`);
          return body;
        },
        get contentType() {
          log.push(`get contentType ${i}`);
          return contentType;
        },
        get delaySeconds() {
          log.push(`get delaySeconds ${i}`);
          return undefined;
        },
      });
      const json = {
        toJSON() {
          log.push('toJSON 0');
          return 0;
        },
      };
      const batchOptions = {
        get delaySeconds() {
          log.push('get delaySeconds options');
          return undefined;
        },
      };
      const messages = [
        loggingMessage(0, json, 'json'),
        loggingMessage(1, undefined, 'text'),
      ];
      deepStrictEqual(
        {
          outcome: await settle(() =>
            env.QUEUE.sendBatch(messages, batchOptions)
          ),
          log,
          requests: takeRequests(),
        },
        {
          outcome: UNDEFINED_BODY,
          log: [
            'get body 0',
            'get contentType 0',
            'get delaySeconds 0',
            'get body 1',
            'get contentType 1',
            'get delaySeconds 1',
            'get delaySeconds options',
            'toJSON 0',
          ],
          requests: [],
        },
        'sendBatch'
      );
    } finally {
      reset();
    }
  },
};

const OUT_OF_RANGE = early('TypeError', OUT_OF_RANGE_MESSAGE);

// delaySeconds converts as a C++ int: truncated, 0 for a value that isn't
// finite, and a TypeError out of the int32 range. Web IDL's `long` would
// wrap a value outside int32 modulo 2^32 rather than throw; this pins JSG's
// conversion. It is sent as the X-Msg-Delay-Secs header of send() and of a
// batch, and as each batch message's delaySecs.
export const delaySeconds = {
  async test() {
    const q = env.QUEUE;
    const send = (value) => () =>
      q.send('a', { contentType: 'text', delaySeconds: value });
    const sentWithDelay = (delay) => [message('a', { format: 'text', delay })];
    await runCases([
      ['1.5', send(1.5), OK, sentWithDelay('1')],
      ["'2'", send('2'), OK, sentWithDelay('2')],
      ['-1', send(-1), OK, sentWithDelay('-1')],
      ['-0.5', send(-0.5), OK, sentWithDelay('0')],
      ['NaN', send(NaN), OK, sentWithDelay('0')],
      ['Infinity', send(Infinity), OK, sentWithDelay('0')],
      ['null', send(null), OK, sentWithDelay('0')],
      ['2 ** 31', send(2 ** 31), OUT_OF_RANGE, []],
      ['-(2 ** 31) - 1', send(-(2 ** 31) - 1), OUT_OF_RANGE, []],
      [
        'sendBatch',
        () =>
          q.sendBatch(
            [
              { body: 'a', contentType: 'text', delaySeconds: 1.5 },
              { body: 'b', contentType: 'text', delaySeconds: '2' },
              { body: 'c', contentType: 'text', delaySeconds: NaN },
            ],
            { delaySeconds: -1 }
          ),
        OK,
        [
          batch(
            [
              { body: 'a', contentType: 'text', delaySecs: 1 },
              { body: 'b', contentType: 'text', delaySecs: 2 },
              { body: 'c', contentType: 'text', delaySecs: 0 },
            ],
            { delay: '-1' }
          ),
        ],
      ],
      [
        'sendBatch out of range',
        () => q.sendBatch([{ body: 'a', delaySeconds: 2 ** 31 }]),
        OUT_OF_RANGE,
        [],
      ],
      [
        'sendBatch options out of range',
        () =>
          q.sendBatch([{ body: 'a', contentType: 'text' }], {
            delaySeconds: 2 ** 31,
          }),
        OUT_OF_RANGE,
        [],
      ],
    ]);
  },
};

// "send-val" serialized by V8 at wire format version 15: FF 0F, then a
// one-byte string's tag and length, then its bytes. This pin is what guards
// queue.c++ asking for version 15 explicitly: V8's default is no longer 15,
// so a serializer that left the version out would send other bytes. Its body
// is an ASCII string, whose v15 encoding cannot change without breaking
// stored messages.
const V8_SEND_VAL = 'hex:ff0f220873656e642d76616c';

// A message without a content type is V8-serialized, or JSON under
// queues_json_messages; a batch message then has no contentType, or "json".
export const defaultFormat = {
  async test() {
    const q = env.QUEUE;
    await runCases([
      [
        'send',
        () => q.send('send-val'),
        OK,
        [
          legacy
            ? message(V8_SEND_VAL)
            : message('"send-val"', { format: 'json' }),
        ],
      ],
      [
        'sendBatch',
        () => q.sendBatch([{ body: 'send-val' }]),
        OK,
        [
          batch([
            legacy
              ? { body: V8_SEND_VAL }
              : { body: '"send-val"', contentType: 'json' },
          ]),
        ],
      ],
      [
        'send json',
        () => q.send({ a: [1, 'b'] }, { contentType: 'json' }),
        OK,
        [message('{"a":[1,"b"]}', { format: 'json' })],
      ],
      [
        'sendBatch json',
        () => q.sendBatch([{ body: { a: [1, 'b'] }, contentType: 'json' }]),
        OK,
        [batch([{ body: '{"a":[1,"b"]}', contentType: 'json' }])],
      ],
      [
        'send v8',
        () => q.send('send-val', { contentType: 'v8' }),
        OK,
        [message(V8_SEND_VAL, { format: 'v8' })],
      ],
      [
        'sendBatch v8',
        () => q.sendBatch([{ body: 'send-val', contentType: 'v8' }]),
        OK,
        [batch([{ body: V8_SEND_VAL, contentType: 'v8' }])],
      ],
    ]);
  },
};

// The resolved values keep only the fields C++ declares, as plain objects.
// Each count is read with JSG's conversion of a C++ double, ToNumber, so a
// missing count is NaN: JSG's conversion, which users can see.
export const resolvedValues = {
  async test() {
    try {
      const q = env.QUEUE;
      const extra = JSON.stringify({
        metadata: {
          metrics: {
            backlogCount: 1,
            backlogBytes: 2,
            oldestMessageTimestamp: 0,
            extra: 1,
          },
          extra: 1,
        },
        extra: 1,
      });
      const missing = JSON.stringify({ metadata: { metrics: {} } });
      const cases = [
        [
          'send',
          () => q.send('a', { contentType: 'text' }),
          extra,
          metricsOf(1, 2),
        ],
        [
          'sendBatch',
          () => q.sendBatch([{ body: 'a', contentType: 'text' }]),
          extra,
          metricsOf(1, 2),
        ],
        [
          'send without counts',
          () => q.send('a', { contentType: 'text' }),
          missing,
          metricsOf(NaN, NaN),
        ],
      ];
      for (const [name, fn, body, metrics] of cases) {
        reset();
        respondWith({ body });
        deepStrictEqual(await settle(fn), sent(metrics), name);
      }

      reset();
      respondWith({
        body: JSON.stringify({
          backlogCount: 3,
          backlogBytes: 4,
          oldestMessageTimestamp: 0,
          extra: 1,
        }),
      });
      deepStrictEqual(
        await settle(() => q.metrics()),
        { resolved: metricsOf(3, 4) },
        'metrics'
      );

      reset();
      respondWith({ body: '{}' });
      deepStrictEqual(
        await settle(() => q.metrics()),
        { resolved: metricsOf(NaN, NaN) },
        'metrics without counts'
      );
    } finally {
      reset();
    }
  },
};

// A response body of null where the C++ struct `type` is expected. The
// message names the C++ struct, which a port reproduces (jsg-messages.js).
function nullMessage(type) {
  return late('TypeError', nullStruct(type));
}

// A response body that isn't JSON fails as JSON.parse() does; one that is
// JSON but not an object fails with its text appended to the message; null,
// or an object without metadata, fails as a JSG struct does. Two accidents
// of queue.c++ are kept on purpose: the text follows the message with no
// separator ("...send response1"), and sendBatch()'s message says "send
// response", as send()'s does.
//
// Any status but 200, even another 2xx, fails with the status text, or
// under queue_expose_error_codes with the CF-Queues-Error-Cause and
// CF-Queues-Error-Code headers, as "cause (code)", each defaulting on its own
// to "Unknown Internal Error" and 15000; metrics() always uses the headers.
export const responseErrors = {
  async test() {
    try {
      const q = env.QUEUE;
      const send = () => q.send('a', { contentType: 'text' });
      const sendBatch = () => q.sendBatch([{ body: 'a', contentType: 'text' }]);
      const metrics = () => q.metrics();
      const UNAVAILABLE = { status: 503, statusText: 'Service Unavailable' };
      const UNKNOWN = late('Error', 'Unknown Internal Error (15000)');
      const CAUSE = 'Service temporarily unavailable';
      const withHeaders = (headers) => ({ ...UNAVAILABLE, headers });
      const BOTH = withHeaders({
        'CF-Queues-Error-Cause': CAUSE,
        'CF-Queues-Error-Code': '10503',
      });
      const CAUSE_ONLY = withHeaders({ 'CF-Queues-Error-Cause': CAUSE });
      const CODE_ONLY = withHeaders({ 'CF-Queues-Error-Code': '10503' });
      const CREATED = {
        status: 201,
        statusText: 'Created',
        body: JSON.stringify({ metadata: { metrics: {} } }),
      };
      // What send() and sendBatch() reject with for a failed response:
      // `headersMessage` under queue_expose_error_codes, else the status
      // text.
      const failure = (method, statusText, headersMessage) =>
        late(
          'Error',
          exposeErrorCodes
            ? headersMessage
            : `Queue ${method} failed: ${statusText}`
        );
      const cases = [
        [
          'send 1',
          send,
          { body: '1' },
          late('Error', 'Failed to parse queue send response1'),
        ],
        [
          'sendBatch "x"',
          sendBatch,
          { body: '"x"' },
          late('Error', 'Failed to parse queue send response"x"'),
        ],
        [
          'metrics true',
          metrics,
          { body: 'true' },
          late('Error', 'Failed to parse queue metrics responsetrue'),
        ],
        ['send null', send, { body: 'null' }, nullMessage('SendResponse')],
        [
          'sendBatch null',
          sendBatch,
          { body: 'null' },
          nullMessage('SendBatchResponse'),
        ],
        ['metrics null', metrics, { body: 'null' }, nullMessage('Metrics')],
        ['send {}', send, { body: '{}' }, nullMessage('SendMetadata')],
        [
          'sendBatch {}',
          sendBatch,
          { body: '{}' },
          nullMessage('SendBatchMetadata'),
        ],
        [
          'send 503',
          send,
          UNAVAILABLE,
          !exposeErrorCodes
            ? late('Error', 'Queue send failed: Service Unavailable')
            : UNKNOWN,
        ],
        [
          'sendBatch 503',
          sendBatch,
          UNAVAILABLE,
          !exposeErrorCodes
            ? late('Error', 'Queue sendBatch failed: Service Unavailable')
            : UNKNOWN,
        ],
        ['metrics 503', metrics, UNAVAILABLE, UNKNOWN],
        [
          'send 503 with cause and code',
          send,
          BOTH,
          failure('send', 'Service Unavailable', `${CAUSE} (10503)`),
        ],
        [
          'sendBatch 503 with cause and code',
          sendBatch,
          BOTH,
          failure('sendBatch', 'Service Unavailable', `${CAUSE} (10503)`),
        ],
        [
          'metrics 503 with cause and code',
          metrics,
          BOTH,
          late('Error', `${CAUSE} (10503)`),
        ],
        [
          'send 503 with cause only',
          send,
          CAUSE_ONLY,
          failure('send', 'Service Unavailable', `${CAUSE} (15000)`),
        ],
        [
          'sendBatch 503 with code only',
          sendBatch,
          CODE_ONLY,
          failure(
            'sendBatch',
            'Service Unavailable',
            'Unknown Internal Error (10503)'
          ),
        ],
        [
          'metrics 503 with cause only',
          metrics,
          CAUSE_ONLY,
          late('Error', `${CAUSE} (15000)`),
        ],
        [
          'metrics 503 with code only',
          metrics,
          CODE_ONLY,
          late('Error', 'Unknown Internal Error (10503)'),
        ],
        [
          'send 201',
          send,
          CREATED,
          failure('send', 'Created', 'Unknown Internal Error (15000)'),
        ],
        [
          'sendBatch 201',
          sendBatch,
          CREATED,
          failure('sendBatch', 'Created', 'Unknown Internal Error (15000)'),
        ],
        ['metrics 201', metrics, CREATED, UNKNOWN],
      ];
      for (const [name, fn, response, outcome] of cases) {
        reset();
        respondWith(response);
        deepStrictEqual(await settle(fn), outcome, name);
      }

      // V8's JSON.parse() message is V8's, so only the error's class and
      // name are pinned.
      for (const [name, fn] of [
        ['send', send],
        ['sendBatch', sendBatch],
        ['metrics', metrics],
      ]) {
        reset();
        respondWith({ body: 'not json' });
        deepStrictEqual(
          await settle(fn, describeV8),
          { rejected: { type: 'SyntaxError', name: 'SyntaxError' } },
          `${name} not json`
        );
      }
    } finally {
      reset();
    }
  },
};

// An 8-byte buffer holding f0 to f7, so that backend.js records its bytes as
// hex.
function bytesBuffer(options) {
  return filled(new ArrayBuffer(8, options));
}

// bytesBuffer() as a SharedArrayBuffer.
function sharedBytesBuffer(options) {
  return filled(new SharedArrayBuffer(8, options));
}

function filled(buffer) {
  new Uint8Array(buffer).set([0xf0, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7]);
  return buffer;
}

// A bytes body sends the bytes its view covers, whatever its type, and not
// the rest of its buffer. A batch counts them before base64.
export const bytesBodies = {
  async test() {
    const q = env.QUEUE;
    await runCases([
      [
        'send a view onto part of a buffer',
        () =>
          q.send(new Uint8Array(bytesBuffer(), 2, 3), { contentType: 'bytes' }),
        OK,
        [message('hex:f2f3f4', { format: 'bytes' })],
      ],
      [
        'send a DataView',
        () =>
          q.send(new DataView(bytesBuffer(), 1, 5), { contentType: 'bytes' }),
        OK,
        [message('hex:f1f2f3f4f5', { format: 'bytes' })],
      ],
      [
        'sendBatch a view onto part of a buffer',
        () =>
          q.sendBatch([
            { body: new Uint8Array(bytesBuffer(), 2, 3), contentType: 'bytes' },
          ]),
        OK,
        [
          batch([{ body: 'hex:f2f3f4', contentType: 'bytes' }], {
            batchCount: '1',
            batchBytes: '3',
            largestMsg: '3',
          }),
        ],
      ],
      [
        'sendBatch views of a resizable buffer, a DataView and a Uint16Array',
        () =>
          q.sendBatch([
            {
              body: new Uint8Array(bytesBuffer({ maxByteLength: 16 }), 2, 3),
              contentType: 'bytes',
            },
            { body: new DataView(bytesBuffer(), 1, 5), contentType: 'bytes' },
            {
              body: new Uint16Array(bytesBuffer(), 2, 2),
              contentType: 'bytes',
            },
          ]),
        OK,
        [
          batch(
            [
              { body: 'hex:f2f3f4', contentType: 'bytes' },
              { body: 'hex:f1f2f3f4f5', contentType: 'bytes' },
              { body: 'hex:f2f3f4f5', contentType: 'bytes' },
            ],
            { batchCount: '3', batchBytes: '12', largestMsg: '5' }
          ),
        ],
      ],
    ]);
  },
};

// send() detaches the buffer of a bytes body, when it is detachable, before
// it returns; sendBatch() leaves it attached. A SharedArrayBuffer is not
// detachable, so send() copies it. sendBatch() reads a message's bytes only
// once every message has serialized, so a later message's serialization can
// change an earlier message's bytes. That is current behaviour, pinned so
// that a port notices, not a contract. sendBatch() copies the bytes of a
// buffer that can be resized or grown when it serializes the message, so
// changes made after that are not sent.
export const bufferDetachment = {
  async test() {
    const q = env.QUEUE;
    // A SharedArrayBuffer has no `detached`.
    const state = (buffer, view) => ({
      ...('detached' in buffer ? { detached: buffer.detached } : {}),
      bufferLength: buffer.byteLength,
      viewLength: view.byteLength,
    });
    // send() of a view onto bytes 2 to 4 of `buffer`, with the buffer's state
    // right after send() returns.
    const sendView = async (buffer) => {
      reset();
      const view = new Uint8Array(buffer, 2, 3);
      const promise = q.send(view, { contentType: 'bytes' });
      const after = state(buffer, view);
      return {
        outcome: await settle(() => promise),
        after,
        requests: takeRequests(),
      };
    };
    // sendBatch() of a view onto bytes 2 to 4 of `buffer`, then of a message
    // whose serialization sets byte 2 to 0 and grows the buffer to 16 bytes
    // when it can grow.
    const sendBatchThenChange = async (buffer) => {
      reset();
      const bytes = new Uint8Array(buffer);
      const view = new Uint8Array(buffer, 2, 3);
      const messages = [
        { body: view, contentType: 'bytes' },
        {
          body: {
            toJSON() {
              bytes[2] = 0;
              if (buffer.resizable) buffer.resize(16);
              if (buffer.growable) buffer.grow(16);
              return 1;
            },
          },
          contentType: 'json',
        },
      ];
      const outcome = await settle(() => q.sendBatch(messages));
      return {
        outcome,
        after: state(buffer, view),
        requests: takeRequests(),
      };
    };
    const sentBytes = (body) => [message(body, { format: 'bytes' })];
    const sentThenChanged = (body) => [
      batch([
        { body, contentType: 'bytes' },
        { body: '1', contentType: 'json' },
      ]),
    ];
    try {
      reset();
      let buffer = bytesBuffer();
      let view = new Uint8Array(buffer, 2, 3);
      let promise = q.send(view, { contentType: 'bytes' });
      let after = state(buffer, view);
      deepStrictEqual(
        {
          outcome: await settle(() => promise),
          after,
          requests: takeRequests(),
        },
        {
          outcome: OK,
          after: { detached: true, bufferLength: 0, viewLength: 0 },
          requests: [message('hex:f2f3f4', { format: 'bytes' })],
        },
        'send'
      );

      // A WebAssembly memory's buffer can't be detached, so it is copied.
      reset();
      const memory = new WebAssembly.Memory({ initial: 1 });
      view = new Uint8Array(memory.buffer, 2, 3);
      view.set([0xf2, 0xf3, 0xf4]);
      promise = q.send(view, { contentType: 'bytes' });
      after = state(memory.buffer, view);
      deepStrictEqual(
        {
          outcome: await settle(() => promise),
          after,
          requests: takeRequests(),
        },
        {
          outcome: OK,
          after: { detached: false, bufferLength: 65536, viewLength: 3 },
          requests: [message('hex:f2f3f4', { format: 'bytes' })],
        },
        'send of a WebAssembly memory'
      );

      deepStrictEqual(
        await sendView(bytesBuffer({ maxByteLength: 16 })),
        {
          outcome: OK,
          after: { detached: true, bufferLength: 0, viewLength: 0 },
          requests: sentBytes('hex:f2f3f4'),
        },
        'send of a resizable buffer'
      );

      deepStrictEqual(
        await sendView(sharedBytesBuffer()),
        {
          outcome: OK,
          after: { bufferLength: 8, viewLength: 3 },
          requests: sentBytes('hex:f2f3f4'),
        },
        'send of a SharedArrayBuffer'
      );

      deepStrictEqual(
        await sendView(sharedBytesBuffer({ maxByteLength: 16 })),
        {
          outcome: OK,
          after: { bufferLength: 8, viewLength: 3 },
          requests: sentBytes('hex:f2f3f4'),
        },
        'send of a growable SharedArrayBuffer'
      );

      reset();
      buffer = bytesBuffer();
      view = new Uint8Array(buffer, 2, 3);
      promise = q.sendBatch([{ body: view, contentType: 'bytes' }]);
      after = state(buffer, view);
      deepStrictEqual(
        {
          outcome: await settle(() => promise),
          after,
          requests: takeRequests(),
        },
        {
          outcome: OK,
          after: { detached: false, bufferLength: 8, viewLength: 3 },
          requests: [batch([{ body: 'hex:f2f3f4', contentType: 'bytes' }])],
        },
        'sendBatch'
      );

      reset();
      buffer = bytesBuffer();
      const bytes = new Uint8Array(buffer);
      const messages = [
        { body: new Uint8Array(buffer, 2, 3), contentType: 'bytes' },
        {
          body: {
            toJSON() {
              bytes[2] = 0;
              return 1;
            },
          },
          contentType: 'json',
        },
      ];
      deepStrictEqual(
        {
          outcome: await settle(() => q.sendBatch(messages)),
          requests: takeRequests(),
        },
        {
          outcome: OK,
          requests: [
            batch([
              { body: 'hex:00f3f4', contentType: 'bytes' },
              { body: '1', contentType: 'json' },
            ]),
          ],
        },
        'sendBatch sends bytes a later message changed'
      );

      deepStrictEqual(
        await sendBatchThenChange(bytesBuffer({ maxByteLength: 16 })),
        {
          outcome: OK,
          after: { detached: false, bufferLength: 16, viewLength: 3 },
          requests: sentThenChanged('hex:f2f3f4'),
        },
        'sendBatch copies a resizable buffer before a later message changes it'
      );

      deepStrictEqual(
        await sendBatchThenChange(sharedBytesBuffer()),
        {
          outcome: OK,
          after: { bufferLength: 8, viewLength: 3 },
          requests: sentThenChanged('hex:00f3f4'),
        },
        'sendBatch sends SharedArrayBuffer bytes a later message changed'
      );

      deepStrictEqual(
        await sendBatchThenChange(sharedBytesBuffer({ maxByteLength: 16 })),
        {
          outcome: OK,
          after: { bufferLength: 16, viewLength: 3 },
          requests: sentThenChanged('hex:f2f3f4'),
        },
        'sendBatch copies a growable SharedArrayBuffer before a later ' +
          'message changes it'
      );
    } finally {
      reset();
    }
  },
};

// A text body is sent as UTF-8. A lone surrogate becomes U+FFFD. The text
// ends at its first NUL character, as queue.c++ reads it as a C string: a
// bug, kept on purpose. A json body is what JSON.stringify() gives, and for
// a value that has no JSON, such as a function, the text "undefined", which
// is not JSON: a bug, kept on purpose.
export const textBodies = {
  async test() {
    const q = env.QUEUE;
    const text = (body) => () => q.send(body, { contentType: 'text' });
    await runCases([
      [
        'send non-ASCII',
        text('zażółć'),
        OK,
        [message('hex:7a61c5bcc3b3c582c487', { format: 'text' })],
      ],
      [
        'sendBatch non-ASCII',
        () => q.sendBatch([{ body: 'zażółć', contentType: 'text' }]),
        OK,
        [
          batch([{ body: 'hex:7a61c5bcc3b3c582c487', contentType: 'text' }], {
            batchBytes: '10',
            largestMsg: '10',
          }),
        ],
      ],
      [
        'send a lone surrogate',
        text('a\ud800b'),
        OK,
        [message('hex:61efbfbd62', { format: 'text' })],
      ],
      [
        'sendBatch a lone surrogate',
        () => q.sendBatch([{ body: 'a\ud800b', contentType: 'text' }]),
        OK,
        [batch([{ body: 'hex:61efbfbd62', contentType: 'text' }])],
      ],
      ['send a NUL', text('a\0b'), OK, [message('a', { format: 'text' })]],
      [
        'sendBatch a NUL',
        () => q.sendBatch([{ body: 'a\0b', contentType: 'text' }]),
        OK,
        [batch([{ body: 'a', contentType: 'text' }])],
      ],
      [
        'send json of a function',
        () => q.send(() => 1, { contentType: 'json' }),
        OK,
        [message('undefined', { format: 'json' })],
      ],
      [
        'sendBatch json of a function',
        () => q.sendBatch([{ body: () => 1, contentType: 'json' }]),
        OK,
        [batch([{ body: 'undefined', contentType: 'json' }])],
      ],
    ]);
  },
};

// Options of null are no options. A primitive fails to convert.
export const optionValues = {
  async test() {
    const q = env.QUEUE;
    const notOptions = (method, type) =>
      early('TypeError', notOfType(method, 2, type));
    await runCases([
      [
        'send null',
        () => q.send('a', null),
        OK,
        [defaultMessage('hex:ff0f220161', '"a"')],
      ],
      [
        'send a string',
        () => q.send('a', 'text'),
        notOptions('send', 'SendOptions'),
        [],
      ],
      [
        'sendBatch null',
        () => q.sendBatch([{ body: 'a', contentType: 'text' }], null),
        OK,
        [batch([{ body: 'a', contentType: 'text' }])],
      ],
      [
        'sendBatch a number',
        () => q.sendBatch([{ body: 'a', contentType: 'text' }], 1),
        notOptions('sendBatch', 'SendBatchOptions'),
        [],
      ],
    ]);
  },
};

// Each call's method, path and Content-Type, and a batch's counts.
export const requestHeaders = {
  async test() {
    const q = env.QUEUE;
    await runCases([
      [
        'metrics',
        () => {
          respondWith({ body: '{"backlogCount":0,"backlogBytes":0}' });
          return q.metrics();
        },
        { resolved: metricsOf(0, 0) },
        [METRICS_REQUEST],
      ],
      [
        'send',
        () => q.send('a', { contentType: 'text' }),
        OK,
        [
          {
            method: 'POST',
            path: '/message',
            contentType: 'application/octet-stream',
            format: 'text',
            delay: null,
            batchCount: null,
            batchBytes: null,
            largestMsg: null,
            body: 'a',
          },
        ],
      ],
      [
        'sendBatch',
        () =>
          q.sendBatch([
            { body: 'a', contentType: 'text' },
            { body: 'bcd', contentType: 'text' },
          ]),
        OK,
        [
          {
            method: 'POST',
            path: '/batch',
            contentType: 'application/json',
            format: null,
            delay: null,
            batchCount: '2',
            batchBytes: '4',
            largestMsg: '3',
            body: [
              { body: 'a', contentType: 'text' },
              { body: 'bcd', contentType: 'text' },
            ],
          },
        ],
      ],
    ]);
  },
};

// A non-zero oldestMessageTimestamp is a Date of that many milliseconds,
// truncated to a whole millisecond. The truncation is JSG's conversion of a
// kj::Date, which users can see.
export const timestamps = {
  async test() {
    const q = env.QUEUE;
    const TS = 1700000000123;
    const describeTs = (ts) => ({
      isDate: ts instanceof Date,
      time: ts instanceof Date ? ts.getTime() : ts,
    });
    const metrics = (oldestMessageTimestamp) => ({
      backlogCount: 1,
      backlogBytes: 2,
      oldestMessageTimestamp,
    });
    const cases = [
      [
        'send',
        () => q.send('a', { contentType: 'text' }),
        { metadata: { metrics: metrics(TS) } },
        (r) => r.metadata.metrics.oldestMessageTimestamp,
      ],
      [
        'sendBatch',
        () => q.sendBatch([{ body: 'a', contentType: 'text' }]),
        { metadata: { metrics: metrics(TS) } },
        (r) => r.metadata.metrics.oldestMessageTimestamp,
      ],
      [
        'metrics',
        () => q.metrics(),
        metrics(TS),
        (r) => r.oldestMessageTimestamp,
      ],
      [
        'metrics with a fraction',
        () => q.metrics(),
        metrics(TS + 0.9),
        (r) => r.oldestMessageTimestamp,
      ],
    ];
    try {
      for (const [name, fn, body, pick] of cases) {
        reset();
        respondWith({ body: JSON.stringify(body) });
        deepStrictEqual(
          describeTs(pick(await fn())),
          { isDate: true, time: TS },
          name
        );
      }
    } finally {
      reset();
    }
  },
};
