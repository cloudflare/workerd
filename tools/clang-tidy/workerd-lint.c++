// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Workerd clang-tidy plugin module registration.
//
// This file registers all workerd-specific clang-tidy checks into the
// "workerd-lint" module. The checks themselves are implemented in separate
// files:
//   - angled-includes.c++: workerd-angled-includes check
//   - consume.c++: workerd-consume check
//   - coroutine-hostile-raii.c++: workerd-coroutine-hostile-raii check
//   - ctor-initializer-this-capture.c++: workerd-ctor-initializer-this-capture check
//   - js-reentry.c++: jsg-js-reentry check
//   - legacy-abort-signal.c++: workerd-legacy-abort-signal check
//   - legacy-event-dispatch.c++: workerd-legacy-event-dispatch check
//   - legacy-stream-alloc.c++: workerd-legacy-stream-alloc check
//   - promise-borrow.c++: workerd-promise-borrow check
//   - promise-ignore-result.c++: workerd-promise-ignore-result check
//   - shared-visit.c++: jsg-shared-visit check
//   - stable-visit.c++: jsg-stable-visit check
//   - thread-bound-member.c++: jsg-thread-bound-member check
//   - visit-for-gc.c++: jsg-visit-for-gc check
//   - unsafe-continuation-capture.c++: workerd-unsafe-continuation-capture check
//   - use-after-move.c++: workerd-use-after-move check

#include "angled-includes.h"
#include "clang-tidy/ClangTidyModule.h"
#include "consume.h"
#include "coroutine-hostile-raii.h"
#include "ctor-initializer-this-capture.h"
#include "js-reentry.h"
#include "legacy-abort-signal.h"
#include "legacy-event-dispatch.h"
#include "legacy-stream-alloc.h"
#include "promise-borrow.h"
#include "promise-ignore-result.h"
#include "shared-visit.h"
#include "stable-visit.h"
#include "thread-bound-member.h"
#include "traced-own.h"
#include "unsafe-continuation-capture.h"
#include "use-after-move.h"
#include "visit-for-gc.h"

namespace workerd {
namespace clang_tidy {

class WorkerdLintModule: public clang::tidy::ClangTidyModule {
 public:
  void addCheckFactories(clang::tidy::ClangTidyCheckFactories &CheckFactories) override {
    CheckFactories.registerCheck<AngledIncludesCheck>("workerd-angled-includes");
    CheckFactories.registerCheck<VisitForGcCheck>("jsg-visit-for-gc");
    CheckFactories.registerCheck<JsReentryCheck>("jsg-js-reentry");
    CheckFactories.registerCheck<ConsumeCheck>("workerd-consume");
    CheckFactories.registerCheck<CoroutineHostileRAIICheck>("workerd-coroutine-hostile-raii");
    CheckFactories.registerCheck<CtorInitializerThisCaptureCheck>(
        "workerd-ctor-initializer-this-capture");
    CheckFactories.registerCheck<LegacyAbortSignalCheck>("workerd-legacy-abort-signal");
    CheckFactories.registerCheck<LegacyEventDispatchCheck>("workerd-legacy-event-dispatch");
    CheckFactories.registerCheck<LegacyStreamAllocCheck>("workerd-legacy-stream-alloc");
    CheckFactories.registerCheck<PromiseBorrowCheck>("workerd-promise-borrow");
    CheckFactories.registerCheck<PromiseIgnoreResultCheck>("workerd-promise-ignore-result");
    CheckFactories.registerCheck<SharedVisitCheck>("jsg-shared-visit");
    CheckFactories.registerCheck<StableVisitCheck>("jsg-stable-visit");
    CheckFactories.registerCheck<ThreadBoundMemberCheck>("jsg-thread-bound-member");
    CheckFactories.registerCheck<TracedOwnCheck>("jsg-traced-own");
    CheckFactories.registerCheck<UnsafeContinuationCaptureCheck>(
        "workerd-unsafe-continuation-capture");
    CheckFactories.registerCheck<UseAfterMoveCheck>("workerd-use-after-move");
  }
};

static clang::tidy::ClangTidyModuleRegistry::Add<WorkerdLintModule> X(
    "workerd-lint", "Workerd static checks.");

}  // namespace clang_tidy
}  // namespace workerd
