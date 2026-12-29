#include "worker-fs.h"

#include <workerd/io/io-context.h>
#include <workerd/io/tracer.h>
#include <workerd/util/uuid.h>
#include <workerd/util/weak-refs.h>

#include <kj/encoding.h>

#include <algorithm>

namespace workerd {

#define DEFINE_DEFAULTS_FOR_ROOTS(name, path)                                                      \
  const jsg::Url FsMap::kDefault##name##Path = path##_url;
KNOWN_VFS_ROOTS(DEFINE_DEFAULTS_FOR_ROOTS)
#undef DEFINE_DEFAULTS_FOR_ROOTS

// Helper function to get the current working directory path.
// Returns the Cwd if available, otherwise returns an empty path (root).
kj::Maybe<kj::PathPtr> getCurrentWorkingDirectory() {
  KJ_IF_SOME(ioContext, IoContext::tryCurrent()) {
    return ioContext.getTmpDirStoreScope().getCwd();
  }
  if (TmpDirStoreScope::hasCurrent()) {
    return TmpDirStoreScope::current().getCwd();
  }
  return kj::none;
}

// Helper function to set the current working directory path.
// Returns false if no context is available.
bool setCurrentWorkingDirectory(kj::Path newCwd) {
  KJ_IF_SOME(ioContext, IoContext::tryCurrent()) {
    ioContext.getTmpDirStoreScope().setCwd(kj::mv(newCwd));
    return true;
  } else if (TmpDirStoreScope::hasCurrent()) {
    TmpDirStoreScope::current().setCwd(kj::mv(newCwd));
    return true;
  }
  return false;
}

namespace {
// Maximum distinct symlinks that can be traversed during a single resolution.
static constexpr size_t kMaxSymlinkDepth = 256;

// The SymbolicLinkRecursionGuardScope is used on-stack to guard against
// circular symbolic links. As soon as a cycle is detected, it throws.
// Since resolution is always synchronous, we can use thread-local to
// track the current scope, allowing multiple scopes to be in the stack
// without needed to pass the guard around or do any other bookkeeping.
thread_local SymbolicLinkRecursionGuardScope* symbolicLinkGuard = nullptr;

// Thread-local storage to track the current temp directory storage scope
// on the stack.
static thread_local TmpDirStoreScope* tmpDirStorageScope = nullptr;

// Active iterative teardown queue for ~DirectoryBase(), shared across writable and read-only
// DirectoryBase instantiations so destroying deep directory trees uses constant stack space.
thread_local kj::Vector<kj::HashMap<kj::String, Directory::Item>>* activeDirectoryTeardown =
    nullptr;

// A ScopedRootDirectory is a special directory implementation whose contents
// are those of a directory that belongs to the current request. Outside of a
// request, it is an empty directory that refuses additions.
//
// The temp root is one: it uses the current TmpDirStoreScope to actually store
// the directory contents. The current TmpDirStoreScope can either be set on the
// stack or via the current IoContext. What this means is that every IoContext
// has it's own temporary directory that is deleted when the IoContext is
// destructed. This allows allows for top-level evaluations running outside of
// the IoContext to have their own temporary directory space should we decide
// that temp files at the global scope are useful.
class ScopedRootDirectory final: public Directory {
 public:
  ScopedRootDirectory(
      kj::StringPtr memoryName, kj::ConstFunction<kj::Maybe<kj::Rc<Directory>>()> tryGetDirectory)
      : memoryName(memoryName),
        tryGetDirectory(kj::mv(tryGetDirectory)) {}

  kj::Maybe<kj::OneOf<FsError, Stat>> stat(jsg::Lock& js, kj::PathPtr ptr) override {
    KJ_IF_SOME(dir, tryGetDirectory()) {
      return kj::Maybe<kj::OneOf<FsError, Stat>>(dir->stat(js, ptr));
    }
    if (ptr.size() == 0) {
      return kj::Maybe<kj::OneOf<FsError, Stat>>(Stat{
        .type = FsType::DIRECTORY,
        .size = 0,
        .lastModified = kj::UNIX_EPOCH,
        .writable = true,
      });
    }
    return kj::none;
  }

  size_t count(jsg::Lock& js, kj::Maybe<FsType> typeFilter = kj::none) override {
    KJ_IF_SOME(dir, tryGetDirectory()) {
      return dir->count(js, typeFilter);
    }
    return 0;
  }

  Entry* begin() override {
    KJ_IF_SOME(dir, tryGetDirectory()) {
      return dir->begin();
    }
    return nullptr;
  }

  Entry* end() override {
    KJ_IF_SOME(dir, tryGetDirectory()) {
      return dir->end();
    }
    return nullptr;
  }

  const Entry* begin() const override {
    KJ_IF_SOME(dir, tryGetDirectory()) {
      return dir->begin();
    }
    return nullptr;
  }

  const Entry* end() const override {
    KJ_IF_SOME(dir, tryGetDirectory()) {
      return dir->end();
    }
    return nullptr;
  }

  kj::Maybe<FsNodeWithError> tryOpen(
      jsg::Lock& js, kj::PathPtr path, OpenOptions options = {}) override {
    KJ_IF_SOME(dir, tryGetDirectory()) {
      return dir->tryOpen(js, path, kj::mv(options));
    }
    return kj::none;
  }

  kj::Maybe<FsError> add(jsg::Lock& js, kj::StringPtr name, Item entry) override {
    KJ_IF_SOME(dir, tryGetDirectory()) {
      return dir->add(js, name, kj::mv(entry));
    }
    return FsError::NOT_PERMITTED;
  }

  kj::OneOf<FsError, bool> remove(
      jsg::Lock& js, kj::PathPtr path, RemoveOptions options = {}) override {
    KJ_IF_SOME(dir, tryGetDirectory()) {
      return dir->remove(js, path, kj::mv(options));
    }
    return false;
  }

  kj::Maybe<FsBacking&> getBacking() override {
    // The scope that holds the current directory keeps it, and so its backing, alive.
    KJ_IF_SOME(dir, tryGetDirectory()) {
      return dir->getBacking();
    }
    return kj::none;
  }

  const Directory* unwrapDirectory() const override {
    KJ_IF_SOME(dir, tryGetDirectory()) {
      return dir->unwrapDirectory();
    }
    return this;
  }

  kj::Maybe<FsError> rename(
      jsg::Lock& js, kj::StringPtr name, Directory& dest, kj::StringPtr destName) override {
    KJ_IF_SOME(dir, tryGetDirectory()) {
      return dir->rename(js, name, dest, destName);
    }
    return FsError::NOT_PERMITTED;
  }

  kj::StringPtr jsgGetMemoryName() const override {
    return memoryName;
  }

  size_t jsgGetMemorySelfSize() const override {
    return sizeof(ScopedRootDirectory);
  }

  void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const override {
    // The memory contents of this directory are not tracked. This is
    // because they are entirely dependent on the current storage scope
    // or IoContext. However, it is not likely that jsgGetMemoryInfo
    // will be called when either of these are current.
  }

  kj::StringPtr getUniqueId(jsg::Lock&) const override {
    KJ_IF_SOME(id, maybeUniqueId) {
      return id;
    }
    // Generating a UUID requires randomness, which requires an IoContext.
    auto& ioContext = JSG_REQUIRE_NONNULL(
        IoContext::tryCurrent(), Error, "Cannot generate a unique ID outside of a request");
    maybeUniqueId = workerd::randomUUID(ioContext.getEntropySource());
    return KJ_ASSERT_NONNULL(maybeUniqueId);
  }

 private:
  kj::StringPtr memoryName;
  // The current request's directory, if there is a current request.
  kj::ConstFunction<kj::Maybe<kj::Rc<Directory>>()> tryGetDirectory;
  mutable kj::Maybe<kj::String> maybeUniqueId;
};

// LazyDirectory is a directory that is lazily loaded on first access.
// It is used, for example, by bundle-fs to load the bundle directory
// from the worker configuration lazily when the directory is first
// accessed in order to avoid the cost of loading the entire bundle if
// the worker never actually accesses it.
class LazyDirectory final: public Directory {
 public:
  LazyDirectory(kj::Function<kj::Rc<Directory>()> func): lazyDir(kj::mv(func)) {}

  kj::Maybe<kj::OneOf<FsError, Stat>> stat(jsg::Lock& js, kj::PathPtr ptr) override {
    return getDirectory()->stat(js, ptr);
  }

  size_t count(jsg::Lock& js, kj::Maybe<FsType> typeFilter = kj::none) override {
    return getDirectory()->count(js, typeFilter);
  }

  Entry* begin() override {
    return getDirectory()->begin();
  }

  Entry* end() override {
    return getDirectory()->end();
  }

  const Entry* begin() const override {
    return getDirectory()->begin();
  }

  const Entry* end() const override {
    return getDirectory()->end();
  }

  kj::Maybe<FsNodeWithError> tryOpen(
      jsg::Lock& js, kj::PathPtr path, OpenOptions options = {}) override {
    return getDirectory()->tryOpen(js, path, kj::mv(options));
  }

  kj::Maybe<FsError> add(jsg::Lock& js, kj::StringPtr name, Item item) override {
    return getDirectory()->add(js, name, kj::mv(item));
  }

  kj::OneOf<FsError, bool> remove(
      jsg::Lock& js, kj::PathPtr path, RemoveOptions options = {}) override {
    return getDirectory()->remove(js, path, kj::mv(options));
  }

  kj::StringPtr jsgGetMemoryName() const override {
    return "LazyDirectory"_kj;
  }

  size_t jsgGetMemorySelfSize() const override {
    return sizeof(LazyDirectory);
  }

  void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const override {
    // We will only track the contents of this directory if it has
    // be lazily loaded.
    KJ_SWITCH_ONEOF(lazyDir) {
      KJ_CASE_ONEOF(dir, kj::Rc<Directory>) {
        dir->jsgGetMemoryInfo(tracker);
        return;
      }
      KJ_CASE_ONEOF(func, kj::Function<kj::Rc<Directory>()>) {
        // We don't know the contents of this directory  If it has not, then the contents are yet.
        // Do not track.
        return;
      }
    }
  }

  kj::StringPtr getUniqueId(jsg::Lock& js) const override {
    return getDirectory()->getUniqueId(js);
  }

  const Directory* unwrapDirectory() const override {
    return getDirectory()->unwrapDirectory();
  }

  kj::Maybe<FsError> rename(
      jsg::Lock& js, kj::StringPtr name, Directory& dest, kj::StringPtr destName) override {
    return getDirectory()->rename(js, name, dest, destName);
  }

 private:
  mutable kj::OneOf<kj::Rc<Directory>, kj::Function<kj::Rc<Directory>()>> lazyDir;

