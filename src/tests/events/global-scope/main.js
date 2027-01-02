// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the global scope suite. Re-exports are explicit (not
// `export *`) so a name collision between modules is a load-time SyntaxError
// instead of a silently dropped test.

export { prototypeChain } from 'api-surface';
export { listenersOfTheGlobal, onceAndSignalOnTheGlobal } from 'listeners';
export { onPropertyOfTheGlobal } from 'on-property';
export { listenerExceptionIsReportedToTheGlobal } from 'exceptions';
export {
  reportErrorReachesTheListeners,
  unhandledRejectionReachesTheListeners,
} from 'runtime-events';
export { globalAsAnEmitter } from 'node-helpers';
