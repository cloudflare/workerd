// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Negative fixtures for workerd-legacy-abort-signal: none of these may
// produce a diagnostic, in this file or in the headers it includes.

// The stand-in headers are included by a path with `..` in it, as
// src/workerd/api/streams/common.h includes "../js-abort-signal.h"; the check
// exempts them all the same.
#include <workerd/api/../api/js-abort-signal.h>

namespace workerd::api {

template <typename... T>
struct TypeList {};

// N1: the bridge.
bool useBridge(jsg::Lock& js) {
  auto signal = JsAbortSignal::create(js, JsAbortSignal::Flag::NEVER_ABORTS);
  signal.triggerAbort(js);
  return signal.getAborted(js);
}

// N2: an isolate type list that basics.h defines, expanded here.
using IsolateTypes = TypeList<int, EW_BASICS_ISOLATE_TYPES>;

// N3: a class of the same name in another scope, such as a Cap'n Proto
// interface's nested type.
struct ExternalPusher {
  struct AbortSignal {};
};
ExternalPusher::AbortSignal pushedSignal;

}  // namespace workerd::api

namespace workerd::other {

class AbortSignal {};

// N4: a class of the same name in another namespace.
AbortSignal otherSignal;

}  // namespace workerd::other