  kj::Rc<Directory> getDirectory() const {
    KJ_SWITCH_ONEOF(lazyDir) {
      KJ_CASE_ONEOF(dir, kj::Rc<Directory>) {
        return dir.addRef();
      }
      KJ_CASE_ONEOF(func, kj::Function<kj::Rc<Directory>()>) {
        auto dir = func();
        auto ret = dir.addRef();
        lazyDir = kj::mv(dir);
        return kj::mv(ret);
      }
    }
    KJ_UNREACHABLE;
  }
};

// The address of `backing`, to compare backings by identity.
FsBacking* backingPtr(kj::Maybe<FsBacking&> backing) {
  KJ_IF_SOME(b, backing) {
    return &b;
  }
  return nullptr;
}

// Validates that the given path does not contain any path separators and
// can be parsed as a single path element. Throws if the checks fail.
bool validatePathWithNoSeparators(kj::StringPtr path) {
  try {
    auto parsed = kj::Path::parse(path);
    return parsed.size() == 1;
  } catch (kj::Exception& e) {
    return false;
  }
}

// The primary implementation of the Directory interface.
template <bool Writable = false>
class DirectoryBase final: public Directory {
 public:
  DirectoryBase() = default;

  // A writable directory whose new files and directories `backing`, if given, holds.
  explicit DirectoryBase(kj::Maybe<kj::Rc<FsBacking>> backing): backing(kj::mv(backing)) {
    KJ_DASSERT(Writable);
  }

  DirectoryBase(kj::HashMap<kj::String, Item> entries): entries(kj::mv(entries)) {
    // When this constructor is used, we assume that the directory is read-only.
    KJ_DASSERT(!Writable);
  }

  template <bool>
  friend class DirectoryBase;

  ~DirectoryBase() noexcept(false) {
    if (entries.size() == 0) return;
    clearChildParents();
    if (activeDirectoryTeardown != nullptr) {
      activeDirectoryTeardown->add(kj::mv(entries));
      return;
    }
    kj::Vector<kj::HashMap<kj::String, Item>> pending;
    activeDirectoryTeardown = &pending;
    KJ_DEFER(activeDirectoryTeardown = nullptr);
    pending.add(kj::mv(entries));
    while (!pending.empty()) {
      auto map = kj::mv(pending.back());
      pending.removeLast();
    }
  }

  kj::Maybe<kj::OneOf<FsError, Stat>> stat(jsg::Lock& js, kj::PathPtr ptr) override {
    DirectoryBase* cur = descend(ptr);
    // When the path ptr size is 0, then we're looking for the stat of this directory.
    if (ptr.size() == 0) {
      return kj::Maybe<kj::OneOf<FsError, Stat>>(Stat{
        .type = FsType::DIRECTORY,
        .size = 0,
        .lastModified = kj::UNIX_EPOCH,
        .writable = Writable,
      });
    }

    // Otherwise, we need to look up the entry...
    KJ_IF_SOME(found, cur->entries.find(ptr[0])) {
      KJ_SWITCH_ONEOF(found) {
        KJ_CASE_ONEOF(file, kj::Rc<File>) {
          // We found a file. If the remaining path is empty, yay! Return the stat.
          if (ptr.size() == 1) {
            return kj::Maybe<kj::OneOf<FsError, Stat>>(file->stat(js));
          }
          // Otherwise we'll fall through to return kj::none
        }
        KJ_CASE_ONEOF(dir, kj::Rc<Directory>) {
          // We found a directory. We can just ask it for the stat. If the path
          // ends up being empty, then that directory will return it's own stat.
          return dir->stat(js, ptr.slice(1, ptr.size()));
        }
        KJ_CASE_ONEOF(link, kj::Rc<SymbolicLink>) {
          // We found a symbolic link. We will resolve it and, if it resolves
          // to something, we will ask it for the stat. Otherwise we return
          // kj::none.
          SymbolicLinkRecursionGuardScope guardScope;
          KJ_IF_SOME(err, guardScope.checkSeen(link.get())) {
            return kj::Maybe<kj::OneOf<FsError, Stat>>(err);
          }
          KJ_IF_SOME(resolved, link->resolve(js)) {
            KJ_SWITCH_ONEOF(resolved) {
              KJ_CASE_ONEOF(file, kj::Rc<File>) {
                return kj::Maybe<kj::OneOf<FsError, Stat>>(file->stat(js));
              }
              KJ_CASE_ONEOF(dir, kj::Rc<Directory>) {
                return dir->stat(js, ptr.slice(1, ptr.size()));
              }
              KJ_CASE_ONEOF(err, FsError) {
                return kj::Maybe<kj::OneOf<FsError, Stat>>(err);
              }
            }
            KJ_UNREACHABLE;
          }
        }
      }
    }
    return kj::none;
  }

  size_t count(jsg::Lock& js, kj::Maybe<FsType> typeFilter = kj::none) override {
    KJ_IF_SOME(type, typeFilter) {
      return std::count_if(begin(), end(), [type](const auto& entry) {
        KJ_SWITCH_ONEOF(entry.value) {
          KJ_CASE_ONEOF(file, kj::Rc<File>) {
            return type == FsType::FILE;
          }
          KJ_CASE_ONEOF(dir, kj::Rc<Directory>) {
            return type == FsType::DIRECTORY;
          }
          KJ_CASE_ONEOF(link, kj::Rc<SymbolicLink>) {
            return type == FsType::SYMLINK;
          }
        }
        KJ_UNREACHABLE;
      });
    }
    return entries.size();
  }

  Entry* begin() override {
    return entries.begin();
  }

  Entry* end() override {
    return entries.end();
  }

  const Entry* begin() const override {
    return entries.begin();
  }

  const Entry* end() const override {
    return entries.end();
  }

  kj::Maybe<FsNodeWithError> tryOpen(
      jsg::Lock& js, kj::PathPtr path, OpenOptions opts = {}) override {
    DirectoryBase* cur = descend(path);
    if (path.size() == 0) {
      // An empty path ends up just returning this directory.
      return kj::Maybe<FsNodeWithError>(kj::Rc<Directory>(cur->addRefToThis()));
    }

    KJ_IF_SOME(found, cur->entries.find(path[0])) {
      if (path.size() == 1) {
        // We found the entry, return it.
        KJ_SWITCH_ONEOF(found) {
          KJ_CASE_ONEOF(file, kj::Rc<File>) {
            return kj::Maybe<FsNodeWithError>(file.addRef());
          }
          KJ_CASE_ONEOF(dir, kj::Rc<Directory>) {
            return kj::Maybe<FsNodeWithError>(dir.addRef());
          }
          KJ_CASE_ONEOF(link, kj::Rc<SymbolicLink>) {
            if (!opts.followLinks) {
              // If we're not following links, when we just return the link itself
              // here.
              return kj::Maybe<FsNodeWithError>(link.addRef());
            }
            // Resolve the symbolic link and return the target, guarding against
            // recursion while doing so.
            SymbolicLinkRecursionGuardScope guardScope;
            KJ_IF_SOME(err, guardScope.checkSeen(link.get())) {
              return kj::Maybe<FsNodeWithError>(err);
            }
            return link->resolve(js);
          }
        }
        KJ_UNREACHABLE;
      }

      // There's more than one component in the path, we need to keep looking.
      path = path.slice(1, path.size());
      KJ_SWITCH_ONEOF(found) {
        KJ_CASE_ONEOF(file, kj::Rc<File>) {
          // We found a file, but we were looking for a directory.
          return kj::none;
        }
        KJ_CASE_ONEOF(dir, kj::Rc<Directory>) {
          // We found a directory, continue searching.
          return dir->tryOpen(js, path, kj::mv(opts));
        }
        KJ_CASE_ONEOF(link, kj::Rc<SymbolicLink>) {
          // A link in the middle of the path is always followed, as on POSIX:
          // followLinks only applies to the last component. If the link resolves
          // to a directory, we continue searching there, otherwise we return nothing.
          SymbolicLinkRecursionGuardScope guardScope;
          KJ_IF_SOME(err, guardScope.checkSeen(link.get())) {
            return kj::Maybe<FsNodeWithError>(err);
          }
          KJ_IF_SOME(resolved, link->resolve(js)) {
            KJ_SWITCH_ONEOF(resolved) {
              KJ_CASE_ONEOF(file, kj::Rc<File>) {
                return kj::none;
              }
              KJ_CASE_ONEOF(dir, kj::Rc<Directory>) {
                return dir->tryOpen(js, path, kj::mv(opts));
              }
              KJ_CASE_ONEOF(err, FsError) {
                return kj::Maybe<FsNodeWithError>(err);
              }
            }
          } else {
            // The symbolic link does not resolve to anything.
            return kj::none;
          }
        }
      }
    }

    // If we haven't found anything, we can try to create a new file or directory
    // if the directory is writable and the createAs parameter is set.
    if constexpr (Writable) {
      KJ_IF_SOME(type, opts.createAs) {
        return cur->tryCreate(js, path, type);
      }
    } else {
      if (opts.createAs != kj::none) {
        return kj::Maybe<FsNodeWithError>(FsError::READ_ONLY);
      }
    }

    return kj::none;
  }

  kj::Maybe<FsError> add(jsg::Lock& js, kj::StringPtr name, Item fileOrDirectory) override {
    if constexpr (Writable) {
      if (!validatePathWithNoSeparators(name)) {
        return FsError::INVALID_PATH;
      }
      if (entries.find(name) != kj::none) {
        return FsError::ALREADY_EXISTS;
      }
      if (!canHold(fileOrDirectory)) {
        return FsError::CROSS_DEVICE;
      }
      KJ_IF_SOME(dir, fileOrDirectory.tryGet<kj::Rc<Directory>>()) {
        // Mounts and read-only trees are installed by Builder, never by a writable directory.
        auto* child = dynamic_cast<DirectoryBase*>(dir.get());
        if (child == nullptr || child->parent != nullptr) return FsError::NOT_PERMITTED;
        if (isOrDescendsFrom(*child)) return FsError::INVALID_PATH;
      }
      insert(name, kj::mv(fileOrDirectory));
      return kj::none;
    } else {
      return FsError::NOT_PERMITTED;
    }
  }

