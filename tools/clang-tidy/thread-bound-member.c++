// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "thread-bound-member.h"

#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/Type.h"
#include "clang/ASTMatchers/ASTMatchFinder.h"
#include "clang/ASTMatchers/ASTMatchers.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"

#include <string>

namespace workerd::clang_tidy {

namespace {

enum class Hazard { SHARED, ASYNC };

// The names of the namespaces enclosing `decl`, outermost first, leaving out inline namespaces
// such as libc++'s std::__1.
llvm::SmallVector<llvm::StringRef, 4> enclosingNamespaces(const clang::Decl* decl) {
  llvm::SmallVector<llvm::StringRef, 4> names;
  for (const auto* context = decl->getDeclContext(); context != nullptr;
       context = context->getParent()) {
    if (const auto* ns = llvm::dyn_cast<clang::NamespaceDecl>(context)) {
      if (!ns->isInline()) names.insert(names.begin(), ns->getName());
    }
  }
  return names;
}

bool isInJsg(const clang::Decl* decl) {
  auto names = enclosingNamespaces(decl);
  return names.size() >= 2 && names[0] == "workerd" && names[1] == "jsg";
}

// Library types are classified by name and by their template arguments, never by their fields.
bool isLibrary(const clang::Decl* decl) {
  auto names = enclosingNamespaces(decl);
  if (names.empty()) return false;
  auto top = names[0];
  return top == "kj" || top == "std" || top == "v8" || top == "capnp" || top == "cppgc" ||
      top == "__gnu_cxx" || isInJsg(decl);
}

// The qualified name of `record`, or of its template if it is a specialization, without template
// arguments: "kj::Rc" for kj::Rc<Foo>.
std::string templateOrRecordName(const clang::CXXRecordDecl* record) {
  if (const auto* spec = llvm::dyn_cast<clang::ClassTemplateSpecializationDecl>(record)) {
    return spec->getSpecializedTemplate()->getQualifiedNameAsString();
  }
  return record->getQualifiedNameAsString();
}

bool isOrDerivesFrom(const clang::CXXRecordDecl* record, llvm::StringRef name) {
  if (record == nullptr) return false;
  if (templateOrRecordName(record) == name) return true;
  const auto* definition = record->getDefinition();
  if (definition == nullptr) return false;
  for (const auto& base: definition->bases()) {
    if (isOrDerivesFrom(base.getType()->getAsCXXRecordDecl(), name)) return true;
  }
  return false;
}

// Bases of the KJ and Cap'n Proto types that belong to one thread's event loop.
const llvm::StringRef kThreadBoundBases[] = {
  "kj::AsyncObject",
  "kj::Promise",
  "kj::ForkedPromise",
  "kj::PromiseFulfiller",
  "kj::HttpClient",
  "kj::HttpService",
  "kj::WebSocket",
  "kj::Network",
  "kj::DatagramPort",
  "kj::ConnectionReceiver",
  "kj::NetworkAddress",
  "kj::AsyncIoProvider",
  "kj::LowLevelAsyncIoProvider",
  "capnp::Capability::Client",
  "capnp::ClientHook",
  "capnp::PipelineHook",
  "capnp::RequestHook",
  "capnp::ResponseHook",
  "capnp::Response",
  "capnp::Request",
  "capnp::StreamingRequest",
  "capnp::CallContext",
  "capnp::StreamingCallContext",
  "capnp::AnyPointer::Pipeline",
  "capnp::AnyStruct::Pipeline",
};

bool isThreadBound(const clang::CXXRecordDecl* record) {
  // Made to be fulfilled, and dropped, from any thread.
  if (isOrDerivesFrom(record, "kj::CrossThreadPromiseFulfiller")) return false;
  for (auto name: kThreadBoundBases) {
    if (isOrDerivesFrom(record, name)) return true;
  }
  return false;
}

// Reference-counted without atomics. This includes jsg::Wrappable: only a jsg::Ref, which the
// check stops at, defers releasing one to the isolate lock.
bool isNonAtomicRefcounted(const clang::CXXRecordDecl* record) {
  return isOrDerivesFrom(record, "kj::Refcounted") &&
      !isOrDerivesFrom(record, "kj::AtomicRefcounted");
}

// Types that hand destruction to the right thread, or that hold no thread-bound state.
const llvm::StringRef kSafeTemplates[] = {
  "workerd::IoOwn",
  "workerd::IoPtr",
  "workerd::ReverseIoOwn",
  // Non-owning. Note: kj::Weak's control block (kj::_::WeakCell) uses a non-atomic refcount, so
  // kj::Weak is only safe on the V8 heap when its referent is also isolate-lock-only (e.g.
  // ValueQueue/ByteQueue in streams/standard.h and streams/queue.c++). Exempted here to avoid
  // flagging isolate-lock-only stream internals.
  "kj::ArrayPtr",
  "kj::Ptr",
  "kj::Weak",
  "std::reference_wrapper",
};

// jsg containers whose element types are examined. Every other jsg type is a handle that jsg
// manages under the isolate lock.
const llvm::StringRef kJsgContainers[] = {
  "workerd::jsg::Optional",
  "workerd::jsg::LenientOptional",
  "workerd::jsg::Sequence",
  "workerd::jsg::Dict",
  // Holds its value by value until it is first wrapped.
  "workerd::jsg::MemoizedIdentity",
  // Wraps a user lambda and its visitForGc helper for JSG_VISITABLE_LAMBDA.
  "workerd::jsg::VisitableLambda",
};

struct Finding {
  Hazard hazard;
  const clang::FieldDecl* site = nullptr;
  clang::QualType type;
};

// The first template argument of `record`, or a null type if it has none or it is dependent.
clang::QualType firstTypeArgument(const clang::CXXRecordDecl* record) {
  const auto* spec = llvm::dyn_cast<clang::ClassTemplateSpecializationDecl>(record);
  if (spec == nullptr || spec->getTemplateArgs().size() == 0) return {};
  const auto& argument = spec->getTemplateArgs()[0];
  if (argument.getKind() != clang::TemplateArgument::Type) return {};
  auto type = argument.getAsType();
  if (type.isNull() || type->isDependentType()) return {};
  return type;
}

// Walks a type graph for either a resource field or a V8-heap call-site argument/result type.
// Each hazard records the FieldDecl it was found through: the resource's field or nested struct
// field for resource checks, or a nested field/capture for call-site checks (null when the hazard
// is in the call-site type itself).
class Walker {
 public:
  llvm::SmallVector<Finding, 2> findings;

