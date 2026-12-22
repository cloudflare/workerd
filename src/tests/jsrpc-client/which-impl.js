// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Which client implementation this cell runs, and the compat flags the suite
// branches on. A client implementation would be selected by an autogate,
// which user code cannot read, so each cell says which one it means to run
// through its CLIENT_IMPL binding. Nothing in the suite branches on it: every
// implementation must pass the same expectations.
import { env } from 'cloudflare:workers';

export const clientImpl = env.CLIENT_IMPL;

const flags = globalThis.Cloudflare.compatibilityFlags;

// Disposing a pending RpcPromise cancels the call.
export const disposeCancelsCall = flags['rpc_dispose_cancels_call'] === true;

// A stub passed as an argument is duplicated, not transferred.
export const paramsDupStubs = flags['rpc_params_dup_stubs'] === true;

// Each JSG prototype has a Symbol.toStringTag, the C++ class's name.
export const hasToStringTag = flags['set_tostring_tag'] === true;

// Errors carry their own properties, and their type, over RPC.
export const enhancedErrors = flags['enhanced_error_serialization'] === true;

// The runtime decides which rejections are unhandled once the microtask
// queue has drained, not in a microtask queued when the promise rejects.
export const rejectionsAfterCheckpoint =
  flags['unhandled_rejection_after_microtask_checkpoint'] === true;