  // Tries to remove the file or directory at the given path. If the node does
  // not exist, false will be returned. If the node is a directory and the recursive
  // option is not set, an exception will be thrown if the directory is not empty.
  // If the directory is read only, an exception will be thrown.
  // If the node is a file, it will be removed regardless of the recursive option
  // if the directory is not read only.
  // The path must be relative to the current directory.
  kj::OneOf<FsError, bool> remove(
      jsg::Lock& js, kj::PathPtr path, RemoveOptions opts = {}) override {
    if constexpr (Writable) {
      if (path.size() == 0) return false;
      DirectoryBase* cur = descend(path);
      KJ_IF_SOME(found, cur->entries.find(path[0])) {
        KJ_SWITCH_ONEOF(found) {
          KJ_CASE_ONEOF(file, kj::Rc<File>) {
            if (path.size() != 1) return FsError::NOT_DIRECTORY;
            return cur->entries.erase(path[0]);
          }
          KJ_CASE_ONEOF(dir, kj::Rc<Directory>) {
            if (path.size() == 1) {
              if (dir->count(js) > 0 && !opts.recursive) {
                return FsError::NOT_EMPTY;
              }
              cur->unlinkChild(found);
              return cur->entries.erase(path[0]);
            }
            return dir->remove(js, path.slice(1, path.size()), kj::mv(opts));
          }
          KJ_CASE_ONEOF(link, kj::Rc<SymbolicLink>) {
            // If we found a symbolic link, we can remove it if our path
            // is exactly the symbolic link. If the path is longer, then
            // we are trying to remove the target of the symbolic link
            // which we do not allow.
            if (path.size() != 1) return FsError::NOT_DIRECTORY;
            return cur->entries.erase(path[0]);
          }
        }
      }

      return false;
    } else {
      return FsError::READ_ONLY;
    }
  }

  kj::StringPtr jsgGetMemoryName() const override {
    return "Directory"_kj;
  }

  size_t jsgGetMemorySelfSize() const override {
    return sizeof(DirectoryBase);
  }

  void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const override {
    for (auto& entry: entries) {
      KJ_SWITCH_ONEOF(entry.value) {
        KJ_CASE_ONEOF(file, kj::Rc<File>) {
          tracker.trackField("file", *file);
          break;
        }
        KJ_CASE_ONEOF(dir, kj::Rc<Directory>) {
          tracker.trackField("directory", *dir);
          break;
        }
        KJ_CASE_ONEOF(link, kj::Rc<SymbolicLink>) {
          // There's no need to track the symbolic link itself.
        }
      }
    }
  }

  kj::StringPtr getUniqueId(jsg::Lock&) const override {
    KJ_IF_SOME(id, maybeUniqueId) {
      return id;
    }
    // Generating a UUID requires randomness, which requires an IoContext.
    auto& ioContext = JSG_REQUIRE_NONNULL(
        IoContext::tryCurrent(), Error, "Cannot generate a unique ID outside of a request");
    maybeUniqueId = workerd::randomUUID(ioContext.getEntropySource());
    return KJ_ASSERT_NONNULL(maybeUniqueId);
  }

  void countTowardsIsolateLimit(jsg::Lock& js) const override {
    // We only count writable directories towards the isolate limit.
    // Why? Because read-only directories are controlled by the runtime
    // and not users and we don't want to count them against the isolate.
    if constexpr (Writable) {
      if (maybeMemoryAdjustment == kj::none) {
        maybeMemoryAdjustment = js.getExternalMemoryAdjustment(sizeof(DirectoryBase));
      }
    }
  }

  kj::Maybe<FsBacking&> getBacking() override {
    KJ_IF_SOME(b, backing) {
      return *b;
    }
    return kj::none;
  }

  kj::Maybe<FsError> rename(
      jsg::Lock& js, kj::StringPtr name, Directory& dest, kj::StringPtr destName) override {
    if constexpr (!Writable) return FsError::NOT_PERMITTED;
    // Opening the empty path gives us the actual directory behind a scoped or lazy root.
    auto destNode =
        KJ_UNWRAP_OR(dest.tryOpen(js, kj::Path(nullptr)), return FsError::NOT_PERMITTED);
    auto& destOpened =
        KJ_UNWRAP_OR(destNode.tryGet<kj::Rc<Directory>>(), return FsError::NOT_PERMITTED);
    auto* to = dynamic_cast<DirectoryBase*>(destOpened.get());
    if (to == nullptr) return FsError::NOT_PERMITTED;
    if (!validatePathWithNoSeparators(destName)) return FsError::INVALID_PATH;
    auto& source = KJ_UNWRAP_OR(entries.find(name), return FsError::NOT_FOUND);
    auto* child = childOf(source);
    if (child != nullptr && to->isOrDescendsFrom(*child)) return FsError::INVALID_PATH;
    if (!to->canHold(source)) return FsError::CROSS_DEVICE;

    Item moved;
    KJ_SWITCH_ONEOF(source) {
      KJ_CASE_ONEOF(file, kj::Rc<File>) {
        moved = file.addRef();
      }
      KJ_CASE_ONEOF(dir, kj::Rc<Directory>) {
        moved = dir.addRef();
      }
      KJ_CASE_ONEOF(link, kj::Rc<SymbolicLink>) {
        moved = link.addRef();
      }
    }
    KJ_IF_SOME(existing, to->entries.find(destName)) {
      // Two hard links to the same node are a no-op, even across parents.
      KJ_SWITCH_ONEOF(moved) {
        KJ_CASE_ONEOF(file, kj::Rc<File>) {
          KJ_IF_SOME(other, existing.template tryGet<kj::Rc<File>>()) {
            if (file.get() == other.get()) return kj::none;
          }
        }
        KJ_CASE_ONEOF(dir, kj::Rc<Directory>) {
          auto& other = KJ_UNWRAP_OR(
              existing.template tryGet<kj::Rc<Directory>>(), return FsError::NOT_DIRECTORY);
          if (dir.get() == other.get()) return kj::none;
          if (other->count(js) != 0) return FsError::NOT_EMPTY;
        }
        KJ_CASE_ONEOF(link, kj::Rc<SymbolicLink>) {
          KJ_IF_SOME(other, existing.template tryGet<kj::Rc<SymbolicLink>>()) {
            if (link.get() == other.get()) return kj::none;
          }
        }
      }
      if (child == nullptr && existing.template is<kj::Rc<Directory>>())
        return FsError::NOT_PERMITTED_ON_DIRECTORY;
      to->unlinkChild(existing);
      existing = kj::mv(moved);
      if (child != nullptr) child->parent = to;
    } else {
      // Insertion may grow the map and invalidate source. Only use the name after this point.
      to->insert(destName, kj::mv(moved));
    }
    KJ_ASSERT(entries.erase(name));
    return kj::none;
  }

 private:
  // Non-owning. Only writable directories have parents. A parent clears this before
  // releasing the entry, including when a handle outlives the parent.
  DirectoryBase* parent = nullptr;
  kj::Maybe<kj::Rc<FsBacking>> backing;
  kj::HashMap<kj::String, Item> entries;
  mutable kj::Maybe<kj::String> maybeUniqueId;
  mutable kj::Maybe<jsg::ExternalMemoryAdjustment> maybeMemoryAdjustment;

  bool isOrDescendsFrom(const DirectoryBase& ancestor) const {
    for (auto* p = this; p != nullptr; p = p->parent) {
      if (p == &ancestor) return true;
    }
    return false;
  }

  static DirectoryBase* childOf(Item& item) {
    KJ_IF_SOME(dir, item.tryGet<kj::Rc<Directory>>()) {
      return dynamic_cast<DirectoryBase*>(dir.get());
    }
    return nullptr;
  }

  void insert(kj::StringPtr name, Item item) {
    auto* child = childOf(item);
    entries.insert(kj::str(name), kj::mv(item));
    if (child != nullptr) child->parent = this;
  }

  void unlinkChild(Item& item) {
    if (auto* child = childOf(item)) {
      KJ_DASSERT(child->parent == this);
      child->parent = nullptr;
    }
  }

  void clearChildParents() {
    if constexpr (Writable) {
      for (auto& entry: entries) unlinkChild(entry.value);
    }
  }

  // Whether `item` has the same backing as this directory. Symbolic links are only paths, so any
  // directory can hold one.
  bool canHold(Item& item) {
    KJ_SWITCH_ONEOF(item) {
      KJ_CASE_ONEOF(file, kj::Rc<File>) {
        return hasSameBacking(*file);
      }
      KJ_CASE_ONEOF(dir, kj::Rc<Directory>) {
        return hasSameBacking(*dir);
      }
      KJ_CASE_ONEOF(link, kj::Rc<SymbolicLink>) {
        return true;
      }
    }
    KJ_UNREACHABLE;
  }

  // Advances across consecutive DirectoryBase children while more than one path segment remains,
  // keeping deep path lookups off the C++ call stack.
  DirectoryBase* descend(kj::PathPtr& path) {
    DirectoryBase* cur = this;
    while (path.size() > 1) {
      auto& found = KJ_UNWRAP_OR_RETURN(cur->entries.find(path[0]), cur);
      auto& dir = KJ_UNWRAP_OR_RETURN(found.tryGet<kj::Rc<Directory>>(), cur);
      auto* next = dynamic_cast<DirectoryBase*>(dir.get());
      if (next == nullptr) return cur;
      cur = next;
      path = path.slice(1, path.size());
    }
    return cur;
  }

  // Called by tryOpen to create a new file or directory at the given path.
  kj::Maybe<kj::OneOf<FsError, kj::Rc<File>, kj::Rc<Directory>>> tryCreate(
      jsg::Lock& js, kj::PathPtr path, FsType createAs) {
    using CreateResult = kj::OneOf<FsError, kj::Rc<File>, kj::Rc<Directory>>;
    KJ_DASSERT(Writable);
    KJ_DASSERT(path.size() > 0);

    CreateResult ret;
    Item leaf;
    switch (createAs) {
      case FsType::FILE: {
        KJ_SWITCH_ONEOF(newFile(js, kj::none)) {
          KJ_CASE_ONEOF(err, FsError) {
            return kj::Maybe<CreateResult>(err);
          }
          KJ_CASE_ONEOF(file, kj::Rc<File>) {
            ret = file.addRef();
            leaf = kj::mv(file);
          }
        }
        break;
      }
      case FsType::DIRECTORY: {
        auto dir = newDirectory(js);
        ret = dir.addRef();
        leaf = kj::mv(dir);
        break;
      }
      case FsType::SYMLINK: {
        return kj::Maybe<CreateResult>(FsError::NOT_PERMITTED);
      }
    }

    // Build any missing intermediate directories bottom-up so nothing is inserted into
    // `entries` unless leaf creation succeeded, and without growing the call stack.
    for (size_t i = path.size(); --i > 0;) {
      auto nextParent = newDirectory(js);
      auto& parentBase = KJ_ASSERT_NONNULL(dynamic_cast<DirectoryBase*>(nextParent.get()));
      parentBase.insert(path[i], kj::mv(leaf));
      leaf = kj::mv(nextParent);
    }
    insert(path[0], kj::mv(leaf));
    return kj::Maybe<CreateResult>(kj::mv(ret));
  }
};

// The implementation of the File interface.
class FileImpl final: public File {
 public:
  // Constructor used to create a read-only file.
  FileImpl(kj::ArrayPtr<const kj::byte> data): ownedOrView(data), lastModified(kj::UNIX_EPOCH) {}
  FileImpl(kj::Array<kj::byte>&& owned) = delete;

