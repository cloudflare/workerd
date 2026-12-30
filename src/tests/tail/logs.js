// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Logs, exceptions and diagnostics channel events, the trace's size limit,
// and the outcome of a fetch whose handler throws.

import { item } from 'harness';
import {
  assertItem,
  diagnostic,
  exception,
  fetchInfo,
  kFrames,
  log,
  producerFetch,
  producerKey,
} from 'expected';
import { enhancedErrorSerialization, fastJsgStruct } from 'which-impl';

// A log's message is the array of console.log()'s arguments, encoded as
// JSON where they can be, as strings where they can't, as {} where that
// throws, and undefined as null. errorInfo has a slot per argument when
// any is a native Error.
export const logs = {
  async test() {
    assertItem(await item('logs', producerKey('logs')), {
      logs: [
        log('debug', ['debug']),
        log('info', ['info']),
        log('log', ['log', 1, true, null, { a: [1, 'b'] }]),
        log('warn', ['warn']),
        log('error', ['error']),
        log('log', [
          null,
          '() => {}',
          {},
          '10',
          {},
          '[object Map]',
          '[object Promise]',
          '1970-01-01T00:00:00.000Z',
          'custom',
        ]),
        log('log', []),
        log(
          'error',
          ['context:', 'RangeError: out of range', { plain: 1 }],
          [
            null,
            { name: 'RangeError', message: 'out of range', stack: kFrames },
            null,
          ]
        ),
        // An Error without a stack.
        log(
          'error',
          ['Error: no stack'],
          [
            fastJsgStruct
              ? { name: 'Error', message: 'no stack', stack: undefined }
              : { name: 'Error', message: 'no stack' },
          ]
        ),
      ],
      event: producerFetch('logs'),
    });
  },
};

// An Error's stack leaves out its first line; a thrown value that isn't an
// Error has none. Without enhanced_error_serialization, name is the Error's
// class's, even where the handler set another. A thrown object's name and
// message are its own. A handler that throws sends no response, so the
// event has none, and makes the outcome exception; a rejection in
// waitUntil() is recorded as an exception, but the outcome is the
// handler's.
export const exceptions = {
  async test() {
    const thrown = {
      'throw-error': exception('TypeError', 'thrown', kFrames),
      'throw-string': exception('Error', 'a string'),
      'throw-object': exception('NotAnError', 'object'),
      // The stack's first line is left out only where it starts with the
      // name.
      'throw-custom-name': enhancedErrorSerialization
        ? exception('CustomName', 'renamed', kFrames)
        : exception('Error', 'renamed', `CustomName: renamed\n${kFrames}`),
    };
    for (const [route, e] of Object.entries(thrown)) {
      assertItem(await item('throws', producerKey(route)), {
        outcome: 'exception',
        exceptions: [e],
        event: fetchInfo(`http://producer/${route}`),
      });
    }
    assertItem(await item('throws', producerKey('reject-in-wait-until')), {
      exceptions: [exception('RangeError', 'rejected', kFrames)],
      event: producerFetch('reject-in-wait-until'),
    });
  },
};

// A message is what structuredClone() makes of the published value, a
// placeholder where it can't be cloned, and undefined for undefined.
export const diagnosticsChannelEvents = {
  async test() {
    assertItem(await item('diagnostics', producerKey('diagnostics')), {
      diagnosticsChannelEvents: [
        diagnostic('tail:object', { key: 'value', nested: [1] }),
        diagnostic('tail:string', 'text'),
        diagnostic('tail:undefined', undefined),
        diagnostic(
          'tail:not-cloneable',
          '[[ Diagnostic event was not serializable ]]'
        ),
      ],
      event: producerFetch('diagnostics'),
    });
  },
};

// Past 256 KiB, a trace stops recording logs, exceptions and diagnostics
// channel events, records one entry saying so, and is truncated. An
// exception's message is cut to 4 KiB, and its stack dropped.
export const truncated = {
  async test() {
    const over = async (route, entries) =>
      assertItem(await item('limits', producerKey(route)), {
        truncated: true,
        ...entries,
        event: producerFetch(route),
      });
    await over('logs-over-limit', {
      logs: [
        log('log', ['first']),
        log('warn', [
          'Log size limit exceeded: More than 256KB of data (across console.log statements, ' +
            'exception, request metadata and headers) was logged during a single request. ' +
            'Subsequent data for this request will not be recorded in logs, appear when ' +
            "tailing this Worker's logs, or in Tail Workers.",
        ]),
      ],
    });
    await over('diagnostics-over-limit', {
      diagnosticsChannelEvents: [
        diagnostic('tail:first', 1),
        diagnostic('workerd.LimitExceeded', undefined),
      ],
    });
    await over('exceptions-over-limit', {
      exceptions: [
        ...Array(61).fill(exception('Error', 'e'.repeat(4096))),
        exception(
          'Error',
          'Trace resource limit exceeded; subsequent exceptions not recorded.'
        ),
      ],
    });
  },
};
