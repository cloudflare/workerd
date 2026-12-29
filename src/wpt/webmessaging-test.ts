// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { type TestRunnerConfig } from 'harness/harness';

export default {
  'Channel_postMessage_Blob.any.js': {
    comment: 'FileReader is not implemented in workerd',
    expectedFailures: ['Test Description: Messages can contain Blobs.'],
  },
  'Channel_postMessage_DataCloneErr.any.js': {},
  'Channel_postMessage_clone_port.any.js': {
    comment:
      'MessagePort.postMessage() cannot transfer ports, so the top-level postMessage() ' +
      'that transfers a port throws and the file never registers a result',
    disabledTests: true,
  },
  'Channel_postMessage_clone_port_error.any.js': {},
  'Channel_postMessage_event_properties.any.js': {},
  'Channel_postMessage_ports_readonly_array.any.js': {
    comment:
      'MessagePort.postMessage() cannot transfer ports, so the top-level postMessage() ' +
      'that transfers a port throws and the file never registers a result',
    disabledTests: true,
  },
  'Channel_postMessage_target_source.any.js': {},
  'Channel_postMessage_transfer_target_port.any.js': {
    comment: 'MessagePort.postMessage() cannot transfer ports',
    expectedFailures: [
      'Transferring the entangled target port does not throw',
      'Transferring the entangled target port detaches it',
      'Transferring the entangled target port via StructuredSerializeOptions detaches it',
    ],
  },
  'Channel_postMessage_transfer_xsite_incoming_messages.window.js': {
    comment: 'Requires document and cross-site iframes',
    omittedTests: true,
  },
  'Channel_postMessage_with_transfer_entangled.any.js': {
    comment: 'MessagePort.postMessage() does not support transferring ports',
    expectedFailures: [
      'An entangled port transferred to the same origin receives messages in order',
    ],
  },
  'Channel_postMessage_with_transfer_incoming_messages.any.js': {
    comment: 'MessagePort.postMessage() does not support transferring ports',
    expectedFailures: [
      'When transferring a non-enabled port mutiple times,\n    incoming messages sent at various transfer steps are received in order upon enablement.',
    ],
  },
  'Channel_postMessage_with_transfer_outgoing_messages.any.js': {
    comment: 'MessagePort.postMessage() does not support transferring ports',
    expectedFailures: [
      'When transferring a port,\n    outgoing messages sent at each transfer step are received in order by the entangled port.',
    ],
  },
  'MessageEvent-trusted.any.js': {
    comment:
      'BroadcastChannel and the Worker constructor are not implemented in workerd',
    disabledTests: ['With a BroadcastChannel'],
  },
  'MessageEvent-trusted.window.js': {
    comment: 'Requires window.postMessage',
    omittedTests: true,
  },
  'MessageEvent.any.js': {},
  'MessagePort_initial_disabled.any.js': {
    comment:
      'Like Node.js, workerd starts a port when any message listener is added, including ' +
      'via addEventListener(); per spec only start() or setting onmessage enables the port ' +
      'message queue. See src/per_isolate/messagechannel/messagechannel.ts.',
    expectedFailures: [''],
  },
  'MessagePort_onmessage_start.any.js': {},
  'broadcastchannel/after-navigation.window.js': {
    comment:
      'Requires document and iframes; BroadcastChannel is not implemented',
    omittedTests: true,
  },
  'broadcastchannel/basics.any.js': {
    comment: 'BroadcastChannel is not implemented in workerd',
    disabledTests: true,
  },
  'broadcastchannel/cross-origin-redirect.window.js': {
    comment:
      'Requires document and iframes; BroadcastChannel is not implemented',
    omittedTests: true,
  },
  'broadcastchannel/inherited-origin.window.js': {
    comment:
      'Requires document and iframes; BroadcastChannel is not implemented',
    omittedTests: true,
  },
  'broadcastchannel/interface.any.js': {
    comment: 'BroadcastChannel is not implemented in workerd',
    disabledTests: true,
  },
  'broadcastchannel/origin.window.js': {
    comment:
      'Requires document and iframes; BroadcastChannel is not implemented',
    omittedTests: true,
  },
  'message-channels/basics.any.js': {},
  'message-channels/close.any.js': {
    comment:
      'MessagePort.postMessage() cannot transfer ports, so a port cannot be sent ' +
      'and a closed port is not detected as detached (no DataCloneError)',
    expectedFailures: [
      'Message sent to closed port from transferred port should not arrive.',
      'close() detaches a MessagePort (but not the one its entangled with)',
    ],
  },
  'message-channels/detach-iframe-during-serialization.window.js': {
    comment: 'Requires iframes and service worker helpers',
    omittedTests: true,
  },
  'message-channels/detached-iframe.window.js': {
    comment: 'Requires iframes and service worker helpers',
    omittedTests: true,
  },
  'message-channels/dictionary-transferrable.any.js': {},
  'message-channels/historical.any.js': {
    comment:
      'Like Node.js, workerd dispatches a close event on both ports when one is closed ' +
      '(src/per_isolate/messagechannel/messagechannel.ts); the spec removed that event',
    expectedFailures: [
      'No close event should be fired when an entangled port is closed',
      'No close event should be fired on a port when it is closed',
    ],
  },
  'message-channels/implied-start.any.js': {},
  'message-channels/no-start.any.js': {
    comment:
      'Like Node.js, workerd starts a port when a message listener is added with ' +
      'addEventListener(); per spec the port stays disabled until start() is called. ' +
      'See src/per_isolate/messagechannel/messagechannel.ts.',
    expectedFailures: [''],
  },
  'message-channels/transfer-from-closed-port.any.js': {
    comment:
      'MessagePort.postMessage() does not support transferring MessagePort objects (src/per_isolate/messagechannel/messagechannel.ts)',
    expectedFailures: [
      'Transferring a port from a closed port detaches it (transfer sequence)',
      'Transferring a port from a closed port detaches it (StructuredSerializeOptions)',
      'Transferring both ports of a channel from a closed port detaches both',
      'Transferring a port and an ArrayBuffer from a closed port detaches both',
      'Transferring the formerly entangled port from a closed port detaches it',
    ],
  },
  'message-channels/transfer-source-port-during-serialization.any.js': {
    comment:
      'MessagePort.postMessage() and structuredClone() do not support transferring MessagePort objects',
    expectedFailures: [
      'A getter can transfer the sending port during postMessage()',
      'A getter can transfer the sending port with structuredClone() during postMessage()',
    ],
  },
  'message-channels/worker-post-after-close.any.js': {
    comment:
      'Requires the dedicated Worker constructor, which workerd does not have',
    omittedTests: true,
  },
  'message-channels/worker.any.js': {
    comment:
      'Requires the dedicated Worker constructor, which workerd does not have',
    omittedTests: true,
  },
  'postMessage_MessagePorts_xsite.sub.window.js': {
    comment: 'Requires document and cross-site iframes',
    omittedTests: true,
  },
  'support/MessageEvent-trusted-worker.js': {
    comment:
      'Helper loaded by a Worker in MessageEvent-trusted.any.js, not a test',
    omittedTests: true,
  },
  'support/compare.js': {
    comment: 'Helper for the .html postMessage tests, not a test',
    omittedTests: true,
  },
  'without-ports/025-1.js': {
    comment: 'Worker script for without-ports/025.html, not a test',
    omittedTests: true,
  },
  'worker_postMessage_user_activation.js': {
    comment:
      'Worker script for worker_postMessage_user_activation.tentative.html, not a test',
    omittedTests: true,
  },
} satisfies TestRunnerConfig;