  // Constructor used to create a read-only file that owns its backing buffer.
  // Unlike the writable Owned mode, this does not require a jsg::Lock and its
  // contents are not counted toward the isolate external memory usage (matching
  // the non-owning read-only file). See File::newReadable(kj::Array).
  FileImpl(kj::Array<const kj::byte> owned)
      : ownedOrView(kj::mv(owned)),
        lastModified(kj::UNIX_EPOCH) {}

  // Constructor used to create a writable file.
  FileImpl(jsg::Lock& js, kj::Array<kj::byte> owned)
      : ownedOrView(Owned(js, kj::mv(owned))),
        lastModified(kj::UNIX_EPOCH) {}

  kj::Maybe<FsError> setLastModified(jsg::Lock& js, kj::Date date = kj::UNIX_EPOCH) override {
    if (isWritable()) {
      lastModified = date;
    }
    return kj::none;
  }

  Stat stat(jsg::Lock& js) override {
    return Stat{
      .type = FsType::FILE,
      .size = static_cast<uint32_t>(readableView().size()),
      .lastModified = lastModified,
      .writable = isWritable(),
    };
  }

  uint32_t read(jsg::Lock& js, uint32_t offset, kj::ArrayPtr<kj::byte> buffer) const override {
    auto data = readableView();
    if (offset >= data.size() || buffer.size() == 0) return 0;
    auto src = data.slice(offset);
    KJ_DASSERT(src.size() > 0);
    if (buffer.size() > src.size()) {
      buffer.write(src);
      return src.size();
    }
    buffer.copyFrom(src.first(buffer.size()));
    return buffer.size();
  }

  // Writes data to the file at the given offset.
  kj::OneOf<FsError, uint32_t> write(
      jsg::Lock& js, uint32_t offset, kj::ArrayPtr<const kj::byte> buffer) override {
    auto maxSize = Worker::Isolate::from(js).getLimitEnforcer().getBlobSizeLimit();
    if (buffer.size() > maxSize) {
      return FsError::FILE_SIZE_LIMIT_EXCEEDED;
    }

    size_t end = offset + buffer.size();
    if (end > maxSize || end < offset /* overflow check */) {
      return FsError::FILE_SIZE_LIMIT_EXCEEDED;
    }
    if (!isWritable()) {
      return FsError::READ_ONLY;
    }

    if (end > writableView().size()) {
      KJ_IF_SOME(err, resize(js, end)) {
        return err;
      }
    }
    writableView().slice(offset, end).copyFrom(buffer);
    return static_cast<uint32_t>(buffer.size());
  }

  kj::Maybe<FsError> resize(jsg::Lock& js, uint32_t size) override {
    if (!isWritable()) {
      return FsError::READ_ONLY;
    }
    auto& owned = ownedOrView.get<Owned>();
    if (size == owned.data.size()) return kj::none;  // Nothing to do.

    auto maxSize = Worker::Isolate::from(js).getLimitEnforcer().getBlobSizeLimit();
    if (size > maxSize) {
      return FsError::FILE_SIZE_LIMIT_EXCEEDED;
    }

    auto newData = kj::heapArray<kj::byte>(size);

    if (size > owned.data.size()) {
      // To grow the file, we need to allocate a new array, copy the old data over,
      // and replace the original.
      auto remaining = newData.asPtr();
      remaining.write(owned.data);
      remaining.fill(0);
    } else {
      newData.asPtr().copyFrom(owned.data.first(size));
    }
    owned.adjustment.setNow(js, newData.size());
    owned.data = kj::mv(newData);
    return kj::none;
  }

  kj::Maybe<FsError> fill(jsg::Lock& js, kj::byte value, kj::Maybe<uint32_t> offset) override {
    if (!isWritable()) {
      return FsError::READ_ONLY;
    }
    auto view = writableView();
    int actualOffset = offset.orDefault(0);
    if (actualOffset >= view.size() || view.size() == 0) return kj::none;
    view.slice(actualOffset).fill(value);
    return kj::none;
  }

  kj::StringPtr jsgGetMemoryName() const override {
    return "File"_kj;
  }

  size_t jsgGetMemorySelfSize() const override {
    return sizeof(FileImpl);
  }

  void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const override {
    // We only track the memory if we own the data as a writable file. Read-only
    // files (whether a view or an owned buffer) are controlled by the runtime
    // and are intentionally not counted toward the isolate external memory.
    KJ_SWITCH_ONEOF(ownedOrView) {
      KJ_CASE_ONEOF(owned, Owned) {
        tracker.trackField("owned", owned.data);
        return;
      }
      KJ_CASE_ONEOF(view, kj::ArrayPtr<const kj::byte>) {
        return;
      }
      KJ_CASE_ONEOF(ownedView, kj::Array<const kj::byte>) {
        return;
      }
    }
  }

  kj::OneOf<FsError, kj::Rc<File>> clone(jsg::Lock& js) override {
    auto maxSize = Worker::Isolate::from(js).getLimitEnforcer().getBlobSizeLimit();
    KJ_SWITCH_ONEOF(ownedOrView) {
      KJ_CASE_ONEOF(owned, Owned) {
        if (owned.data.size() > maxSize) [[unlikely]] {
          return FsError::FILE_SIZE_LIMIT_EXCEEDED;
        }
        kj::Rc<File> file = kj::rc<FileImpl>(js, kj::heapArray<kj::byte>(owned.data));
        return kj::mv(file);
      }
      KJ_CASE_ONEOF(view, kj::ArrayPtr<const kj::byte>) {
        if (view.size() > maxSize) [[unlikely]] {
          return FsError::FILE_SIZE_LIMIT_EXCEEDED;
        }
        kj::Rc<File> file = kj::rc<FileImpl>(js, kj::heapArray<kj::byte>(view));
        return kj::mv(file);
      }
      KJ_CASE_ONEOF(ownedView, kj::Array<const kj::byte>) {
        if (ownedView.size() > maxSize) [[unlikely]] {
          return FsError::FILE_SIZE_LIMIT_EXCEEDED;
        }
        kj::Rc<File> file = kj::rc<FileImpl>(js, kj::heapArray<kj::byte>(ownedView));
        return kj::mv(file);
      }
    }
    KJ_UNREACHABLE;
  }

  kj::Maybe<FsError> replace(jsg::Lock& js, kj::Rc<File> file) override {
    if (!isWritable()) {
      return FsError::READ_ONLY;
    }

    auto stat = file->stat(js);
    auto buffer = kj::heapArray<kj::byte>(stat.size);
    file->read(js, 0, buffer.asPtr());
    auto& owned = ownedOrView.get<Owned>();
    owned.adjustment.setNow(js, buffer.size());
    owned.data = kj::mv(buffer);
    lastModified = stat.lastModified;
    return kj::none;
  }

  kj::StringPtr getUniqueId(jsg::Lock&) const override {
    KJ_IF_SOME(id, maybeUniqueId) {
      return id;
    }
    // Generating a UUID requires randomness, which requires an IoContext.
    auto& ioContext = JSG_REQUIRE_NONNULL(
        IoContext::tryCurrent(), Error, "Cannot generate a unique ID outside of a request");
    maybeUniqueId = workerd::randomUUID(ioContext.getEntropySource());
    return KJ_ASSERT_NONNULL(maybeUniqueId);
  }

  void countTowardsIsolateLimit(jsg::Lock& js) const override {
    // We only count writable files towards the isolate limit. Read-only files are
    // controlled by the runtime. We don't want to count them against the isolate.
    if (isWritable()) {
      if (maybeMemoryAdjustment == kj::none) {
        maybeMemoryAdjustment = js.getExternalMemoryAdjustment(sizeof(FileImpl));
      }
    }
  }

 private:
  struct Owned {
    kj::Array<kj::byte> data;
    jsg::ExternalMemoryAdjustment adjustment;
    Owned(jsg::Lock& js, kj::Array<kj::byte>&& data)
        : data(kj::mv(data)),
          adjustment(js.getExternalMemoryAdjustment(this->data.size())) {}
  };
  // - Owned: writable, isolate-memory-tracked buffer (see Owned).
  // - kj::ArrayPtr<const kj::byte>: read-only view into caller-owned memory.
  // - kj::Array<const kj::byte>: read-only buffer owned by this file.
  // Only the Owned alternative is writable (see isWritable()).
  kj::OneOf<Owned, kj::ArrayPtr<const kj::byte>, kj::Array<const kj::byte>> ownedOrView;
  kj::Date lastModified;
  mutable kj::Maybe<kj::String> maybeUniqueId;
  mutable kj::Maybe<jsg::ExternalMemoryAdjustment> maybeMemoryAdjustment;

  bool isWritable() const {
    // Our file is only writable if it owns the actual data buffer.
    return ownedOrView.is<Owned>();
  }

  kj::ArrayPtr<kj::byte> writableView() {
    return KJ_REQUIRE_NONNULL(ownedOrView.tryGet<Owned>()).data.asPtr();
  }

  kj::ArrayPtr<const kj::byte> readableView() const {
    KJ_SWITCH_ONEOF(ownedOrView) {
      KJ_CASE_ONEOF(view, kj::ArrayPtr<const kj::byte>) {
        return view;
      }
      KJ_CASE_ONEOF(owned, Owned) {
        return owned.data.asPtr().asConst();
      }
      KJ_CASE_ONEOF(ownedView, kj::Array<const kj::byte>) {
        return ownedView.asPtr();
      }
    }
    KJ_UNREACHABLE;
  }
};

using ReadableDirectory = DirectoryBase<false>;
using WritableDirectory = DirectoryBase<true>;

}  // namespace

kj::OneOf<FsError, kj::Rc<File>> Directory::newFile(jsg::Lock& js, kj::Maybe<uint32_t> size) {
  KJ_IF_SOME(b, getBacking()) {
    return b.newFile(js);
  }
  return File::newWritable(js, size);
}

kj::Rc<Directory> Directory::newDirectory(jsg::Lock& js) {
  return Directory::newWritable(js, getBacking().map([](FsBacking& b) { return b.addRef(); }));
}

bool Directory::hasSameBacking(File& file) {
  return backingPtr(file.getBacking()) == backingPtr(getBacking());
}

bool Directory::hasSameBacking(Directory& dir) {
  return backingPtr(dir.getBacking()) == backingPtr(getBacking());
}

kj::OneOf<FsError, kj::Rc<File>> Directory::copyFile(jsg::Lock& js, kj::Rc<File> file) {
  if (hasSameBacking(*file)) {
    return file->clone(js);
  }
  // A clone would keep the file's backing.
  KJ_SWITCH_ONEOF(newFile(js)) {
    KJ_CASE_ONEOF(err, FsError) {
      return err;
    }
    KJ_CASE_ONEOF(copy, kj::Rc<File>) {
      KJ_IF_SOME(err, copy->replace(js, kj::mv(file))) {
        return err;
      }
      return kj::mv(copy);
    }
  }
  KJ_UNREACHABLE;
}

namespace {

class VirtualFileSystemImpl;

class FdHandle final {
 public:
  FdHandle(kj::Rc<WeakRef<VirtualFileSystemImpl>> weakFs, int fd): weakFs(kj::mv(weakFs)), fd(fd) {}

