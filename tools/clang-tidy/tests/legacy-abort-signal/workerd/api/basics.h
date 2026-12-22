// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// A stand-in for src/workerd/api/basics.h, for the workerd-legacy-abort-signal
// fixtures. The check exempts names written in a file at this path.

#pragma once

namespace workerd::jsg {

template <typename T>
class Ref {
 public:
  explicit Ref(T* ptr): ptr(ptr) {}
  T* operator->() const {
    return ptr;
  }

 private:
  T* ptr;
};

template <typename T>
class WeakRef {};

class Lock {
 public:
  template <typename T, typename... Params>
  Ref<T> alloc(Params&&... params) {
    return Ref<T>(new T(static_cast<Params&&>(params)...));
  }
};

template <typename T, typename... Params>
Ref<T> alloc(Params&&... params) {
  return Ref<T>(new T(static_cast<Params&&>(params)...));
}

}  // namespace workerd::jsg

namespace workerd::api {

class AbortSignal {
 public:
  enum class Flag { NONE, NEVER_ABORTS };

  explicit AbortSignal(Flag flag = Flag::NONE) {}

  bool getAborted() const {
    return aborted;
  }
  void triggerAbort() {
    aborted = true;
  }

  static bool maybeCancelWrap(jsg::Lock& js, jsg::Ref<AbortSignal>& signal) {
    return signal->getAborted();
  }

 private:
  bool aborted = false;
};

class AbortController {
 public:
  explicit AbortController(jsg::Lock& js): signal(js.alloc<AbortSignal>()) {}

  jsg::Ref<AbortSignal> getSignal() {
    return signal;
  }

 private:
  jsg::Ref<AbortSignal> signal;
};

#define EW_BASICS_ISOLATE_TYPES api::AbortSignal, api::AbortController

}  // namespace workerd::api