  void walkType(clang::QualType type, const clang::FieldDecl* site) {
    if (type.isNull()) return;
    type = type.getCanonicalType().getUnqualifiedType();
    const auto* t = type.getTypePtr();
    if (t->isDependentType()) return;
    if (t->isPointerType() || t->isReferenceType() || t->isMemberPointerType()) return;
    if (const auto* array = llvm::dyn_cast<clang::ArrayType>(t)) {
      walkType(array->getElementType(), site);
      return;
    }
    if (const auto* record = t->getAsCXXRecordDecl()) walkRecord(record, type, site);
  }

  // The fields of a struct that the resource holds by value or through an exclusive kj::Own, and
  // of its bases.
  void walkFields(const clang::CXXRecordDecl* record) {
    const auto* definition = record->getDefinition();
    if (definition == nullptr || !visited[asyncOnly].insert(definition).second) return;
    for (const auto& base: definition->bases()) {
      const auto* baseRecord = base.getType()->getAsCXXRecordDecl();
      if (baseRecord == nullptr || isLibrary(baseRecord)) continue;
      if (isOrDerivesFrom(baseRecord, "workerd::jsg::Object")) continue;
      walkFields(baseRecord);
    }
    for (const auto* field: definition->fields()) walkType(field->getType(), field);
  }

 private:
  // Set while walking the pointee of an atomic owner, whose last reference may be dropped on any
  // thread: its own shared ownership is then outside this check, but its async objects are not.
  bool asyncOnly = false;
  // The structs already walked, in each mode.
  llvm::SmallPtrSet<const clang::CXXRecordDecl*, 16> visited[2];

  void addFinding(Hazard hazard, const clang::FieldDecl* site, clang::QualType type) {
    if (hazard == Hazard::SHARED && asyncOnly) return;
    findings.push_back({hazard, site, type});
  }

