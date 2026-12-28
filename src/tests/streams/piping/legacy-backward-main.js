// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for piping-cpp-legacy-backward.wd-test and
// piping-ts-legacy-backward.wd-test: the tests whose C++ outcome depends on
// pipe_to_backward_propagation, which each assert the side their cell's
// flags select (ledger #4, #7, #22), and the pipe-start and write-failure
// tests, whose outcome does not, to guard those paths without the flag.

export {
  destWriteThrowsMidPipe,
  destWriteThrowsMidPipePreventCancel,
  destControllerErrorsMidPipe,
  destErroringWaitsForInFlightWrite,
  destStartsErroredCancelFails,
  destErrorsMidPipeCancelFails,
  destWriteThrowsMidPipeCancelFails,
  closeQueuedDestCancelFails,
  pipeIntoDestinationClosedBeforePipe,
  pipeIntoClosingDestinationPreventCancel,
  destReadableCancelledMidPipe,
  closedDestReleasedAtOnce,
  destErrorReasonThrowsOnConversion,
} from 'close-propagation';

export {
  destStartsErrored,
  destStartsErroredPreventCancel,
} from 'error-propagation';

export {
  pipeToJsToJsCloseQueuedDestination,
  pipeToJsToJsCloseQueuedDestinationPreventCancel,
} from 'pipe-matrix';
