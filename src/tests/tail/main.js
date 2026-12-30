// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point of the tail suite, which is also the module syntax tail
// Worker (harness.js). Re-exports are explicit (not `export *`) so a name
// collision between modules is a load-time SyntaxError instead of a
// silently dropped test. See AGENTS.md for what each test pins.

export {
  collector as default,
  swRelayNoneCollector as SwRelayNoneCollector,
  Recorder,
} from 'harness';

export {
  itemJson,
  itemClone,
  itemInspect,
  itemIdentity,
  itemMutation,
} from 'item';

export { fetchEvent, fetchToNamedEntrypoint, actorFetchEvent } from 'fetch';

export {
  jsRpcEvent,
  scheduledEvent,
  queueEvent,
  alarmEvent,
  hibernatableWebSocketEvents,
  onHibernateEvent,
  connectEvent,
  customEvent,
  tailEvent,
} from 'event-infos';

export { logs, exceptions, diagnosticsChannelEvents, truncated } from 'logs';

export { moduleHandler, durableObjectTail } from 'module-syntax';

export {
  serviceWorkerEvents,
  syntaxesAgree,
  serviceWorkerListeners,
} from 'service-worker-syntax';
