// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { type TestRunnerConfig } from 'harness/harness';

// Whether EventTarget is the TypeScript implementation (the TS_EVENT_TARGET
// autogate). User code cannot read an autogate, but unlike a JSG class, a
// TypeScript class's source text is not [native code].
const usingTsEventTarget = !Function.prototype.toString
  .call(EventTarget)
  .includes('[native code]');

export default {
  'Close-1000-reason.any.js': {},
  'Close-1000-verify-code.any.js': {},
  'Close-1000.any.js': {},
  'Close-1005-verify-code.any.js': {},
  'Close-1005.any.js': {
    replace: (code: string): string => {
      // The test expects close(1005) to throw, leaving the WebSocket open.
      // In workerd, the open connection's read loop is registered as a
      // waitUntil task that keeps the IoContext alive indefinitely.
      // Add a cleanup to close the WebSocket when the test completes so the
      // connection is properly shut down.
      return code.replace(
        'var isOpenCalled = false;',
        'var isOpenCalled = false;\ntest.add_cleanup(function() { wsocket.close(); });'
      );
    },
  },
  'Close-2999-reason.any.js': {
    replace: (code: string): string => {
      // The test expects close(2999) to throw, leaving the WebSocket open.
      // Add a cleanup to close the WebSocket when the test completes so the
      // connection is properly shut down.
      return code.replace(
        'var wsocket = CreateWebSocket(false, false);',
        'var wsocket = CreateWebSocket(false, false);\ntest.add_cleanup(function() { wsocket.close(); });'
      );
    },
  },
  'Close-3000-reason.any.js': {},
  'Close-3000-verify-code.any.js': {},
  'Close-4999-reason.any.js': {},
  'Close-Reason-124Bytes.any.js': {
    replace: (code: string): string => {
      // The test expects close(1000, longReason) to throw SYNTAX_ERR, leaving
      // the WebSocket still open. Add a cleanup to close the WebSocket when the
      // test completes so the connection is properly shut down.
      return code.replace(
        'var isOpenCalled = false;',
        'var isOpenCalled = false;\ntest.add_cleanup(function() { wsocket.close(); });'
      );
    },
  },
  'Close-delayed.any.js': {},
  'Close-onlyReason.any.js': {
    replace: (code: string): string => {
      // The test expects close("reason") to throw, leaving the WebSocket open.
      // Add a cleanup to close the WebSocket when the test completes so the
      // connection is properly shut down.
      return code.replace(
        'var wsocket = CreateWebSocket(false, false);',
        'var wsocket = CreateWebSocket(false, false);\ntest.add_cleanup(function() { wsocket.close(); });'
      );
    },
  },
  'Close-readyState-Closed.any.js': {},
  'Close-readyState-Closing.any.js': {},
  'Close-reason-unpaired-surrogates.any.js': {},
  'Close-server-initiated-close.any.js': {},
  'Close-undefined.any.js': {},
  'Create-asciiSep-protocol-string.any.js': {},
  'Create-blocked-port.any.js': {
    comment: 'Port blocking works differently in workerd',
    disabledTests: true,
  },
  'Create-extensions-empty.any.js': {},
  'Create-http-urls.any.js': {},
  'Create-invalid-urls.any.js': {},
  'Create-non-absolute-url.any.js': {
    comment:
      'A Worker has no base URL, so a relative URL throws a SyntaxError, as fetch() rejects it. The test resolves against location, which only the harness defines.',
    expectedFailures: [
      // Trailing space is significant: the subtest name interpolates the input, which is ''.
      'Create WebSocket - Pass a non absolute URL: ',
      'Create WebSocket - Pass a non absolute URL: test',
      'Create WebSocket - Pass a non absolute URL: ?',
      'Create WebSocket - Pass a non absolute URL: null',
      'Create WebSocket - Pass a non absolute URL: 123',
    ],
  },
  'Create-nonAscii-protocol-string.any.js': {},
  'Create-on-worker-shutdown.any.js': {
    comment: 'Worker shutdown behavior is different in workerd',
    disabledTests: true,
  },
  'Create-protocol-with-space.any.js': {},
  'Create-protocols-repeated-case-insensitive.any.js': {},
  'Create-protocols-repeated.any.js': {},
  'Create-url-with-space.any.js': {},
  'Create-valid-url-array-protocols.any.js': {},
  'Create-valid-url-binaryType-blob.any.js': {},
  'Create-valid-url-protocol-empty.any.js': {},
  'Create-valid-url-protocol-setCorrectly.any.js': {},
  'Create-valid-url-protocol-string.any.js': {},
  'Create-valid-url-protocol.any.js': {},
  'Create-valid-url.any.js': {},
  'Send-0byte-data.any.js': {},
  'Send-65K-data.any.js': {},
  'Send-before-open.any.js': {},
  'Send-binary-65K-arraybuffer.any.js': {},
  'Send-binary-arraybuffer.any.js': {},
  'Send-binary-arraybufferview-float16.any.js': {},
  'Send-binary-arraybufferview-float32.any.js': {},
  'Send-binary-arraybufferview-float64.any.js': {},
  'Send-binary-arraybufferview-int16-offset.any.js': {},
  'Send-binary-arraybufferview-int32.any.js': {},
  'Send-binary-arraybufferview-int8.any.js': {},
  'Send-binary-arraybufferview-uint16-offset-length.any.js': {},
  'Send-binary-arraybufferview-uint32-offset.any.js': {},
  'Send-binary-arraybufferview-uint8-offset-length.any.js': {},
  'Send-binary-arraybufferview-uint8-offset.any.js': {},
  'Send-binary-blob.any.js': {},
  'Send-data.any.js': {},
  'Send-data.worker.js': {
    comment:
      'Loads its helpers with importScripts(), which is not available in workerd; Send-data.any.js covers the same case',
    omittedTests: true,
  },
  'Send-null.any.js': {},
  'Send-paired-surrogates.any.js': {},
  'Send-unicode-data.any.js': {},
  'Send-unpaired-surrogates.any.js': {},
  'back-forward-cache-with-closed-websocket-connection.window.js': {
    comment: 'Back/forward cache tests are browser-specific',
    omittedTests: true,
  },
  'back-forward-cache-with-open-websocket-connection-and-close-it-in-pagehide.window.js':
    {
      comment: 'Back/forward cache tests are browser-specific',
      omittedTests: true,
    },
  'back-forward-cache-with-open-websocket-connection.window.js': {
    comment: 'Back/forward cache tests are browser-specific',
    omittedTests: true,
  },
  'basic-auth.any.js': {
    comment: 'Basic authentication for WebSockets is not supported',
    disabledTests: true,
  },
  'binaryType-wrong-value.any.js': {},
  'bufferedAmount-unchanged-by-sync-xhr.any.js': {
    comment: 'Synchronous XHR is not supported in Workers',
    omittedTests: true,
  },
  'close-invalid.any.js': {},
  'constants.sub.js': {},
  'constructor.any.js': {},
  'constructor/option-bag.any.js': {
    comment: 'WebSocket constructor option bags are not supported',
    expectedFailures: [
      'Empty option bag should be accepted',
      'Option bag with protocols array should be accepted',
    ],
  },
  'constructor/target-address-space.any.js': {
    comment: 'Local Network Access checks are browser-specific',
    omittedTests: true,
  },
  'constructor/third-param-ignored.any.js': {
    comment:
      'The /protocol_array handler closes right after its single message, racing the client close() from onopen; workerd intermittently reports the torn-down connection as an error event',
    disabledTests: ['a third parameter to the constructor should be ignored'],
  },
  'cookies/support/websocket-cookies-helper.sub.js': {
    comment: 'Cookie support helper, not an actual test',
    omittedTests: true,
  },
  'eventhandlers.any.js': {},
  'idlharness.any.js': {
    comment:
      'The WebSocket and CloseEvent interface objects do not inherit from EventTarget and Event, except under the TypeScript EventTarget, and the CloseEvent attributes are own data properties of each instance, not accessors of the prototype',
    expectedFailures: [
      ...(usingTsEventTarget
        ? []
        : [
            'WebSocket interface: existence and properties of interface object',
            'CloseEvent interface: existence and properties of interface object',
          ]),
      'CloseEvent interface: attribute wasClean',
      'CloseEvent interface: attribute code',
      'CloseEvent interface: attribute reason',
      'CloseEvent interface: new CloseEvent("close") must inherit property "wasClean" with the proper type',
      'CloseEvent interface: new CloseEvent("close") must inherit property "code" with the proper type',
      'CloseEvent interface: new CloseEvent("close") must inherit property "reason" with the proper type',
    ],
  },
  'interfaces/WebSocket/close/close-connecting-async.any.js': {
    comment:
      'readyState is CONNECTING (1) instead of CLOSING (2) after close()',
    expectedFailures: [
      'close event should be fired asynchronously when WebSocket is connecting',
    ],
  },
  'mixed-content.https.any.js': {
    comment: 'Mixed content checks are browser-specific',
    omittedTests: true,
  },
  'opening-handshake/003-sets-origin.worker.js': {
    comment: 'importScripts is not available in Workers',
    omittedTests: true,
  },
  'referrer.any.js': {},
  'remove-own-iframe-during-onerror.window.js': {
    comment: 'iframe tests are browser-specific',
    omittedTests: true,
  },
  'send-many-64K-messages-with-backpressure.any.js': {},
} satisfies TestRunnerConfig;