  ~FdHandle() noexcept(false);

 private:
  kj::Rc<WeakRef<VirtualFileSystemImpl>> weakFs;
  int fd;
};

class VirtualFileSystemImpl final: public VirtualFileSystem {
 public:
  VirtualFileSystemImpl(
      kj::Own<FsMap> fsMap, kj::Rc<Directory>&& root, kj::Own<VirtualFileSystem::Observer> observer)
      : fsMap(kj::mv(fsMap)),
        root(kj::mv(root)),
        observer(kj::mv(observer)),
        weakThis(
            kj::rc<WeakRef<VirtualFileSystemImpl>>(kj::Badge<VirtualFileSystemImpl>(), *this)) {}

  kj::Rc<OpenedFile> getStdio(jsg::Lock& js, Stdio stdio) const override;

  ~VirtualFileSystemImpl() noexcept(false) override {
    weakThis->invalidate();
  }

  kj::Rc<Directory> getRoot(jsg::Lock& js) const override {
    return root.addRef();
  }

  const jsg::Url& getBundleRoot() const override {
    return fsMap->getBundleRoot();
  }

  const jsg::Url& getTmpRoot() const override {
    return fsMap->getTempRoot();
  }

  const jsg::Url& getDevRoot() const override {
    return fsMap->getDevRoot();
  }

  kj::OneOf<FsError, kj::Rc<OpenedFile>> openFd(
      jsg::Lock& js, const jsg::Url& url, OpenOptions opts) const override {

    auto path = KJ_UNWRAP_OR(fileUrlToPath(url), return FsError::INVALID_PATH);

    // We will impose an absolute max number of total file descriptors to
    // max int... in practice, the production system should condemn the
    // worker far before this limit is reached. Note that this is not *opened*
    // file descriptors, this is total file descriptors opened. There is no
    // way to reset this counter.
    static constexpr int kMax = kj::maxValue;
    if (nextFd == kMax) {
      observer->onMaxFds(openedFiles.size());
      return FsError::TOO_MANY_OPEN_FILES;
    }

    auto rootDir = getRoot(js);

    // open(2) never creates intermediate directories.
    if (path.size() > 0) {
      KJ_IF_SOME(parent, rootDir->tryOpen(js, path.parent())) {
        KJ_SWITCH_ONEOF(parent) {
          KJ_CASE_ONEOF(dir, kj::Rc<Directory>) {}
          KJ_CASE_ONEOF(file, kj::Rc<File>) {
            return FsError::NOT_DIRECTORY;
          }
          KJ_CASE_ONEOF(link, kj::Rc<SymbolicLink>) {
            return FsError::NOT_DIRECTORY;
          }
          KJ_CASE_ONEOF(err, FsError) {
            return err;
          }
        }
      } else {
        return FsError::NOT_FOUND;
      }
    }

    if (opts.exclusive && opts.create) {
      // O_CREAT|O_EXCL fails if the path already exists.
      KJ_IF_SOME(maybeStat, rootDir->stat(js, path)) {
        KJ_SWITCH_ONEOF(maybeStat) {
          KJ_CASE_ONEOF(stat, Stat) {
            return FsError::ALREADY_EXISTS;
          }
          KJ_CASE_ONEOF(err, FsError) {
            return err;
          }
        }
        KJ_UNREACHABLE;
      }
    }

    KJ_IF_SOME(node,
        rootDir->tryOpen(js, path,
            Directory::OpenOptions{
              .createAs = opts.create ? kj::Maybe<FsType>(FsType::FILE) : kj::none,
              .followLinks = opts.followLinks,
            })) {
      KJ_SWITCH_ONEOF(node) {
        KJ_CASE_ONEOF(file, kj::Rc<File>) {
          if (opts.write) {
            auto stat = file->stat(js);
            if (!stat.writable) return FsError::NOT_PERMITTED;
            if (opts.truncate && stat.size > 0) {
              KJ_IF_SOME(err, file->resize(js, 0)) {
                return err;
              }
            }
          }
          KJ_DASSERT(openedFiles.find(nextFd) == kj::none);
          KJ_DEFER(observer->onOpen(openedFiles.size(), nextFd));
          auto fd = nextFd++;
          auto opened = kj::rc<OpenedFile>(fd, opts.read, opts.write, opts.append, kj::mv(file));
          openedFiles.insert(fd, opened.addRef());
          return kj::mv(opened);
        }
        KJ_CASE_ONEOF(dir, kj::Rc<Directory>) {
          if (opts.write) {
            // Similar to Node.js, we do not allow opening fd's for
            // directories for writing.
            return FsError::NOT_PERMITTED_ON_DIRECTORY;
          }
          KJ_DASSERT(openedFiles.find(nextFd) == kj::none);
          KJ_DEFER(observer->onOpen(openedFiles.size(), nextFd));
          auto fd = nextFd++;
          auto opened = kj::rc<OpenedFile>(fd, opts.read, opts.write, opts.append, kj::mv(dir));
          openedFiles.insert(fd, opened.addRef());
          return kj::mv(opened);
        }
        KJ_CASE_ONEOF(link, kj::Rc<SymbolicLink>) {
          // Symlinks are never directly writable so the write flag
          // makes no sense.
          if (opts.write) {
            return FsError::NOT_PERMITTED;
          }
          KJ_DASSERT(openedFiles.find(nextFd) == kj::none);
          KJ_DEFER(observer->onOpen(openedFiles.size(), nextFd));
          auto fd = nextFd++;
          auto opened = kj::rc<OpenedFile>(fd, opts.read, opts.write, opts.append, kj::mv(link));
          openedFiles.insert(fd, opened.addRef());
          return kj::mv(opened);
        }
        KJ_CASE_ONEOF(err, FsError) {
          // If we got an error, we just return it.
          return err;
        }
      }
      KJ_UNREACHABLE;
    }

    if (!opts.create) return FsError::NOT_FOUND;

    // The file does not exist, and apparently was not created. Likely the
    // directory is not writable or does not exist.
    return FsError::FAILED;
  }

  void closeFd(jsg::Lock& js, int fd) const override {
    // We do not allow closing the stdio file descriptors.
    static constexpr int kMaxFd = static_cast<int>(Stdio::ERR);
    if (fd <= kMaxFd) return;
    closeFdWithoutExplicitLock(fd);
  }

  kj::Maybe<kj::Rc<OpenedFile>> tryGetFd(jsg::Lock& js, int fd) const override {
    static constexpr int kMaxFd = static_cast<int>(Stdio::ERR);
    if (fd <= kMaxFd) {
      return getStdio(js, static_cast<Stdio>(fd));
    }
    KJ_IF_SOME(opened, openedFiles.find(fd)) {
      return opened.addRef();
    }
    return kj::none;
  }

  kj::Own<void> wrapFd(jsg::Lock& js, int fd) const override {
    return kj::heap<FdHandle>(weakThis.addRef(), fd);
  }

  // While held, holds a lock on the given locator url. While locked,
  // certain operations on the identified node are not allowed.
  struct Lock {
    // Because we can't guarantee that the the lock will certainly be destroyed
    // before the VFS, we hold a weak reference to the VFS. If the VFS is destroyed
    // first, the lock essentially becomes a no-op.
    kj::Rc<WeakRef<VirtualFileSystemImpl>> vfs;
    const jsg::Url& url;

    void lock(const jsg::Url& locator) const {
      vfs->runIfAlive([&locator](auto& vfs) {
        KJ_IF_SOME(locked, vfs.locks.find(locator)) {
          locked++;
        } else {
          vfs.locks.insert(locator.clone(), 1);
        }
      });
    }

    void unlock(const jsg::Url& locator) const {
      vfs->runIfAlive([&locator](auto& vfs) {
        KJ_IF_SOME(locked, vfs.locks.find(locator)) {
          if (locked == 1) {
            vfs.locks.erase(locator);
          } else {
            KJ_ASSERT(locked > 0);
            --locked;
          }
        }
      });
    }

    Lock(kj::Rc<WeakRef<VirtualFileSystemImpl>> vfs, const jsg::Url& url)
        : vfs(kj::mv(vfs)),
          url(url) {
      lock(url);

      // This is fun... per the webfs spec, we need to prevent directories from
      // being removed if any locks are held on any files descendent from it,
      // so when we grab a lock, we also need to lock the parent path.
      auto maybeParent = url.getParent();
      while (maybeParent != kj::none) {
        auto& parent = KJ_ASSERT_NONNULL(maybeParent);
        lock(parent);
        maybeParent = parent.getParent();
      }
    }
    ~Lock() noexcept(false) {
      unlock(url);
      auto maybeParent = url.getParent();
      for (;;) {
        KJ_IF_SOME(parent, maybeParent) {
          unlock(parent);
          maybeParent = parent.getParent();
        } else {
          break;
        }
      }
    }
  };

  kj::Own<void> lock(jsg::Lock& js, const jsg::Url& locator) const override {
    return kj::heap<Lock>(weakThis.addRef(), locator);
  }
  bool isLocked(jsg::Lock& js, const jsg::Url& locator) const override {
    KJ_IF_SOME(locked, locks.find(locator)) {
      return locked > 0;
    }
    return false;
  }

 private:
  // All operations on the VFS are expected to be performed while holding the
  // isolate lock even tho the VFS itself does not depend directly on the
  // lock. This is to ensure that the VFS operations are thread-safe without
  // incurring additional locking overhead.
  kj::Own<FsMap> fsMap;
  mutable kj::Rc<Directory> root;
  kj::Own<VirtualFileSystem::Observer> observer;
  mutable kj::Rc<WeakRef<VirtualFileSystemImpl>> weakThis;
  friend class FdHandle;

  // The next file descriptor to be used for the next file opened.
  mutable int nextFd = static_cast<int>(Stdio::ERR) + 1;

  mutable kj::HashMap<int, kj::Rc<OpenedFile>> openedFiles;
  mutable kj::HashMap<jsg::Url, size_t> locks;

