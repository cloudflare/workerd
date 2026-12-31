// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the AsyncLocalStorage suite. Re-exports are explicit (not
// `export *`) so a name collision between modules is a load-time
// SyntaxError instead of a silently dropped test.
import { callCaptured, captureInRequest } from 'requests';
import { als as terminationStorage } from 'termination';

export {
  cellRunsItsImplementation,
  asyncLocalStorageLayout,
  asyncResourceLayout,
  instances,
  cloning,
  methodsAreNotConstructors,
  subclasses,
  inspection,
  moduleExports,
} from 'api-surface';

export {
  calledWithoutNew,
  receivers,
  callbacks,
  missingValues,
  errorStacks,
  asyncLocalStorageOptions,
  asyncResourceArguments,
} from 'arguments';

export {
  runAndGetStore,
  callbackReceiverAndArguments,
  throwsRestore,
  exitAndDefaults,
  boundFunctions,
  snapshots,
  asyncResources,
  enterWithAndDisable,
} from 'semantics';

export {
  awaits,
  promiseReactions,
  thenables,
  microtasksAndTimers,
  io,
  eventTargets,
  diagnosticsChannel,
  eventEmitterAsyncResource,
} from 'propagation';

export { requestBinding } from 'requests';

export {
  storeReachingResponseIsCollected,
  storeOfCollectedStorageIsDropped,
} from 'gc';

export {
  Terminator,
  terminationInsideRun,
  statelessTerminationInsideRun,
} from 'termination';

export { deepNesting } from 'depth';

export default {
  fetch(request, env, ctx) {
    const { pathname } = new URL(request.url);
    switch (pathname) {
      case '/echo':
        return new Response('echo');
      case '/capture':
        return Response.json(captureInRequest());
      case '/call':
        return Response.json(callCaptured());
      case '/abort-inside-run':
        terminationStorage.run('aborted', () => ctx.abort(new Error('stop')));
        return new Response('unreachable');
      case '/abort-inside-run-after-await':
        return scheduler.wait(0).then(() => {
          terminationStorage.run('aborted', () => ctx.abort(new Error('stop')));
          return new Response('unreachable');
        });
      case '/store':
        return new Response(String(terminationStorage.getStore() ?? 'none'));
    }
    return new Response('not found', { status: 404 });
  },
};
