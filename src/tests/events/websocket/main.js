// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the WebSocket suite. Re-exports are explicit (not
// `export *`) so a name collision between modules is a load-time SyntaxError
// instead of a silently dropped test.

export { inheritance, handlerAttributesAreAccessors } from 'api-surface';
export { messageReachesTheListeners } from 'listeners';
export { handlerAttributesReturnWhatWasAssigned } from 'handler-attributes';
export { ownOnPropertyIsCalled, managedTypeReadsNoProperty } from 'on-property';
export { closeReachesTheOtherEnd } from 'close';
export { listenersAreNotExposed } from 'node-helpers';
export { droppedSocketKeepsItsListeners } from 'gc';
