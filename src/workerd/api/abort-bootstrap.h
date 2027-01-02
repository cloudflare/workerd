// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/jsg/jsg.h>

namespace workerd::api {

// The DOM's "add an algorithm to signal's abort algorithms" for the per-isolate
// bootstrap (nativeOps('abort').addAbortAlgorithm): `algorithm` is called with no arguments
// when `signal` aborts, before the 'abort' event is dispatched, and never for a
// synthetic 'abort' event. Returns an AbortAlgorithmHandle whose remove()
// unregisters it. See AbortSignal::addAbortAlgorithm() in basics.h.
//
// Throws a TypeError if `signal` is not an AbortSignal or `algorithm` is not a
// function. The caller is expected to have checked that the signal has not
// aborted: algorithms are never invoked retroactively.
jsg::JsValue addAbortAlgorithmForBootstrap(
    jsg::Lock& js, jsg::JsValue signal, jsg::JsValue algorithm);

// Whether `signal` has aborted, as AbortSignal::getAborted() says, for the per-isolate bootstrap
// (nativeOps('abort').getAborted): true or false for an AbortSignal, and undefined for any other
// value. Reads the signal's state, never its `aborted` property, which user code can redefine.
jsg::JsValue getAbortedForBootstrap(jsg::Lock& js, jsg::JsValue signal);

// Adds to nativeOps('abort') the operations of the TypeScript AbortSignal (src/per_isolate/abort/),
// which keep its native side under the TS_ABORT_SIGNAL autogate: the exception native consumers
// see, the native consumers and RPC clones it notifies when it aborts, the RPC subscription of a
// signal received over RPC, and AbortSignal.timeout()'s timer. Defined in js-abort-signal.c++,
// with the rest of the TypeScript signal's native side.
void initializeTypeScriptAbortOps(jsg::Lock& js, jsg::JsObject ops);

// The DOM's "signal abort" for the per-isolate bootstrap
// (nativeOps('abort').signalAbort): aborts `signal` with `reason` as given,
// `undefined` included, where AbortController.abort() replaces an undefined
// reason with an AbortError. Does nothing if the signal has aborted. Runs the
// signal's abort algorithms and dispatches its 'abort' event, which can run
// JavaScript. See AbortSignal::triggerAbort() in basics.h.
//
// Throws a TypeError if `signal` is not an AbortSignal, or is one that never
// aborts.
void signalAbortForBootstrap(jsg::Lock& js, jsg::JsValue signal, jsg::JsValue reason);

}  // namespace workerd::api
