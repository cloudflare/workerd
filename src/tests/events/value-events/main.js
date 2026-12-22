// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the value events suite's main and opt-in cells. Re-exports
// are explicit (not `export *`) so a name collision between modules is a
// load-time SyntaxError instead of a silently dropped test.

export { default } from 'server';

export {
  openEventInterfaceObject,
  openEventPrototype,
  openEventIsNotConstructible,
  openEventState,
  openEventOwnProperties,
  openEventIsNotCloneable,
  openEventSourceText,
} from 'open-event';

export {
  closeEventInterfaceObject,
  closeEventPrototype,
  closeEventTypeAndArguments,
  closeEventInitDictionary,
  closeEventInitMembersReadInOrder,
  closeEventCodeConversion,
  closeEventReasonConversion,
  closeEventWasCleanConversion,
  closeEventDefaults,
  closeEventOwnProperties,
  closeEventFromTheRuntime,
  closeEventIsNotCloneable,
  closeEventSourceText,
} from 'close-event';

export {
  errorEventInterfaceObject,
  errorEventPrototype,
  errorEventBrandChecks,
  errorEventTypeAndArguments,
  errorEventInitDictionary,
  errorEventInitMembersReadInOrder,
  errorEventStringConversion,
  errorEventIntConversion,
  errorEventErrorMember,
  errorEventDefaults,
  errorEventOwnProperties,
  errorEventFromReportError,
  errorEventIsNotCloneable,
  errorEventSourceText,
} from 'error-event';

export {
  promiseRejectionEventInterfaceObject,
  promiseRejectionEventPrototype,
  promiseRejectionEventIsNotConstructible,
  promiseRejectionEventFromTheRuntime,
  promiseRejectionEventOwnProperties,
  promiseRejectionEventReason,
  promiseRejectionEventIsNotCloneable,
  promiseRejectionEventSourceText,
} from 'promise-rejection-event';

export {
  messageEventInterfaceObject,
  messageEventPrototype,
  messageEventTypeAndArguments,
  messageEventInitDictionary,
  messageEventInitMembersReadInOrder,
  messageEventDataMember,
  messageEventOriginConversion,
  messageEventLastEventIdConversion,
  messageEventSourceConversion,
  messageEventPortsConversion,
  messageEventPortsIsANewArrayOnEveryRead,
  messageEventPortsRunNoArrayAccessors,
  messageEventDefaults,
  messageEventOwnProperties,
  messageEventFromAWebSocket,
  messageEventFromAMessagePort,
  messageEventFromAnEventSource,
  messageEventIsNotCloneable,
  messageEventSourceText,
} from 'message-event';