  void closeFdWithoutExplicitLock(int fd) const {
    openedFiles.erase(fd);
    observer->onClose(openedFiles.size(), nextFd);
  }
};

FdHandle::~FdHandle() noexcept(false) {
  weakFs->runIfAlive([&](VirtualFileSystemImpl& vfs) { vfs.closeFdWithoutExplicitLock(fd); });
}

}  // namespace

kj::OneOf<FsError, jsg::JsString> File::readAllText(jsg::Lock& js) {
  auto info = stat(js);
  KJ_DASSERT(info.type == FsType::FILE);
  if (info.size == 0) return js.str();

  KJ_STACK_ARRAY(char, data, info.size, 4096, 4096);
  auto size = read(js, 0, data.asBytes());
  if (size != info.size) {
    return FsError::FAILED;
  }
  return js.str(data);
}

kj::OneOf<FsError, jsg::JsRef<jsg::JsUint8Array>> File::readAllBytes(jsg::Lock& js) {
  auto info = stat(js);
  KJ_DASSERT(info.type == FsType::FILE);
  auto u8 = jsg::JsUint8Array::create(js, info.size);
  if (info.size > 0) {
    KJ_ASSERT(read(js, 0, u8.asArrayPtr()) == info.size);
  }
  return u8.addRef(js);
}

void Directory::Builder::add(
    kj::StringPtr name, kj::OneOf<kj::Rc<File>, kj::Rc<Directory>> fileOrDirectory) {
  KJ_REQUIRE(validatePathWithNoSeparators(name));
  KJ_REQUIRE(entries.find(name) == kj::none, "file or directory already exists: \"", name, "\"");
  entries.insert(kj::str(name), kj::mv(fileOrDirectory));
}

void Directory::Builder::add(kj::StringPtr name, kj::Own<Directory::Builder> builder) {
  KJ_REQUIRE(validatePathWithNoSeparators(name));
  KJ_REQUIRE(entries.find(name) == kj::none, "file or directory already exists: \"", name, "\"");
  entries.insert(kj::str(name), kj::mv(builder));
}

void Directory::Builder::addPath(
    kj::PathPtr path, kj::OneOf<kj::Rc<File>, kj::Rc<Directory>> fileOrDirectory) {
  KJ_ASSERT(path.size() > 0);

  if (path.size() == 1) {
    return add(path[0], kj::mv(fileOrDirectory));
  }

  // We have multiple path segments. We need to either find or create the
  // directory at the first segment and then add the rest of the path to
  // it.
  auto& entry = entries.findOrCreate(
      path[0], [&] { return Entry{kj::str(path[0]), kj::heap<Directory::Builder>()}; });

  KJ_SWITCH_ONEOF(entry) {
    KJ_CASE_ONEOF(file, kj::Rc<File>) {
      // The current entry is a file but we are trying to add a directory.
      // This is an error.
      KJ_FAIL_ASSERT("Path already exists and is a file: ", path[0]);
    }
    KJ_CASE_ONEOF(dir, kj::Rc<Directory>) {
      // The current entry is a directory that is already built.
      // This is an error.
      KJ_FAIL_ASSERT("Path already exists and is a directory: ", path[0]);
    }
    KJ_CASE_ONEOF(builder, kj::Own<Directory::Builder>) {
      // The current entry is a directory builder. We need to add the
      // rest of the path to it.
      builder->addPath(path.slice(1, path.size()), kj::mv(fileOrDirectory));
    }
  }
}

kj::Rc<Directory> Directory::Builder::finish() {
  auto map = kj::mv(entries);
  kj::HashMap<kj::String, Directory::Item> ret;

  auto addEntry = [&](kj::String name, kj::OneOf<kj::Rc<File>, kj::Rc<Directory>>&& entry) {
    ret.upsert(
        kj::str(name), kj::mv(entry), [&](auto& current, auto&& node) { return kj::mv(node); });
  };

  for (auto& entry: map) {
    KJ_SWITCH_ONEOF(entry.value) {
      KJ_CASE_ONEOF(file, kj::Rc<File>) {
        addEntry(kj::mv(entry.key), kj::mv(file));
      }
      KJ_CASE_ONEOF(dir, kj::Rc<Directory>) {
        addEntry(kj::mv(entry.key), kj::mv(dir));
      }
      KJ_CASE_ONEOF(builder, kj::Own<Directory::Builder>) {
        addEntry(kj::mv(entry.key), builder->finish());
      }
    }
  }
  return kj::rc<ReadableDirectory>(kj::mv(ret));
}

kj::Rc<Directory> Directory::newWritable(kj::Maybe<kj::Rc<FsBacking>> backing) {
  return kj::rc<WritableDirectory>(kj::mv(backing));
}

kj::Rc<Directory> Directory::newEmptyReadonly() {
  Directory::Builder builder;
  return builder.finish();
}

kj::Rc<Directory> Directory::newWritable(jsg::Lock& js, kj::Maybe<kj::Rc<FsBacking>> backing) {
  auto dir = kj::rc<WritableDirectory>(kj::mv(backing));
  dir->countTowardsIsolateLimit(js);
  return kj::mv(dir);
}

kj::Rc<File> File::newWritable(jsg::Lock& js, kj::Maybe<uint32_t> size) {
  // We will cap the maximum size of the file.
  auto maxSize = Worker::Isolate::from(js).getLimitEnforcer().getBlobSizeLimit();
  auto actualSize = kj::min(size.orDefault(0), maxSize);
  auto data = kj::heapArray<kj::byte>(actualSize);
  if (actualSize > 0) data.asPtr().fill(0);
  auto file = kj::rc<FileImpl>(js, kj::mv(data));
  file->countTowardsIsolateLimit(js);
  return kj::mv(file);
}

kj::Rc<File> File::newReadable(kj::ArrayPtr<const kj::byte> data) {
  return kj::rc<FileImpl>(data);
}

kj::Rc<File> File::newReadable(kj::Array<const kj::byte> data) {
  return kj::rc<FileImpl>(kj::mv(data));
}

kj::Own<VirtualFileSystem> newVirtualFileSystem(
    kj::Own<FsMap> fsMap, kj::Rc<Directory>&& root, kj::Own<VirtualFileSystem::Observer> observer) {
  return kj::heap<VirtualFileSystemImpl>(kj::mv(fsMap), kj::mv(root), kj::mv(observer));
}

kj::Own<VirtualFileSystem> newWorkerFileSystem(kj::Own<FsMap> fsMap,
    kj::Rc<Directory> bundleDirectory,
    kj::Own<VirtualFileSystem::Observer> observer) {
  // Our root directory is a read-only directory
  Directory::Builder builder;
  builder.addPath(fsMap->getBundlePath(), kj::mv(bundleDirectory));
  builder.addPath(fsMap->getTempPath(), getTmpDirectoryImpl());
  builder.addPath(fsMap->getDevPath(), getDevDirectory());
  return newVirtualFileSystem(kj::mv(fsMap), builder.finish(), kj::mv(observer));
}

kj::Rc<Directory> newScopedRootDirectory(
    kj::StringPtr memoryName, kj::ConstFunction<kj::Maybe<kj::Rc<Directory>>()> tryGetDirectory) {
  return kj::rc<ScopedRootDirectory>(memoryName, kj::mv(tryGetDirectory));
}

kj::Rc<Directory> getTmpDirectoryImpl() {
  return newScopedRootDirectory("TmpDirectory"_kj, []() -> kj::Maybe<kj::Rc<Directory>> {
    KJ_IF_SOME(ioContext, IoContext::tryCurrent()) {
      return ioContext.getTmpDirStoreScope().getDirectory();
    }
    if (TmpDirStoreScope::hasCurrent()) {
      return TmpDirStoreScope::current().getDirectory();
    }
    return kj::none;
  });
}

bool TmpDirStoreScope::hasCurrent() {
  return tmpDirStorageScope != nullptr;
}

TmpDirStoreScope& TmpDirStoreScope::current() {
  KJ_ASSERT(hasCurrent(), "no current TmpDirStoreScope");
  return *tmpDirStorageScope;
}

TmpDirStoreScope::TmpDirStoreScope(kj::Maybe<kj::Badge<TmpDirStoreScope>> guard)
    : dir(Directory::newWritable()),
      // we use the /bundle cwd for the isolate vfs
      // and the /tmp cwd for the iocontext vfs
      cwd({"bundle"}) {
  if (guard == kj::none) {
    kj::requireOnStack(this, "must be created on the stack");
    onStack = true;
    KJ_ASSERT(!hasCurrent(), "TmpDirStoreScope already exists on this thread");
    tmpDirStorageScope = this;
  }
}

TmpDirStoreScope::~TmpDirStoreScope() noexcept(false) {
  if (onStack) {
    KJ_DTOR_ASSERT(tmpDirStorageScope == this, "this TmpDirStoreScope not on the stack");
    tmpDirStorageScope = nullptr;
  }
}

kj::Own<TmpDirStoreScope> TmpDirStoreScope::create() {
  // Creating the instance with the badge will ensure that
  // it is not set as current in the stack.
  return kj::heap<TmpDirStoreScope>(kj::Badge<TmpDirStoreScope>());
}

Stat SymbolicLink::stat(jsg::Lock& js) {
  return Stat{
    .type = FsType::SYMLINK,
    .size = 0,
    .lastModified = kj::UNIX_EPOCH,
    .writable = false,
  };
}

jsg::Url SymbolicLink::getTargetUrl() const {
  kj::Vector<kj::String> parts;
  for (auto& part: getTargetPath()) {
    parts.add(kj::encodeUriPath(part));
  }
  return KJ_ASSERT_NONNULL(
      jsg::Url::tryParse(kj::str("/", kj::strArray(parts, "/")), "file:///"_kj));
}

kj::String SymbolicLink::getRawTarget() const {
  KJ_IF_SOME(raw, rawTarget) {
    return kj::str(raw);
  }
  return targetPath.toString(true);
}

kj::Maybe<kj::OneOf<FsError, kj::Rc<File>, kj::Rc<Directory>>> SymbolicLink::resolve(
    jsg::Lock& js) {
  KJ_IF_SOME(ret, root->tryOpen(js, getTargetPath())) {
    KJ_SWITCH_ONEOF(ret) {
      KJ_CASE_ONEOF(file, kj::Rc<File>) {
        return kj::Maybe<kj::OneOf<FsError, kj::Rc<File>, kj::Rc<Directory>>>(kj::mv(file));
      }
      KJ_CASE_ONEOF(dir, kj::Rc<Directory>) {
        return kj::Maybe<kj::OneOf<FsError, kj::Rc<File>, kj::Rc<Directory>>>(kj::mv(dir));
      }
      KJ_CASE_ONEOF(link, kj::Rc<SymbolicLink>) {
        // The resolve(...) method here follows all symbolic links in the path,
        // so when it encounters a symlink as the path is being processed, it
        // will attempt to resolve it into it's target or return kj::none. If
        // you want the symlink itself, then use tryOpen(...) on the directory
        KJ_UNREACHABLE;
      }
      KJ_CASE_ONEOF(err, FsError) {
        return kj::Maybe<kj::OneOf<FsError, kj::Rc<File>, kj::Rc<Directory>>>(err);
      }
    }
    KJ_UNREACHABLE;
  }
  return kj::none;
}

kj::StringPtr SymbolicLink::getUniqueId(jsg::Lock&) const {
  KJ_IF_SOME(id, maybeUniqueId) {
    return id;
  }
  // Generating a UUID requires randomness, which requires an IoContext.
  auto& ioContext = JSG_REQUIRE_NONNULL(
      IoContext::tryCurrent(), Error, "Cannot generate a unique ID outside of a request");
  maybeUniqueId = workerd::randomUUID(ioContext.getEntropySource());
  return KJ_ASSERT_NONNULL(maybeUniqueId);
}

void SymbolicLink::countTowardsIsolateLimit(jsg::Lock& js) const {
  if (maybeMemoryAdjustment == kj::none) {
    maybeMemoryAdjustment = js.getExternalMemoryAdjustment(sizeof(SymbolicLink));
  }
}

kj::Rc<Directory> getLazyDirectoryImpl(kj::Function<kj::Rc<Directory>()> func) {
  return kj::rc<LazyDirectory>(kj::mv(func));
}

kj::Maybe<kj::String> decodeFileName(kj::ArrayPtr<const char> name) {
  kj::String str;
  if (name.findFirst('%') == kj::none) {
    str = kj::str(name);
  } else {
    auto decoded = jsg::Url::percentDecode(name.asBytes());
    for (auto c: decoded) {
      if (c == '/' || c == '\0') return kj::none;
    }
    str = kj::str(decoded.asChars());
  }
  if (str == "."_kj || str == ".."_kj) return kj::none;
  return kj::mv(str);
}

kj::Maybe<kj::Path> fileUrlToPath(const jsg::Url& url) {
  auto pathname = url.getPathname();
  kj::Vector<kj::String> parts(pathname.size() / 2);
  size_t start = 0;
  for (size_t i = 0; i <= pathname.size(); i++) {
    if (i == pathname.size() || pathname[i] == '/') {
      if (i > start) {
        parts.add(KJ_UNWRAP_OR_RETURN(decodeFileName(pathname.slice(start, i)), kj::none));
      }
      start = i + 1;
    }
  }
  return kj::Path(parts.releaseAsArray());
}

kj::String fileUrlToPathString(const jsg::Url& url) {
  return kj::str(jsg::Url::percentDecode(url.getPathname().asBytes()).asChars());
}

kj::String encodeFileName(kj::StringPtr name) {
  // The "./" prefix keeps a name like "a:b" from parsing as a URL with a scheme.
  return kj::str("./", kj::encodeUriPath(name));
}

const VirtualFileSystem& VirtualFileSystem::current(jsg::Lock& js) {
  // The VFS is stored in an embedder data slot in the v8::Context associated with
  // the current jsg::Lock. The actual instance is kept alive using a kj::Own held
  // by the Worker::Script.
  return KJ_ASSERT_NONNULL(jsg::getAlignedPointerFromEmbedderData<VirtualFileSystem>(
      js.v8Context(), jsg::ContextPointerSlot::VIRTUAL_FILE_SYSTEM));
}

kj::Maybe<FsNodeWithError> VirtualFileSystem::resolve(
    jsg::Lock& js, const jsg::Url& url, ResolveOptions options) const {
  if (url.getProtocol() != "file:"_kj) {
    // We only accept file URLs.
    return kj::none;
  }
  KJ_IF_SOME(path, fileUrlToPath(url)) {
    return getRoot(js)->tryOpen(js, path,
        Directory::OpenOptions{
          .followLinks = options.followLinks,
        });
  }
  return FsNodeWithError(FsError::INVALID_PATH);
}

kj::Maybe<kj::OneOf<FsError, kj::Path>> VirtualFileSystem::realpath(
    jsg::Lock& js, const jsg::Url& url) const {
  using Result = kj::OneOf<FsError, kj::Path>;
  if (url.getProtocol() != "file:"_kj) {
    // We only accept file URLs.
    return kj::none;
  }
  kj::Path remaining = KJ_UNWRAP_OR(fileUrlToPath(url), return Result(FsError::INVALID_PATH));

  // Walk the path one component at a time, so remaining.slice(0, index) is the canonical
  // path of `dir`. A link restarts the walk from the root with the link's target (stored
  // absolute) followed by the rest of the path. Counting the links followed, rather than
  // remembering which ones were seen, lets a path pass through the same link twice.
  auto root = getRoot(js);
  kj::Rc<Directory> dir = root.addRef();
  size_t index = 0;
  size_t linksFollowed = 0;
  while (index < remaining.size()) {
    auto node = KJ_UNWRAP_OR_RETURN(
        dir->tryOpen(js, remaining.slice(index, index + 1), {.followLinks = false}), kj::none);
    KJ_SWITCH_ONEOF(node) {
      KJ_CASE_ONEOF(err, FsError) {
        return Result(err);
      }
      KJ_CASE_ONEOF(file, kj::Rc<File>) {
        // A file in the middle of the path doesn't resolve, as tryOpen() treats it.
        if (index + 1 < remaining.size()) return kj::none;
        index++;
      }
      KJ_CASE_ONEOF(child, kj::Rc<Directory>) {
        dir = kj::mv(child);
        index++;
      }
      KJ_CASE_ONEOF(link, kj::Rc<SymbolicLink>) {
        if (++linksFollowed > kMaxSymlinkDepth) {
          return Result(FsError::SYMLINK_DEPTH_EXCEEDED);
        }
        remaining = link->getTargetPath().append(remaining.slice(index + 1, remaining.size()));
        index = 0;
        dir = root.addRef();
      }
    }
  }
  return Result(kj::mv(remaining));
}

kj::Maybe<kj::OneOf<FsError, Stat>> VirtualFileSystem::resolveStat(
    jsg::Lock& js, const jsg::Url& url) const {
  if (url.getProtocol() != "file:"_kj) {
    // We only accept file URLs.
    return kj::none;
  }
  KJ_IF_SOME(path, fileUrlToPath(url)) {
    return getRoot(js)->stat(js, path);
  }
  return kj::OneOf<FsError, Stat>(FsError::INVALID_PATH);
}

kj::Rc<SymbolicLink> VirtualFileSystem::newSymbolicLink(
    jsg::Lock& js, const jsg::Url& url, kj::Maybe<kj::String> rawTarget) const {
  KJ_REQUIRE(url.getProtocol() == "file:"_kj);
  auto path = KJ_REQUIRE_NONNULL(fileUrlToPath(url), "invalid symbolic link target");
  return kj::rc<SymbolicLink>(getRoot(js), kj::mv(path), kj::mv(rawTarget));
}

SymbolicLinkRecursionGuardScope::SymbolicLinkRecursionGuardScope() {
  if (symbolicLinkGuard == nullptr) {
    symbolicLinkGuard = this;
  }
}
SymbolicLinkRecursionGuardScope::~SymbolicLinkRecursionGuardScope() noexcept(false) {
  if (symbolicLinkGuard == this) {
    symbolicLinkGuard = nullptr;
  }
}

kj::Maybe<FsError> SymbolicLinkRecursionGuardScope::checkSeen(SymbolicLink* link) {
  if (symbolicLinkGuard == nullptr) {
    return kj::none;
  }
  auto& guard = *symbolicLinkGuard;
  if (guard.linksSeen.find(link) != kj::none) {
    return FsError::SYMLINK_DEPTH_EXCEEDED;
  }
  guard.linksSeen.insert(link);
  if (guard.linksSeen.size() > kMaxSymlinkDepth) {
    return FsError::SYMLINK_DEPTH_EXCEEDED;
  }
  return kj::none;
}

namespace {
// Implementations of special "device" files equivalent to special devices typically
// found on posix systems.

// /dev/null is a special file that discards all data written to it and returns
// EOF on reads.
class DevNullFile final: public File {
 public:
  DevNullFile() = default;

