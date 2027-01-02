// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the AbortSignal suite. Re-exports are explicit (not
// `export *`) so a name collision between modules is a load-time SyntaxError
// instead of a silently dropped test.

export { inheritance } from 'api-surface';

export {
  abortFiresTheListenersOnce,
  listenersAreRemovedAfterAbort,
  dispatchingAbortDoesNotAbort,
  timeoutFiresTheListeners,
} from 'listeners';

export {
  onabortReturnsWhatWasAssigned,
  onabortKeepsItsPlace,
  onlyACallableIsCalled,
  onabortExceptionIsReported,
} from 'onabort';

export { dependentSignalFiresAfterItsSource } from 'dependent';

export {
  addAbortListenerRunsOnAbort,
  onceRejectsOnAbort,
  utilAbortedResolvesOnAbort,
  listenersAreNotExposed,
} from 'node-helpers';