  // The object behind an owner that destroys it with its last reference.
  void walkPointee(clang::QualType pointeeType, const clang::FieldDecl* site) {
    const auto* pointee = pointeeType.isNull() ? nullptr : pointeeType->getAsCXXRecordDecl();
    if (pointee == nullptr) return;
    if (isLibrary(pointee)) {
      // Such as a kj::Maybe: classified like the same type held by value.
      walkType(pointeeType, site);
    } else if (isThreadBound(pointee)) {
      // Such as a stream implementation, which the last reference destroys off its event loop.
      addFinding(Hazard::ASYNC, site, pointeeType);
    } else if (!isOrDerivesFrom(pointee, "workerd::jsg::Object")) {
      walkFields(pointee);
    }
  }

  void walkAtomicPointee(clang::QualType pointeeType, const clang::FieldDecl* site) {
    bool outer = asyncOnly;
    asyncOnly = true;
    walkPointee(pointeeType, site);
    asyncOnly = outer;
  }

  void walkRecord(
      const clang::CXXRecordDecl* record, clang::QualType type, const clang::FieldDecl* site) {
    auto name = templateOrRecordName(record);
    for (auto safe: kSafeTemplates) {
      if (name == safe) return;
    }

    if (name == "kj::Rc" || name == "kj::WeakRc") {
      // kj::Rc counts without atomics whatever it points to, and so does the cell behind a
      // kj::WeakRc; kj::Arc is the atomic one.
      addFinding(Hazard::SHARED, site, type);
      return;
    }
    if (name == "workerd::RingBuffer") {
      // Its elements live in raw storage, so its fields don't show their type.
      walkTypeArguments(record, site);
      return;
    }
    if (name == "kj::Arc") {
      walkAtomicPointee(firstTypeArgument(record), site);
      return;
    }
    if (name == "workerd::jsg::IsolateRc") {
      // Its count is safe, but its object is destroyed under the isolate lock on any thread, as a
      // resource is.
      walkPointee(firstTypeArgument(record), site);
      return;
    }
    if (name == "kj::Own" || name == "workerd::jsg::TracedOwn") {
      // A jsg::TracedOwn owns its object exclusively, as a kj::Own does.
      auto pointeeType = firstTypeArgument(record);
      const auto* pointee = pointeeType.isNull() ? nullptr : pointeeType->getAsCXXRecordDecl();
      if (pointee == nullptr) return;
      // A pointee that is incomplete here cannot be inspected in this TU (for resource members,
      // TUs that define the pointee examine it; for call-site checks where the call's TU does not
      // define the pointee, this is a known limitation). Library types are still classified by
      // name and template arguments.
      if (pointee->getDefinition() == nullptr && !isLibrary(pointee)) return;
      if (isOrDerivesFrom(pointee, "kj::AtomicRefcounted")) {
        walkAtomicPointee(pointeeType, site);
      } else if (isNonAtomicRefcounted(pointee)) {
        addFinding(Hazard::SHARED, site, type);
      } else if (isThreadBound(pointee)) {
        addFinding(Hazard::ASYNC, site, type);
      } else {
        // An exclusive owner: the pointee dies with the resource.
        walkPointee(pointeeType, site);
      }
      return;
    }
    if (isThreadBound(record)) {
      addFinding(Hazard::ASYNC, site, type);
      return;
    }

    if (record->isLambda()) {
      walkFields(record);
      return;
    }

    if (isInJsg(record)) {
      for (auto container: kJsgContainers) {
        if (name == container) walkTypeArguments(record, site);
      }
      return;
    }
    if (isLibrary(record)) {
      walkTypeArguments(record, site);
      return;
    }
    if (!isOrDerivesFrom(record, "workerd::jsg::Object")) walkFields(record);
  }

  void walkTypeArguments(const clang::CXXRecordDecl* record, const clang::FieldDecl* site) {
    const auto* spec = llvm::dyn_cast<clang::ClassTemplateSpecializationDecl>(record);
    if (spec == nullptr) return;
    for (const auto& argument: spec->getTemplateArgs().asArray()) {
      walkTemplateArgument(argument, site);
    }
  }

