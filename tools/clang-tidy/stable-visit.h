// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include "clang-tidy/ClangTidyCheck.h"

namespace workerd::clang_tidy {

// Flags a function handed the jsg::GcVisitor (visitForGc() or a helper it calls) that visits a
// member under a condition that does not depend on that member, as in
// `if (open) visitor.visit(pendingReads);` or `if (closed) return; visitor.visit(reader);`.
//
// A handle visited once is traced. If a later trace skips it while the object still holds it,
// nothing traces it and V8 frees its target under it. A holder must make such a handle strong
// before it stops visiting it. Conditions on the member's own state are fine: a kj::Maybe or
// kj::OneOf that holds the handle (KJ_IF_SOME, KJ_SWITCH_ONEOF, `member != kj::none`) moves the
// handle out through its move constructor, which makes it strong, when that state changes.
//
// A condition is taken to depend on the member when it names the member (directly or through a
// local variable initialized from it). A deliberate site, where the holder makes the handle
// strong before the condition changes, carries `// NOLINT(jsg-stable-visit)` with the reason.
class StableVisitCheck: public clang::tidy::ClangTidyCheck {
 public:
  StableVisitCheck(clang::StringRef Name, clang::tidy::ClangTidyContext* Context)
      : ClangTidyCheck(Name, Context) {}

  void registerMatchers(clang::ast_matchers::MatchFinder* Finder) override;
  void check(const clang::ast_matchers::MatchFinder::MatchResult& Result) override;
};

}  // namespace workerd::clang_tidy
