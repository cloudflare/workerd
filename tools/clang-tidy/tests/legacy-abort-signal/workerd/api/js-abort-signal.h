// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A stand-in for src/workerd/api/js-abort-signal.h, for the
// workerd-legacy-abort-signal fixtures. The check exempts names written in a
// file at this path.

#pragma once

#include "basics.h"

namespace workerd::api {

class JsAbortSignal final {
 public:
  using Flag = AbortSignal::Flag;

  static JsAbortSignal create(jsg::Lock& js, Flag flag = Flag::NONE) {
    return JsAbortSignal(js.alloc<AbortSignal>(flag));
  }

  bool getAborted(jsg::Lock& js) {
    return signal->getAborted();
  }
  void triggerAbort(jsg::Lock& js) {
    signal->triggerAbort();
  }

  using JsgRttiDelegate = jsg::Ref<AbortSignal>;

 private:
  explicit JsAbortSignal(jsg::Ref<AbortSignal> signal): signal(signal) {}

  jsg::Ref<AbortSignal> signal;
};

}  // namespace workerd::api
