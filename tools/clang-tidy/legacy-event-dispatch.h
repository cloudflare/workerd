// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include "clang-tidy/ClangTidyCheck.h"

namespace workerd::clang_tidy {

// Flags runtime code that bypasses the JsEventTarget / JsEvent bridge
// (src/workerd/api/js-event-target.h):
//
// - calls of EventTarget's dispatchEventImpl(), getHandlerCount(),
//   getHandlerNames(), removeAllHandlers() and enableWarningOnSpecialEvents();
// - allocation of the event classes that are moving to the per-isolate
//   bootstrap (`js.alloc<MessageEvent>(...)` and the like): Event, CustomEvent,
//   MessageEvent, CloseEvent, ErrorEvent, PromiseRejectionEvent and OpenEvent.
//
// EventTarget, Event and those event classes are moving from C++ to the
// TypeScript of the per-isolate bootstrap. The bridge is where the runtime
// chooses between the two implementations, so runtime code must reach event
// targets and create those events only through it.
//
// Calls and allocations lexically inside members of JsEventTarget and JsEvent
// (including lambdas defined there) are not reported, nor are calls inside
// EventTarget's own members, nor an event class's allocation inside its own
// members (its JavaScript constructor). Other code that must use the C++
// implementation directly, such as the C++ half of the bootstrap's EventTarget
// seam, carries `// NOLINT(workerd-legacy-event-dispatch)` with a comment
// explaining why.
class LegacyEventDispatchCheck: public clang::tidy::ClangTidyCheck {
 public:
  LegacyEventDispatchCheck(clang::StringRef Name, clang::tidy::ClangTidyContext* Context)
      : ClangTidyCheck(Name, Context) {}

  void registerMatchers(clang::ast_matchers::MatchFinder* Finder) override;
  void check(const clang::ast_matchers::MatchFinder::MatchResult& Result) override;
};

}  // namespace workerd::clang_tidy