  Stat stat(jsg::Lock& js) override {
    return Stat{
      .type = FsType::FILE,
      .size = 0,
      .lastModified = kj::UNIX_EPOCH,
      .writable = true,
      .device = true,
    };
  }

  kj::OneOf<FsError, kj::Rc<File>> clone(jsg::Lock&) override {
    kj::Rc<File> ref = addRefToThis();
    return kj::mv(ref);
  }

  kj::Maybe<FsError> replace(jsg::Lock& js, kj::Rc<File> file) override {
    return kj::none;
  }

  kj::Maybe<FsError> setLastModified(jsg::Lock& js, kj::Date date = kj::UNIX_EPOCH) override {
    return kj::none;
  }

  kj::Maybe<FsError> fill(jsg::Lock& js, kj::byte value, kj::Maybe<uint32_t> offset) override {
    return kj::none;
  }

  kj::Maybe<FsError> resize(jsg::Lock& js, uint32_t size) override {
    return kj::none;
  }

  kj::StringPtr jsgGetMemoryName() const override {
    return "/dev/null"_kj;
  }

  size_t jsgGetMemorySelfSize() const override {
    return sizeof(DevNullFile);
  }

  void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const override {
    // No-op.
  }

  uint32_t read(jsg::Lock& js, uint32_t offset, kj::ArrayPtr<kj::byte> buffer) const override {
    return 0;
  }

  kj::OneOf<FsError, uint32_t> write(
      jsg::Lock& js, uint32_t offset, kj::ArrayPtr<const kj::byte> buffer) override {
    return static_cast<uint32_t>(buffer.size());
  }

  kj::StringPtr getUniqueId(jsg::Lock&) const override {
    KJ_IF_SOME(id, maybeUniqueId) {
      return id;
    }
    // Generating a UUID requires randomness, which requires an IoContext.
    auto& ioContext = JSG_REQUIRE_NONNULL(
        IoContext::tryCurrent(), Error, "Cannot generate a unique ID outside of a request");
    maybeUniqueId = workerd::randomUUID(ioContext.getEntropySource());
    return KJ_ASSERT_NONNULL(maybeUniqueId);
  }

 private:
  mutable kj::Maybe<kj::String> maybeUniqueId;
};

// /dev/zero is a special file that returns zeroes when read from and
// ignores writes.
class DevZeroFile final: public File {
 public:
  DevZeroFile() = default;

  Stat stat(jsg::Lock& js) override {
    return Stat{
      .type = FsType::FILE,
      .size = 0,
      .lastModified = kj::UNIX_EPOCH,
      .writable = true,
      .device = true,
    };
  }

  kj::OneOf<FsError, kj::Rc<File>> clone(jsg::Lock&) override {
    kj::Rc<File> ref = addRefToThis();
    return kj::mv(ref);
  }