  void walkTemplateArgument(const clang::TemplateArgument& argument, const clang::FieldDecl* site) {
    if (argument.getKind() == clang::TemplateArgument::Type) {
      walkType(argument.getAsType(), site);
    } else if (argument.getKind() == clang::TemplateArgument::Pack) {
      for (const auto& element: argument.pack_elements()) walkTemplateArgument(element, site);
    }
  }
};

// If `type` is `workerd::jsg::Promise<T>`, returns `T`; otherwise returns a null QualType.
clang::QualType extractJsgPromiseValueType(clang::QualType type) {
  if (type.isNull()) return {};
  type = type.getCanonicalType().getUnqualifiedType();
  const auto* record = type->getAsCXXRecordDecl();
  if (record == nullptr || templateOrRecordName(record) != "workerd::jsg::Promise") return {};
  return firstTypeArgument(record);
}

bool isInternalJsgOrIoContextBridge(const clang::FunctionDecl* func) {
  for (const clang::DeclContext* ctx = func; ctx != nullptr; ctx = ctx->getParent()) {
    const auto* fn = llvm::dyn_cast<clang::FunctionDecl>(ctx);
    if (fn == nullptr) continue;
    auto qname = fn->getQualifiedNameAsString();
    if (qname.starts_with("workerd::jsg::Promise") ||
        qname.starts_with("workerd::jsg::promiseContinuation") ||
        qname == "workerd::jsg::Lock::resolvedPromise" || qname == "workerd::jsg::Lock::opaque" ||
        qname == "workerd::jsg::Lock::evalNow" ||
        qname.starts_with("workerd::IoContext::awaitIo") ||
        qname.starts_with("workerd::IoContext::awaitJs") ||
        qname == "workerd::IoContext::awaitDeferredProxy" ||
        qname == "workerd::IoContext::attachSpansInternalOnly") {
      return true;
    }
  }
  return false;
}

void reportCallFindings(clang::tidy::ClangTidyCheck& check,
    llvm::DenseSet<std::pair<clang::SourceLocation, const clang::FieldDecl*>>& reportedCalls,
    clang::SourceLocation loc,
    const Walker& walker,
    llvm::StringRef contextDesc) {
  for (const auto& finding: walker.findings) {
    if (!reportedCalls.insert({loc, finding.site}).second) continue;
    if (finding.hazard == Hazard::SHARED) {
      check.diag(loc,
          "%0 stores non-atomic shared ownership (%1) on the V8 heap; garbage collection may "
          "drop it on another thread holding the isolate lock while I/O code updates the count "
          "without the lock; pass a continuation to IoContext::awaitIo() / awaitJs(), or wrap "
          "it in IoOwn via IoContext::addObject() / addFunctor()")
          << contextDesc << finding.type;
    } else {
      check.diag(loc,
          "%0 stores a KJ async or I/O object (%1) on the V8 heap; garbage collection may "
          "destroy it on another thread holding the isolate lock, away from its event loop; "
          "pass a continuation to IoContext::awaitIo() / awaitJs(), or wrap it in IoOwn via "
          "IoContext::addObject() / addFunctor()")
          << contextDesc << finding.type;
    }
    if (finding.site != nullptr) {
      if (finding.site->getDeclName().isEmpty()) {
        check.diag(finding.site->getLocation(), "captured here", clang::DiagnosticIDs::Note);
      } else {
        check.diag(finding.site->getLocation(), "through %0", clang::DiagnosticIDs::Note)
            << finding.site;
      }
    }
  }
}

}  // namespace

void ThreadBoundMemberCheck::registerMatchers(clang::ast_matchers::MatchFinder* Finder) {
  using namespace clang::ast_matchers;
  Finder->addMatcher(cxxRecordDecl(isDefinition(), unless(isImplicit()),
                         isSameOrDerivedFrom(hasName("::workerd::jsg::Object")),
                         unless(hasName("::workerd::jsg::Object")))
                         .bind("resource"),
      this);

  Finder->addMatcher(callExpr(callee(functionDecl(hasName("::workerd::jsg::wrapOpaque"))),
                         hasAncestor(functionDecl().bind("enclosingFunc")))
                         .bind("wrapOpaqueCall"),
      this);

  Finder->addMatcher(
      cxxMemberCallExpr(callee(cxxMethodDecl(hasAnyName("then", "catch_"),
                            ofClass(cxxRecordDecl(hasName("::workerd::jsg::Promise"))))),
          hasAncestor(functionDecl().bind("enclosingFunc")))
          .bind("promiseThenCall"),
      this);

  Finder->addMatcher(cxxMemberCallExpr(callee(cxxMethodDecl(hasName("resolve"),
                                           ofClass(cxxRecordDecl(hasName("Resolver"),
                                               hasParent(classTemplateSpecializationDecl(
                                                   hasName("::workerd::jsg::Promise"))))))),
                         hasAncestor(functionDecl().bind("enclosingFunc")))
                         .bind("promiseResolveCall"),
      this);

  Finder->addMatcher(
      cxxMemberCallExpr(callee(cxxMethodDecl(hasName("resolvedPromise"),
                            ofClass(cxxRecordDecl(hasName("::workerd::jsg::Lock"))))),
          hasAncestor(functionDecl().bind("enclosingFunc")))
          .bind("resolvedPromiseCall"),
      this);

  Finder->addMatcher(
      cxxMemberCallExpr(callee(cxxMethodDecl(hasName("opaque"),
                            ofClass(cxxRecordDecl(hasName("::workerd::jsg::Lock"))))),
          hasAncestor(functionDecl().bind("enclosingFunc")))
          .bind("lockOpaqueCall"),
      this);

  Finder->addMatcher(
      cxxMemberCallExpr(callee(cxxMethodDecl(hasName("evalNow"),
                            ofClass(cxxRecordDecl(hasName("::workerd::jsg::Lock"))))),
          hasAncestor(functionDecl().bind("enclosingFunc")))
          .bind("lockEvalNowCall"),
      this);

  Finder->addMatcher(
      cxxMemberCallExpr(
          callee(cxxMethodDecl(hasAnyName("awaitIo", "awaitIoWithInputLock", "awaitIoLegacy",
                                   "awaitIoWithoutPendingEvent", "awaitDeferredProxy"),
              ofClass(cxxRecordDecl(hasName("::workerd::IoContext"))))),
          hasAncestor(functionDecl().bind("enclosingFunc")))
          .bind("awaitIoCall"),
      this);

  Finder->addMatcher(
      cxxMemberCallExpr(callee(cxxMethodDecl(hasName("awaitJs"),
                            ofClass(cxxRecordDecl(hasName("::workerd::IoContext"))))),
          hasAncestor(functionDecl().bind("enclosingFunc")))
          .bind("awaitJsCall"),
      this);
}

void ThreadBoundMemberCheck::onStartOfTranslationUnit() {
  reported.clear();
  reportedCalls.clear();
}

void ThreadBoundMemberCheck::checkWrapOpaque(
    const clang::CallExpr* call, const clang::FunctionDecl* enclosingFunc) {
  if (isInternalJsgOrIoContextBridge(enclosingFunc)) return;
  if (call->getNumArgs() >= 2) {
    Walker walker;
    walker.walkType(call->getArg(1)->getType(), nullptr);
    reportCallFindings(*this, reportedCalls, call->getBeginLoc(), walker, "jsg::wrapOpaque()");
  }
}

void ThreadBoundMemberCheck::checkPromiseThen(
    const clang::CXXMemberCallExpr* call, const clang::FunctionDecl* enclosingFunc) {
  if (isInternalJsgOrIoContextBridge(enclosingFunc)) return;
  // Argument 0 is jsg::Lock&; arguments 1..N are the continuation functors stored in
  // OpaqueWrappable on the V8 heap.
  for (unsigned i = 1; i < call->getNumArgs(); ++i) {
    const auto* arg = call->getArg(i);
    Walker walker;
    walker.walkType(arg->getType(), nullptr);
    reportCallFindings(
        *this, reportedCalls, arg->getBeginLoc(), walker, "jsg::Promise continuation");
  }
  // Also check the resolved value type T of the returned jsg::Promise<T>.
  auto resultType = extractJsgPromiseValueType(call->getType());
  if (!resultType.isNull()) {
    Walker walker;
    walker.walkType(resultType, nullptr);
    reportCallFindings(*this, reportedCalls, call->getExprLoc(), walker, "jsg::Promise result");
  }
}

void ThreadBoundMemberCheck::checkPromiseResolve(
    const clang::CXXMemberCallExpr* call, const clang::FunctionDecl* enclosingFunc) {
  if (isInternalJsgOrIoContextBridge(enclosingFunc)) return;
  if (call->getNumArgs() >= 2) {
    auto argType = call->getArg(1)->getType();
    // Resolving with another jsg::Promise<T> delegates to that promise's own check.
    if (extractJsgPromiseValueType(argType).isNull()) {
      Walker walker;
      walker.walkType(argType, nullptr);
      reportCallFindings(*this, reportedCalls, call->getArg(1)->getBeginLoc(), walker,
          "jsg::Promise::Resolver::resolve()");
    }
  }
}

void ThreadBoundMemberCheck::checkLockResolvedPromise(
    const clang::CXXMemberCallExpr* call, const clang::FunctionDecl* enclosingFunc) {
  if (isInternalJsgOrIoContextBridge(enclosingFunc)) return;
  if (call->getNumArgs() >= 1) {
    Walker walker;
    walker.walkType(call->getArg(0)->getType(), nullptr);
    reportCallFindings(*this, reportedCalls, call->getArg(0)->getBeginLoc(), walker,
        "jsg::Lock::resolvedPromise()");
  }
}

void ThreadBoundMemberCheck::checkLockOpaque(
    const clang::CXXMemberCallExpr* call, const clang::FunctionDecl* enclosingFunc) {
  if (isInternalJsgOrIoContextBridge(enclosingFunc)) return;
  if (call->getNumArgs() >= 1) {
    Walker walker;
    walker.walkType(call->getArg(0)->getType(), nullptr);
    reportCallFindings(
        *this, reportedCalls, call->getArg(0)->getBeginLoc(), walker, "jsg::Lock::opaque()");
  }
}

void ThreadBoundMemberCheck::checkLockEvalNow(
    const clang::CXXMemberCallExpr* call, const clang::FunctionDecl* enclosingFunc) {
  if (isInternalJsgOrIoContextBridge(enclosingFunc)) return;
  auto resultType = extractJsgPromiseValueType(call->getType());
  if (!resultType.isNull()) {
    Walker walker;
    walker.walkType(resultType, nullptr);
    reportCallFindings(*this, reportedCalls, call->getExprLoc(), walker, "jsg::Lock::evalNow()");
  }
}

void ThreadBoundMemberCheck::checkAwaitIo(
    const clang::CXXMemberCallExpr* call, const clang::FunctionDecl* enclosingFunc) {
  if (isInternalJsgOrIoContextBridge(enclosingFunc)) return;
  auto resultType = extractJsgPromiseValueType(call->getType());
  if (!resultType.isNull()) {
    Walker walker;
    walker.walkType(resultType, nullptr);
    reportCallFindings(
        *this, reportedCalls, call->getExprLoc(), walker, "IoContext::awaitIo() result");
  }
}

void ThreadBoundMemberCheck::checkAwaitJs(
    const clang::CXXMemberCallExpr* call, const clang::FunctionDecl* enclosingFunc) {
  if (isInternalJsgOrIoContextBridge(enclosingFunc)) return;
  // In 3-argument awaitJs(js, promise, func), GC-visitable functors (JSG_VISITABLE_LAMBDA) are
  // stored in the JS `.then()` handler on the V8 heap so V8 GC can trace their captures, whereas
  // non-visitable functors live in IoOwn on the IoContext.
  if (call->getNumArgs() >= 3) {
    const auto* arg = call->getArg(2);
    auto canonical = arg->getType().getCanonicalType().getUnqualifiedType();
    if (const auto* record = canonical->getAsCXXRecordDecl()) {
      if (templateOrRecordName(record) == "workerd::jsg::VisitableLambda") {
        Walker walker;
        walker.walkType(arg->getType(), nullptr);
        reportCallFindings(*this, reportedCalls, arg->getBeginLoc(), walker,
            "IoContext::awaitJs() visitable continuation");
      }
    }
  }
}

void ThreadBoundMemberCheck::checkResource(const clang::CXXRecordDecl* resource) {
  if (resource == nullptr || resource->isDependentContext()) return;

  auto report = [&](const Finding& finding, const clang::FieldDecl* top) {
    if (!reported.insert({top, finding.site}).second) return;
    if (finding.hazard == Hazard::SHARED) {
      diag(top->getLocation(),
          "%0 holds non-atomic shared ownership (%1); the JSG resource %2 may drop it on another "
          "thread holding the isolate lock while I/O code updates the count without the lock; "
          "share it through jsg::IsolateRc if only JavaScript heap objects hold it, and otherwise "
          "through kj::Arc or an IoOwn")
          << top << finding.type << resource;
    } else {
      diag(top->getLocation(),
          "%0 holds a KJ async or I/O object (%1); the JSG resource %2 may destroy it on another "
          "thread holding the isolate lock, away from its event loop; hold it in an IoOwn")
          << top << finding.type << resource;
    }
    if (finding.site != top) {
      diag(finding.site->getLocation(), "through %0", clang::DiagnosticIDs::Note) << finding.site;
    }
  };

  // Fields of the resource itself, and of its direct and indirect bases that are not themselves
  // resources (which are matched on their own).
  llvm::SmallVector<const clang::CXXRecordDecl*, 4> holders = {resource};
  for (size_t i = 0; i < holders.size(); ++i) {
    for (const auto& base: holders[i]->bases()) {
      const auto* baseRecord = base.getType()->getAsCXXRecordDecl();
      if (baseRecord == nullptr || isLibrary(baseRecord)) continue;
      if (isOrDerivesFrom(baseRecord, "workerd::jsg::Object")) continue;
      const auto* definition = baseRecord->getDefinition();
      if (definition != nullptr && !llvm::is_contained(holders, definition)) {
        holders.push_back(definition);
      }
    }
  }
  for (const auto* holder: holders) {
    for (const auto* field: holder->fields()) {
      Walker walker;
      walker.walkType(field->getType(), field);
      for (const auto& finding: walker.findings) report(finding, field);
    }
  }
}

void ThreadBoundMemberCheck::check(const clang::ast_matchers::MatchFinder::MatchResult& Result) {
  const auto* enclosingFunc = Result.Nodes.getNodeAs<clang::FunctionDecl>("enclosingFunc");

  if (const auto* call = Result.Nodes.getNodeAs<clang::CallExpr>("wrapOpaqueCall")) {
    checkWrapOpaque(call, enclosingFunc);
  } else if (const auto* call =
                 Result.Nodes.getNodeAs<clang::CXXMemberCallExpr>("promiseThenCall")) {
    checkPromiseThen(call, enclosingFunc);
  } else if (const auto* call =
                 Result.Nodes.getNodeAs<clang::CXXMemberCallExpr>("promiseResolveCall")) {
    checkPromiseResolve(call, enclosingFunc);
  } else if (const auto* call =
                 Result.Nodes.getNodeAs<clang::CXXMemberCallExpr>("resolvedPromiseCall")) {
    checkLockResolvedPromise(call, enclosingFunc);
  } else if (const auto* call =
                 Result.Nodes.getNodeAs<clang::CXXMemberCallExpr>("lockOpaqueCall")) {
    checkLockOpaque(call, enclosingFunc);
  } else if (const auto* call =
                 Result.Nodes.getNodeAs<clang::CXXMemberCallExpr>("lockEvalNowCall")) {
    checkLockEvalNow(call, enclosingFunc);
  } else if (const auto* call = Result.Nodes.getNodeAs<clang::CXXMemberCallExpr>("awaitIoCall")) {
    checkAwaitIo(call, enclosingFunc);
  } else if (const auto* call = Result.Nodes.getNodeAs<clang::CXXMemberCallExpr>("awaitJsCall")) {
    checkAwaitJs(call, enclosingFunc);
  } else {
    checkResource(Result.Nodes.getNodeAs<clang::CXXRecordDecl>("resource"));
  }
}

}  // namespace workerd::clang_tidy
