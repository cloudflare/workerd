// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "legacy-abort-signal.h"

#include "clang/AST/DeclCXX.h"
#include "clang/AST/TypeLoc.h"
#include "clang/ASTMatchers/ASTMatchFinder.h"
#include "clang/ASTMatchers/ASTMatchers.h"
#include "clang/Basic/SourceManager.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/Support/Path.h"

namespace workerd::clang_tidy {

namespace {

// The files that may name the C++ classes: their implementation, the bridge,
// and the C++ implementation's own test.
constexpr llvm::StringLiteral EXEMPT_FILE_SUFFIXES[] = {
  "/workerd/api/basics.h",
  "/workerd/api/basics.c++",
  "/workerd/api/basics-test.c++",
  "/workerd/api/js-abort-signal.h",
  "/workerd/api/js-abort-signal.c++",
};

// Whether the name at `loc` is written in an exempt file. A name in a macro
// counts as written where the macro spells it. A file's name is the path it was
// included by, such as `streams/../js-abort-signal.h`, so it is normalized
// first.
bool isWrittenInExemptFile(const clang::SourceManager& sourceManager, clang::SourceLocation loc) {
  llvm::SmallString<256> file(sourceManager.getFilename(sourceManager.getSpellingLoc(loc)));
  llvm::sys::path::remove_dots(file, /*remove_dot_dot=*/true);
  return llvm::any_of(
      EXEMPT_FILE_SUFFIXES, [&](llvm::StringRef suffix) { return file.str().ends_with(suffix); });
}

}  // namespace

void LegacyAbortSignalCheck::registerMatchers(clang::ast_matchers::MatchFinder* Finder) {
  using namespace clang::ast_matchers;

  auto legacyClass =
      cxxRecordDecl(hasAnyName("::workerd::api::AbortSignal", "::workerd::api::AbortController"))
          .bind("class");

  // Each written name of a class is a TypeLoc of its record type: in a
  // declaration's type, a template argument, a nested name specifier such as
  // `AbortSignal::`, a base specifier or a sizeof.
  Finder->addMatcher(typeLoc(loc(recordType(hasDeclaration(legacyClass)))).bind("name"), this);
}

void LegacyAbortSignalCheck::check(const clang::ast_matchers::MatchFinder::MatchResult& Result) {
  const auto* name = Result.Nodes.getNodeAs<clang::TypeLoc>("name");
  const auto* legacyClass = Result.Nodes.getNodeAs<clang::CXXRecordDecl>("class");
  if (name == nullptr || legacyClass == nullptr) return;

  clang::SourceLocation loc = name->getBeginLoc();
  if (loc.isInvalid() || isWrittenInExemptFile(*Result.SourceManager, loc)) return;

  diag(loc,
      "use of the C++ %0 outside the JsAbortSignal bridge; use JsAbortSignal, so that the "
      "AbortSignal implementation can be selected")
      << legacyClass->getName() << name->getSourceRange();
}

}  // namespace workerd::clang_tidy
