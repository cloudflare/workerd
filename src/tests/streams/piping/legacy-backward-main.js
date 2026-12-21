// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for piping-cpp-legacy-backward.wd-test: the tests whose C++
// outcome depends on pipe_to_backward_propagation, which each assert the
// side their cell's flags select (ledger #4, #7).

export {
  destControllerErrorsMidPipe,
  destErroringWaitsForInFlightWrite,
} from 'close-propagation';

export {
  pipeToJsToJsCloseQueuedDestination,
  pipeToJsToJsCloseQueuedDestinationPreventCancel,
} from 'pipe-matrix';
