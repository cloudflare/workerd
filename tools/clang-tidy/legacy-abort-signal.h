// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include "clang-tidy/ClangTidyCheck.h"

namespace workerd::clang_tidy {

// Flags code that names the C++ AbortSignal or AbortController
// (src/workerd/api/basics.h) outside the JsAbortSignal bridge
// (src/workerd/api/js-abort-signal.h): in a type such as
// `jsg::Ref<AbortSignal>`, an allocation such as `js.alloc<AbortController>()`,
// or a static call such as `AbortSignal::maybeCancelWrap()`.
//
// AbortSignal is moving from C++ to the TypeScript of the per-isolate
// bootstrap. The bridge is where the runtime chooses between the two
// implementations, so runtime code must reach signals only through it. Getting
// hold of a C++ signal almost always takes naming one of the classes, so the
// check flags each name.
//
// Names written in these files are not reported: basics.h and basics.c++,
// which implement the classes; js-abort-signal.h and js-abort-signal.c++, the
// bridge; and basics-test.c++, which tests the C++ implementation. A name in a
// macro counts as written where the macro spells it, so the isolate type lists
// that basics.h defines are not reported where they are expanded. Other code
// that must name the C++ classes, such as the global scope's registration of
// their constructors, carries `// NOLINT(workerd-legacy-abort-signal)` with a
// comment explaining why.
class LegacyAbortSignalCheck: public clang::tidy::ClangTidyCheck {
 public:
  LegacyAbortSignalCheck(clang::StringRef Name, clang::tidy::ClangTidyContext* Context)
      : ClangTidyCheck(Name, Context) {}

  void registerMatchers(clang::ast_matchers::MatchFinder* Finder) override;
  void check(const clang::ast_matchers::MatchFinder::MatchResult& Result) override;

  // Only names written in the source count; template instantiations would
  // report the same name again, or a name substituted for a template parameter.
  std::optional<clang::TraversalKind> getCheckTraversalKind() const override {
    return clang::TK_IgnoreUnlessSpelledInSource;
  }
};

}  // namespace workerd::clang_tidy
