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
  "capnp::Capability::Client",
  "capnp::ClientHook",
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
  // Non-owning.
  "kj::ArrayPtr",
  "kj::Ptr",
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
};

struct Finding {
  Hazard hazard;
  const clang::FieldDecl* site = nullptr;
  clang::QualType type;
};

// Walks the members of one resource field. Each hazard is recorded at the field it is reported
// at: the resource's field for a hazard in its own type or in a library container's arguments,
// or the field of a struct the resource holds for a hazard inside that struct.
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
      // A pointee that is incomplete here is examined in the translation units that define it,
      // unless it is a library type, which is classified by name and template arguments.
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

  // The first template argument of `record`, or a null type if it has none or it is dependent.
  static clang::QualType firstTypeArgument(const clang::CXXRecordDecl* record) {
    const auto* spec = llvm::dyn_cast<clang::ClassTemplateSpecializationDecl>(record);
    if (spec == nullptr || spec->getTemplateArgs().size() == 0) return {};
    const auto& argument = spec->getTemplateArgs()[0];
    if (argument.getKind() != clang::TemplateArgument::Type) return {};
    auto type = argument.getAsType();
    if (type.isNull() || type->isDependentType()) return {};
    return type;
  }
};

}  // namespace

void ThreadBoundMemberCheck::registerMatchers(clang::ast_matchers::MatchFinder* Finder) {
  using namespace clang::ast_matchers;
  Finder->addMatcher(cxxRecordDecl(isDefinition(), unless(isImplicit()),
                         isSameOrDerivedFrom(hasName("::workerd::jsg::Object")),
                         unless(hasName("::workerd::jsg::Object")))
                         .bind("resource"),
      this);
}

void ThreadBoundMemberCheck::onStartOfTranslationUnit() {
  reported.clear();
}

void ThreadBoundMemberCheck::check(const clang::ast_matchers::MatchFinder::MatchResult& Result) {
  const auto* resource = Result.Nodes.getNodeAs<clang::CXXRecordDecl>("resource");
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

}  // namespace workerd::clang_tidy