  kj::Maybe<FsError> replace(jsg::Lock& js, kj::Rc<File> file) override {
    return kj::none;
  }

  kj::Maybe<FsError> setLastModified(jsg::Lock& js, kj::Date date = kj::UNIX_EPOCH) override {
    return kj::none;
  }

  kj::Maybe<FsError> fill(jsg::Lock& js, kj::byte value, kj::Maybe<uint32_t> offset) override {
    return kj::none;
  }

  kj::Maybe<FsError> resize(jsg::Lock& js, uint32_t size) override {
    return kj::none;
  }

  kj::StringPtr jsgGetMemoryName() const override {
    return "/dev/zero"_kj;
  }

  size_t jsgGetMemorySelfSize() const override {
    return sizeof(DevZeroFile);
  }

  void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const override {
    // No-op.
  }

  uint32_t read(jsg::Lock& js, uint32_t offset, kj::ArrayPtr<kj::byte> buffer) const override {
    buffer.fill(0);
    return buffer.size();
  }

  kj::OneOf<FsError, uint32_t> write(
      jsg::Lock& js, uint32_t offset, kj::ArrayPtr<const kj::byte> buffer) override {
    return static_cast<uint32_t>(buffer.size());
  }

  kj::StringPtr getUniqueId(jsg::Lock&) const override {
    KJ_IF_SOME(id, maybeUniqueId) {
      return id;
    }
    // Generating a UUID requires randomness, which requires an IoContext.
    auto& ioContext = JSG_REQUIRE_NONNULL(
        IoContext::tryCurrent(), Error, "Cannot generate a unique ID outside of a request");
    maybeUniqueId = workerd::randomUUID(ioContext.getEntropySource());
    return KJ_ASSERT_NONNULL(maybeUniqueId);
  }

 private:
  mutable kj::Maybe<kj::String> maybeUniqueId;
};

// /dev/full is a special file that returns zeroes when read from and
// returns an error when written to.
class DevFullFile final: public File {
 public:
  DevFullFile() = default;

  Stat stat(jsg::Lock& js) override {
    return Stat{
      .type = FsType::FILE,
      .size = 0,
      .lastModified = kj::UNIX_EPOCH,
      .writable = true,
      .device = true,
    };
  }

  kj::OneOf<FsError, kj::Rc<File>> clone(jsg::Lock&) override {
    kj::Rc<File> ref = addRefToThis();
    return kj::mv(ref);
  }

  kj::Maybe<FsError> replace(jsg::Lock& js, kj::Rc<File> file) override {
    return FsError::NOT_PERMITTED;
  }

  kj::Maybe<FsError> setLastModified(jsg::Lock& js, kj::Date date = kj::UNIX_EPOCH) override {
    return kj::none;
  }

  kj::Maybe<FsError> fill(jsg::Lock& js, kj::byte value, kj::Maybe<uint32_t> offset) override {
    return FsError::NOT_PERMITTED;
  }

  kj::Maybe<FsError> resize(jsg::Lock& js, uint32_t size) override {
    return FsError::NOT_PERMITTED;
  }

  kj::StringPtr jsgGetMemoryName() const override {
    return "/dev/full"_kj;
  }

  size_t jsgGetMemorySelfSize() const override {
    return sizeof(DevFullFile);
  }

  void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const override {
    // No-op.
  }

  uint32_t read(jsg::Lock& js, uint32_t offset, kj::ArrayPtr<kj::byte> buffer) const override {
    buffer.fill(0);
    return buffer.size();
  }

  kj::OneOf<FsError, uint32_t> write(
      jsg::Lock& js, uint32_t offset, kj::ArrayPtr<const kj::byte> buffer) override {
    return FsError::NOT_PERMITTED;
  }

  kj::StringPtr getUniqueId(jsg::Lock&) const override {
    KJ_IF_SOME(id, maybeUniqueId) {
      return id;
    }
    // Generating a UUID requires randomness, which requires an IoContext.
    auto& ioContext = JSG_REQUIRE_NONNULL(
        IoContext::tryCurrent(), Error, "Cannot generate a unique ID outside of a request");
    maybeUniqueId = workerd::randomUUID(ioContext.getEntropySource());
    return KJ_ASSERT_NONNULL(maybeUniqueId);
  }

 private:
  mutable kj::Maybe<kj::String> maybeUniqueId;
};

class DevRandomFile final: public File {
 public:
  DevRandomFile() = default;

  Stat stat(jsg::Lock& js) override {
    return Stat{
      .type = FsType::FILE,
      .size = 0,
      .lastModified = kj::UNIX_EPOCH,
      .writable = true,
      .device = true,
    };
  }

  kj::OneOf<FsError, kj::Rc<File>> clone(jsg::Lock&) override {
    kj::Rc<File> ref = addRefToThis();
    return kj::mv(ref);
  }

  kj::Maybe<FsError> replace(jsg::Lock& js, kj::Rc<File> file) override {
    return FsError::NOT_PERMITTED;
  }

  kj::Maybe<FsError> setLastModified(jsg::Lock& js, kj::Date date = kj::UNIX_EPOCH) override {
    return FsError::NOT_PERMITTED;
  }

  kj::Maybe<FsError> fill(jsg::Lock& js, kj::byte value, kj::Maybe<uint32_t> offset) override {
    return FsError::NOT_PERMITTED;
  }

  kj::Maybe<FsError> resize(jsg::Lock& js, uint32_t size) override {
    return FsError::NOT_PERMITTED;
  }

  kj::StringPtr jsgGetMemoryName() const override {
    return "/dev/random"_kj;
  }

  size_t jsgGetMemorySelfSize() const override {
    return sizeof(DevRandomFile);
  }

  void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const override {
    // No-op.
  }

  kj::OneOf<FsError, uint32_t> write(
      jsg::Lock& js, uint32_t offset, kj::ArrayPtr<const kj::byte> buffer) override {
    return FsError::NOT_PERMITTED;
  }

  uint32_t read(jsg::Lock& js, uint32_t offset, kj::ArrayPtr<kj::byte> buffer) const override {
    // We can only generate random bytes when we have an active IoContext.
    // If there is no IoContext, this will return 0 bytes.
    KJ_IF_SOME(ioContext, IoContext::tryCurrent()) {
      if (isPredictableModeForTest()) {
        buffer.fill(9);
      } else {
        ioContext.getEntropySource().generate(buffer);
      }
      return buffer.size();
    }
    return 0;
  }

  kj::StringPtr getUniqueId(jsg::Lock&) const override {
    KJ_IF_SOME(id, maybeUniqueId) {
      return id;
    }
    // Generating a UUID requires randomness, which requires an IoContext.
    auto& ioContext = JSG_REQUIRE_NONNULL(
        IoContext::tryCurrent(), Error, "Cannot generate a unique ID outside of a request");
    maybeUniqueId = workerd::randomUUID(ioContext.getEntropySource());
    return KJ_ASSERT_NONNULL(maybeUniqueId);
  }

 private:
  mutable kj::Maybe<kj::String> maybeUniqueId;
};

// An StdioFile is a special file implementation used to represent stdin,
// stdout, and stderr. node:fs sends writes to them to internal_fs_stdio.ts,
// which line-buffers and logs them, so writes here are discarded. Reads
// always return EOF (0-byte reads).
class StdioFile final: public File {
 public:
  Stat stat(jsg::Lock& js) override {
    return Stat{
      .type = FsType::FILE,
      .size = 0,
      .lastModified = kj::UNIX_EPOCH,
      .writable = true,
      .device = false,
    };
  }

  kj::OneOf<FsError, kj::Rc<File>> clone(jsg::Lock&) override {
    kj::Rc<File> ref = addRefToThis();
    return kj::mv(ref);
  }

  kj::Maybe<FsError> replace(jsg::Lock& js, kj::Rc<File> file) override {
    return FsError::NOT_PERMITTED;
  }

  kj::Maybe<FsError> setLastModified(jsg::Lock& js, kj::Date date = kj::UNIX_EPOCH) override {
    return FsError::NOT_PERMITTED;
  }

  kj::Maybe<FsError> fill(jsg::Lock& js, kj::byte value, kj::Maybe<uint32_t> offset) override {
    return FsError::NOT_PERMITTED;
  }

  kj::Maybe<FsError> resize(jsg::Lock& js, uint32_t size) override {
    return FsError::NOT_PERMITTED;
  }

  kj::StringPtr jsgGetMemoryName() const override {
    return "stdio"_kj;
  }

  size_t jsgGetMemorySelfSize() const override {
    return sizeof(StdioFile);
  }

  void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const override {}

  kj::OneOf<FsError, uint32_t> write(
      jsg::Lock&, uint32_t, kj::ArrayPtr<const kj::byte> buffer) override {
    return static_cast<uint32_t>(buffer.size());
  }

  uint32_t read(jsg::Lock&, uint32_t, kj::ArrayPtr<kj::byte>) const override {
    return 0;  // EOF
  }

  kj::StringPtr getUniqueId(jsg::Lock&) const override {
    KJ_IF_SOME(id, maybeUniqueId) {
      return id;
    }
    // Generating a UUID requires randomness, which requires an IoContext.
    auto& ioContext = JSG_REQUIRE_NONNULL(
        IoContext::tryCurrent(), Error, "Cannot generate a unique ID outside of a request");
    maybeUniqueId = workerd::randomUUID(ioContext.getEntropySource());
    return KJ_ASSERT_NONNULL(maybeUniqueId);
  }

 private:
  mutable kj::Maybe<kj::String> maybeUniqueId;
};

}  // namespace

kj::Rc<File> getDevNull() {
  return kj::rc<DevNullFile>();
}

kj::Rc<File> getDevZero() {
  return kj::rc<DevZeroFile>();
}

kj::Rc<File> getDevFull() {
  return kj::rc<DevFullFile>();
}

kj::Rc<File> getDevRandom() {
  return kj::rc<DevRandomFile>();
}

kj::Rc<Directory> getDevDirectory() {
  Directory::Builder builder;
  builder.add("null", getDevNull());
  builder.add("zero", getDevZero());
  builder.add("full", getDevFull());
  builder.add("random", getDevRandom());
  return builder.finish();
}

kj::Rc<VirtualFileSystem::OpenedFile> VirtualFileSystemImpl::getStdio(
    jsg::Lock& js, Stdio stdio) const {
  int n = static_cast<int>(stdio);
  KJ_IF_SOME(existing, openedFiles.find(n)) {
    return existing.addRef();
  }
  auto stdioFile = kj::rc<StdioFile>();
  kj::Rc<workerd::File> file = kj::mv(stdioFile);
  auto opened = kj::rc<VirtualFileSystem::OpenedFile>(n, true, true, true, kj::mv(file));
  openedFiles.insert(n, opened.addRef());
  return kj::mv(opened);
}

}  // namespace workerd
