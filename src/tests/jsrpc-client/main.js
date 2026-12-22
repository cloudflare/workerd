// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the jsrpc-client suite: the callees the cell's bindings
// name, and the tests, each wrapped by isolated() (helpers.js). Names are
// explicit (not `export *`) so a collision between modules is a load-time
// SyntaxError instead of a silently dropped test, and a misspelt name is a
// load-time TypeError.

import { isolated } from 'helpers';
import * as shapes from 'shapes';
import * as calls from 'calls';
import * as thenable from 'thenable';
import * as disposal from 'disposal';
import * as cancellation from 'cancellation';
import * as params from 'params';
import * as errors from 'errors';
import * as targets from 'targets';

export { Entry, Actor } from 'fixtures';

export const reflection = isolated(shapes.reflection);
export const ownNames = isolated(shapes.ownNames);
export const prototypes = isolated(shapes.prototypes);
export const identityAndWrites = isolated(shapes.identityAndWrites);
export const conversions = isolated(shapes.conversions);
export const callShapes = isolated(calls.callShapes);
export const notCallable = isolated(calls.notCallable);
export const argumentsArrive = isolated(calls.argumentsArrive);
export const pathDepth = isolated(calls.pathDepth);
export const localStub = isolated(calls.localStub);
export const thenArguments = isolated(thenable.thenArguments);
export const awaitingTwice = isolated(thenable.awaitingTwice);
export const adoption = isolated(thenable.adoption);
export const handlers = isolated(thenable.handlers);
export const microtasks = isolated(thenable.microtasks);
export const disposedStub = isolated(disposal.disposedStub);
export const dup = isolated(disposal.dup);
export const disposedPromise = isolated(disposal.disposedPromise);
export const disposedBeforeSettling = isolated(disposal.disposedBeforeSettling);
export const resultDisposer = isolated(disposal.resultDisposer);
export const resultStubs = isolated(disposal.resultStubs);
export const calleeDisposer = isolated(disposal.calleeDisposer);
export const usingDeclarations = isolated(disposal.usingDeclarations);
export const disposePendingCall = isolated(cancellation.disposePendingCall);
export const usingPendingCall = isolated(cancellation.usingPendingCall);
export const disposeAfterPipelining = isolated(
  cancellation.disposeAfterPipelining
);
export const stubArguments = isolated(params.stubArguments);
export const stubArgumentWhilePending = isolated(
  params.stubArgumentWhilePending
);
export const stubArgumentFailedSerialization = isolated(
  params.stubArgumentFailedSerialization
);
export const thrownValues = isolated(errors.thrownValues);
export const unserializableArguments = isolated(errors.unserializableArguments);
export const pipeliningByState = isolated(errors.pipeliningByState);
export const stubAcrossRequests = isolated(errors.stubAcrossRequests);
export const unhandledRejections = isolated(errors.unhandledRejections);
export const targetKinds = isolated(targets.targetKinds);
export const returnedFunction = isolated(targets.returnedFunction);
export const stubToItsOrigin = isolated(targets.stubToItsOrigin);
