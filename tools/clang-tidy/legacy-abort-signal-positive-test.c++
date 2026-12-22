// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Positive fixtures for workerd-legacy-abort-signal: each case must produce
// exactly one diagnostic. legacy-abort-signal-test.sh also runs this file
// under the names of the exempt files, where it must produce none.

#include <workerd/api/js-abort-signal.h>

namespace workerd::api {

template <typename T>
class Maybe {};

template <typename T>
void registerType() {}

#define REGISTER_TYPE(Type) registerType<Type>()

// P1: a member.
struct HoldsSignal {
  jsg::Ref<AbortSignal> signal;
};

// P2: a parameter, fully qualified and nested in another template.
void takeMaybe(Maybe<jsg::Ref<::workerd::api::AbortSignal>> signal) {}

// P3: js.alloc<AbortSignal>().
void allocSignal(jsg::Lock& js) {
  auto signal = js.alloc<AbortSignal>();
}

// P4: the free function jsg::alloc<AbortController>().
void allocController(jsg::Lock& js) {
  auto controller = jsg::alloc<AbortController>(js);
}

// P5: a static call.
bool callStatic(jsg::Lock& js, HoldsSignal& holder) {
  return AbortSignal::maybeCancelWrap(js, holder.signal);
}

// P6: a weak reference.
struct HoldsWeakController {
  jsg::WeakRef<AbortController> controller;
};

// P7: a nested type reached through the class.
JsAbortSignal::Flag neverAborts() {
  return AbortSignal::Flag::NEVER_ABORTS;
}

// P8: sizeof.
constexpr unsigned long SIGNAL_SIZE = sizeof(AbortSignal);

// P9: a macro argument written here.
void registerController() {
  REGISTER_TYPE(AbortController);
}

// P10: a lambda.
void allocInLambda(jsg::Lock& js) {
  auto make = [&]() { auto signal = js.alloc<AbortSignal>(); };
  make();
}

// P11: a template, instantiated twice, is reported once.
template <typename T>
void allocInTemplate(jsg::Lock& js, T value) {
  auto signal = js.alloc<AbortSignal>(/* in a template */);
}
void instantiate(jsg::Lock& js) {
  allocInTemplate(js, 1);
  allocInTemplate(js, 2.0);
}

// P12: an alias.
using LegacySignal = AbortSignal;

// P13: a base class.
class DerivedSignal: public AbortSignal {};

}  // namespace workerd::api
