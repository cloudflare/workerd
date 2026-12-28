// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "worker-factory-impl.h"

#include <workerd/api/actor-state.h>
#include <workerd/io/actor-cache.h>
#include <workerd/io/actor-sqlite.h>
#include <workerd/io/io-context.h>
#include <workerd/server/actor-id-impl.h>
#include <workerd/server/workerd-api.h>
#include <workerd/util/wal-reporting-directory.h>

#include <algorithm>

namespace workerd::server {

// =======================================================================================
// ActorStorage

namespace {

// Reports a clustered namespace's WAL writes to the cluster, which cuts commits from them. Its
// databases are named `*.sqlite`, so their WALs `*.sqlite-wal`.
class ClusterWalObserver final: public WalObserver {
 public:
  explicit ClusterWalObserver(const ActorNamespaceHandle& actors): actors(actors) {}

  void walWrite(
      kj::StringPtr path, uint64_t offset, kj::ArrayPtr<const kj::byte> data) const override {
    if (!path.endsWith(".sqlite-wal")) return;
    actors.wal_write(toRust(path), offset, ::rust::Slice<const uint8_t>(data.begin(), data.size()));
  }

 private:
  const ActorNamespaceHandle& actors;
};

// The directory a clustered namespace's SQLite opens its files through. Opening fails once this
// instance's cluster lease has lapsed. `inner` reports WAL writes (`newWalReportingDirectory()`).
// It has no fd, so SQLite uses the KJ VFS, on every platform.
class ClusterDirectory final: public kj::Directory {
 public:
  ClusterDirectory(kj::Own<const kj::Directory> inner, const ActorNamespaceHandle& actors)
      : inner(kj::mv(inner)),
        actors(actors) {}

  Metadata stat() const override {
    return inner->stat();
  }
  void sync() const override {
    inner->sync();
  }
  void datasync() const override {
    inner->datasync();
  }
  kj::Own<const FsNode> cloneFsNode() const override {
    return kj::heap<ClusterDirectory>(inner->clone(), actors);
  }
  kj::Array<kj::String> listNames() const override {
    return inner->listNames();
  }
  kj::Array<Entry> listEntries() const override {
    return inner->listEntries();
  }
  bool exists(kj::PathPtr path) const override {
    return inner->exists(path);
  }
  kj::Maybe<Metadata> tryLstat(kj::PathPtr path) const override {
    return inner->tryLstat(path);
  }
  kj::Maybe<kj::Own<const kj::ReadableFile>> tryOpenFile(kj::PathPtr path) const override {
    actors.check_open();
    return inner->tryOpenFile(path);
  }
  kj::Maybe<kj::Own<const kj::ReadableDirectory>> tryOpenSubdir(kj::PathPtr path) const override {
    return inner->tryOpenSubdir(path);
  }
  kj::Maybe<kj::String> tryReadlink(kj::PathPtr path) const override {
    return inner->tryReadlink(path);
  }
  kj::Maybe<kj::Own<const kj::File>> tryOpenFile(
      kj::PathPtr path, kj::WriteMode mode) const override {
    actors.check_open();
    return inner->tryOpenFile(path, mode);
  }
  kj::Own<Replacer<kj::File>> replaceFile(kj::PathPtr path, kj::WriteMode mode) const override {
    return inner->replaceFile(path, mode);
  }
  kj::Own<const kj::File> createTemporary() const override {
    actors.check_open();
    return inner->createTemporary();
  }
  kj::Maybe<kj::Own<kj::AppendableFile>> tryAppendFile(
      kj::PathPtr path, kj::WriteMode mode) const override {
    return inner->tryAppendFile(path, mode);
  }
  kj::Maybe<kj::Own<const kj::Directory>> tryOpenSubdir(
      kj::PathPtr path, kj::WriteMode mode) const override {
    return inner->tryOpenSubdir(path, mode);
  }
  kj::Own<Replacer<kj::Directory>> replaceSubdir(
      kj::PathPtr path, kj::WriteMode mode) const override {
    return inner->replaceSubdir(path, mode);
  }
  bool trySymlink(kj::PathPtr linkpath, kj::StringPtr content, kj::WriteMode mode) const override {
    return inner->trySymlink(linkpath, content, mode);
  }
  bool tryTransfer(kj::PathPtr toPath,
      kj::WriteMode toMode,
      const kj::Directory& fromDirectory,
      kj::PathPtr fromPath,
      kj::TransferMode mode) const override {
    return inner->tryTransfer(toPath, toMode, fromDirectory, fromPath, mode);
  }
  bool tryRemove(kj::PathPtr path) const override {
    return inner->tryRemove(path);
  }

 private:
  kj::Own<const kj::Directory> inner;
  const ActorNamespaceHandle& actors;
};

kj::Own<const kj::Directory> newClusterDirectory(
    kj::Own<const kj::Directory> inner, const ActorNamespaceHandle& actors) {
  return kj::heap<ClusterDirectory>(
      newWalReportingDirectory(kj::mv(inner), kj::arc<ClusterWalObserver>(actors)), actors);
}

// Removes the node at `path` in `dir` unless it is a directory. A directory at the name of one of
// an object's files is not the object's: a config may put another namespace's directory in this
// one, under any name, and `tryRemove` would remove it with everything in it. Anything else at the
// name goes, a symlink too: `tryRemove` unlinks it and leaves its target alone, and one left
// behind would give the next database of the name the target's data.
void removeUnlessDirectory(const kj::Directory& dir, kj::PathPtr path) {
  KJ_IF_SOME(metadata, dir.tryLstat(path)) {
    if (metadata.type != kj::FsNode::Type::DIRECTORY) dir.tryRemove(path);
  }
}

}  // namespace

ActorStorage::Impl::Impl(const WorkerFactory& factory,
    kj::Maybe<kj::Own<const kj::Directory>> directoryParam,
    kj::String uniqueKey,
    ::rust::Box<ActorNamespaceHandle> actorsParam)
    : actors(kj::mv(actorsParam)),
      directory(kj::mv(directoryParam)),
      vfsDirectory(directory.map([](kj::Own<const kj::Directory>& d) { return d->clone(); })
                       .orDefault([&]() {
                         return kj::newInMemoryDirectory(kj::systemPreciseCalendarClock());
                       })),
      sqliteDirectory(actors->replicated() ? newClusterDirectory(vfsDirectory->clone(), *actors)
                                           : vfsDirectory->clone()),
      vfs(*sqliteDirectory,
          [&]() {
            SqliteDatabase::VfsOptions options{.sync = factory.getImpl().options->syncStorage};
            if (actors->replicated()) {
              // A cluster's databases need no syncs: an object's commits are durable once the
              // bucket holds them, and local SQLite files are an ephemeral cache reused only
              // within the process that wrote them (same-epoch dormant resumes). On any epoch
              // advance or after an actor breaks/fails to open, local files are discarded and
              // restored from the bucket, so un-fsynced local files never feed into a bucket
              // snapshot. The namespace's directory is cleared before this opens it
              // (`clear_directory`, actor.rs), the alarm scheduler's database and facet indexes
              // included.
              options.sync = false;
              // Cluster capture checks the frame header for a commit when the page arrives.
              options.deviceCharacteristics |= SqliteDatabase::VfsOptions::WAL_HEADER_FIRST;
            }
            return options;
          }()),
      uniqueKey(kj::mv(uniqueKey)) {}

SyncFacetIndex ActorStorage::Impl::syncFacetIndex() const {
  return SyncFacetIndex(!actors->replicated());
}

kj::Maybe<kj::Own<FacetTreeIndex>> ActorStorage::Impl::getFacetTreeIndexIfNotEmpty(
    const kj::Directory& dir, kj::StringPtr rootKey) {
  return dir.tryOpenFile(kj::Path({kj::str(rootKey, ".facets")}), kj::WriteMode::MODIFY)
      .map([sync = syncFacetIndex()](kj::Own<const kj::File>&& file) {
    return kj::heap<FacetTreeIndex>(kj::mv(file), sync);
  });
}

kj::Path ActorStorage::Impl::getSqlitePath(
    kj::StringPtr rootKey, uint facetId, kj::StringPtr suffix) {
  if (facetId == 0) {
    return kj::Path({kj::str(rootKey, ".sqlite", suffix)});
  }
  return kj::Path({kj::str(rootKey, '.', facetId, ".sqlite", suffix)});
}

void ActorStorage::Impl::deleteFacet(
    const kj::Directory& dir, kj::StringPtr rootKey, FacetTreeIndex& index, uint facetId) {
  index.forEachChild(
      facetId, [&](uint childId, kj::StringPtr) { deleteFacet(dir, rootKey, index, childId); });
  // The database may not exist at all if the facet never ran. Its WAL goes first: one left
  // behind would be replayed into the next database of the name.
  removeUnlessDirectory(dir, getSqlitePath(rootKey, facetId, "-wal"));
  removeUnlessDirectory(dir, getSqlitePath(rootKey, facetId, "-shm"));
  removeUnlessDirectory(dir, getSqlitePath(rootKey, facetId));
}

void ActorStorage::Impl::deleteDescendantStorage(
    const kj::Directory& dir, kj::StringPtr rootKey, uint parentId) {
  KJ_IF_SOME(index, getFacetTreeIndexIfNotEmpty(dir, rootKey)) {
    index->forEachChild(
        parentId, [&](uint childId, kj::StringPtr) { deleteFacet(dir, rootKey, *index, childId); });
  } else {
    // No index, so no facets other than the root.
    KJ_ASSERT(parentId == 0);
  }
}

void ActorStorage::Impl::cloneFacet(const kj::Directory& dir,
    kj::StringPtr rootKey,
    FacetTreeIndex& index,
    uint srcId,
    uint dstId) {
  // Snapshot the children first: allocating the destination's ids mutates the index.
  struct Child {
    uint id;
    kj::String name;
  };
  kj::Vector<Child> children;
  index.forEachChild(srcId, [&](uint childId, kj::StringPtr childName) {
    children.add(Child{childId, kj::str(childName)});
  });
  for (auto& child: children) {
    cloneFacet(dir, rootKey, index, child.id, index.getId(dstId, child.name));
  }

  // A source without a database has no data, which is what the destination already has. The WAL
  // holds commits not yet checkpointed, so it is copied with the database.
  for (const auto& suffix: {""_kj, "-wal"_kj}) {
    auto src = getSqlitePath(rootKey, srcId, suffix);
    if (!dir.exists(src)) return;
    dir.transfer(
        getSqlitePath(rootKey, dstId, suffix), kj::WriteMode::CREATE, src, kj::TransferMode::COPY);
  }
  // A cluster captures a database's commits from its WAL's start, so the copy's WAL is folded
  // into it, out of the cluster's sight. This copy and the checkpoint stay on the event loop:
  // cloning a facet is synchronous for the actor that asks. The checkpoint needs no sync, for the
  // reasons the namespace's VFS needs none.
  if (actors->replicated()) {
    SqliteDatabase::Vfs vfs(dir, {.sync = false});
    SqliteDatabase(vfs, getSqlitePath(rootKey, dstId), kj::WriteMode::MODIFY)
        .run("PRAGMA wal_checkpoint(TRUNCATE);");
    dir.tryRemove(getSqlitePath(rootKey, dstId, "-wal"));
  }
}

ActorStorage::ActorStorage(kj::Own<Impl> impl): impl(kj::mv(impl)) {}
ActorStorage::~ActorStorage() noexcept(false) = default;
ActorStorage::Impl& ActorStorage::getImpl() const {
  return *impl;
}

kj::Own<ActorStorage> factory_new_actor_storage(const WorkerFactory& factory,
    ::rust::Str path,
    ::rust::Str uniqueKey,
    ::rust::Box<ActorNamespaceHandle> actors) {
  kj::Maybe<kj::Own<const kj::Directory>> directory;
  if (!path.empty()) {
    auto& fs = factory.getImpl().fs;
    auto base = fs.getRoot().openSubdir(fs.getCurrentPath().evalNative(kj::str(path)),
        kj::WriteMode::CREATE | kj::WriteMode::MODIFY);
    directory = base->openSubdir(
        kj::Path({kj::str(uniqueKey)}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);
  }
  return kj::heap<ActorStorage>(kj::refcounted<ActorStorage::Impl>(
      factory, kj::mv(directory), kj::str(uniqueKey), kj::mv(actors)));
}

kj::Own<SqliteDatabase::Vfs> actor_storage_vfs(const ActorStorage& storage) {
  auto& impl = storage.getImpl();
  return kj::Own<SqliteDatabase::Vfs>(&impl.vfs, kj::NullDisposer::instance)
      .attach(kj::addRef(impl));
}

void actor_storage_delete_facet(const ActorStorage& storage,
    ::rust::Str rootKey,
    kj::Maybe<uint32_t> parentFacetId,
    ::rust::Str name) {
  auto& impl = storage.getImpl();
  auto& dir = *KJ_UNWRAP_OR(impl.directory, return);
  auto key = kj::str(rootKey);
  // Without an index there can be no facet storage.
  KJ_IF_SOME(index, impl.getFacetTreeIndexIfNotEmpty(dir, key)) {
    ActorStorage::Impl::deleteFacet(
        dir, key, *index, index->getId(parentFacetId.orDefault(0), kj::str(name)));
  }
}

void ActorStorage::Impl::clear(const kj::Directory& dir, kj::StringPtr rootKey) {
  // Each database is removed even if another could not be, and the failures are reported
  // together. Of one database the WAL goes first and a failure keeps the rest: a WAL left behind
  // would be replayed into the next database of the name. The facet index goes only once every
  // facet's files have: the index gives a new facet the ID of its position, so a facet's database
  // left behind would be another's.
  //
  // A directory at one of the object's names is left (`removeUnlessDirectory`) and not counted as
  // a failure, so it does not keep the index.
  kj::Vector<kj::Exception> errors;
  auto attempt = [&](auto&& remove) {
    KJ_IF_SOME(e, kj::runCatchingExceptions(remove)) {
      errors.add(kj::mv(e));
      return false;
    }
    return true;
  };
  auto removeFile = [&](kj::PathPtr path) {
    return attempt([&]() { removeUnlessDirectory(dir, path); });
  };
  auto removeDatabase = [&](uint facetId) {
    for (const auto& suffix: {"-wal"_kj, "-shm"_kj, ""_kj}) {
      if (!removeFile(getSqlitePath(rootKey, facetId, suffix))) return false;
    }
    return true;
  };
  // Without an index there are no facets' databases, and only the root's are removed: a facet's
  // ID comes from `FacetTreeIndex::getId`, which writes the index before it returns, and the index
  // is removed last. Outside a cluster `getId` also syncs the index; a cluster's directory is
  // emptied at each start (`clear_directory` in actor.rs), so no crash leaves it a facet's
  // database without the index. With one, the facets' databases are found by their files' names,
  // `<rootKey>.<id>.sqlite[-wal|-shm]` (`getSqlitePath`), not through the index, so that a
  // damaged index, unreadable or cut short, leaves no facet's database behind. No other object's
  // file has the prefix `<rootKey>.`: the root key of an object with a directory is its hex ID,
  // with no '.'. That of an ephemeral object may be any string, but its namespace has no directory
  // (`ActorNamespace::link` in actor.rs), so neither `actor_storage_clear` nor
  // `actor_storage_clear_at` gets here with it.
  //
  // Only the names are listed: listing the types too may stat every entry in the directory, and
  // fail on one that goes meanwhile. `removeFile` looks at only the names that match, and one that
  // has gone by then counts as removed.
  auto indexPath = kj::Path({kj::str(rootKey, ".facets")});
  bool hasIndex = true;
  kj::Vector<uint> ids;
  bool facetsRemoved = attempt([&]() {
    if (dir.tryLstat(indexPath) == kj::none) {
      hasIndex = false;
      return;
    }
    auto prefix = kj::str(rootKey, '.');
    for (auto& name: dir.listNames()) {
      if (!name.startsWith(prefix)) continue;
      auto rest = name.slice(prefix.size());
      auto dot = KJ_UNWRAP_OR(rest.findFirst('.'), continue);
      auto suffix = rest.slice(dot);
      if (suffix != ".sqlite"_kj && suffix != ".sqlite-wal"_kj && suffix != ".sqlite-shm"_kj) {
        continue;
      }
      auto digits = kj::str(rest.first(dot));
      KJ_IF_SOME(id, digits.tryParseAs<uint>()) {
        // Only the names `getSqlitePath` gives a facet, whose ID is not the root's 0.
        if (id != 0 && kj::str(id) == digits) ids.add(id);
      }
    }
  });
  std::sort(ids.begin(), ids.end());
  for (auto i: kj::indices(ids)) {
    // Each of a database's files gave its ID.
    if (i > 0 && ids[i] == ids[i - 1]) continue;
    facetsRemoved = removeDatabase(ids[i]) && facetsRemoved;
  }
  removeDatabase(0);
  if (hasIndex && facetsRemoved) {
    removeFile(indexPath);
  }
  if (errors.size() == 1) {
    kj::throwFatalException(kj::mv(errors[0]));
  } else if (errors.size() > 1) {
    auto descriptions = KJ_MAP(e, errors) { return kj::str(e.getDescription()); };
    KJ_FAIL_REQUIRE("removing databases", kj::strArray(descriptions, "; "));
  }
}

void actor_storage_clear(const ActorStorage& storage, ::rust::Str rootKey) {
  auto& dir = *KJ_UNWRAP_OR(storage.getImpl().directory, return);
  ActorStorage::Impl::clear(dir, kj::str(rootKey));
}

void actor_storage_clear_at(::rust::Str directory, ::rust::Str rootKey) {
  auto fs = kj::newDiskFilesystem();
  auto dir = fs->getRoot().openSubdir(
      fs->getCurrentPath().evalNative(kj::str(directory)), kj::WriteMode::MODIFY);
  ActorStorage::Impl::clear(*dir, kj::str(rootKey));
}

void actor_storage_clone_facet(const ActorStorage& storage,
    ::rust::Str rootKey,
    kj::Maybe<uint32_t> parentFacetId,
    ::rust::Str src,
    ::rust::Str dst) {
  auto& impl = storage.getImpl();
  auto& dir = *KJ_UNWRAP_OR(impl.directory, return);
  auto key = kj::str(rootKey);
  // Without an index there is no storage to delete or copy.
  KJ_IF_SOME(index, impl.getFacetTreeIndexIfNotEmpty(dir, key)) {
    uint parentId = parentFacetId.orDefault(0);
    // The destination's storage goes first, as deleting the facet would; then the copy. A source
    // without a database has no data, which the emptied destination matches.
    uint dstId = index->getId(parentId, kj::str(dst));
    ActorStorage::Impl::deleteFacet(dir, key, *index, dstId);
    impl.cloneFacet(dir, key, *index, index->getId(parentId, kj::str(src)), dstId);
  }
}

kj::Maybe<uint32_t> actor_storage_facet_id(const ActorStorage& storage,
    ::rust::Str rootKey,
    kj::Maybe<uint32_t> parentFacetId,
    ::rust::Str name) {
  auto& dir = *KJ_UNWRAP_OR(storage.getImpl().directory, return kj::none);
  // The index is read from disk for this one lookup; the server keeps the number it yields.
  auto file = dir.openFile(
      kj::Path({kj::str(rootKey, ".facets")}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);
  return FacetTreeIndex(kj::mv(file), storage.getImpl().syncFacetIndex())
      .getId(parentFacetId.orDefault(0), kj::str(name));
}

// =======================================================================================
// Actors

namespace {

// The actor's hooks into the server: the requests it raises for itself (alarms, hibernated
// WebSocket events, which restart the actor if needed), its facets, and its transitions between
// idle and active. The actor owns a reference as its loopback, so the hooks it borrows as its
// facet manager live as long as it does.
class ActorHooksImpl final: public Worker::Actor::Loopback,
                            public Worker::Actor::FacetManager,
                            public RequestTracker::Hooks,
                            public kj::Refcounted {
 public:
  explicit ActorHooksImpl(::rust::Box<ActorHooks> hooks): hooks(kj::mv(hooks)) {}

  const ActorHooks& getHooks() const {
    return *hooks;
  }

  kj::Own<WorkerInterface> getWorker(IoChannelFactory::SubrequestMetadata metadata) override {
    return hooks->start_request(kj::heap<RequestMetadata>(kj::mv(metadata)));
  }
  kj::Own<Worker::Actor::Loopback> addRef() override {
    return kj::addRef(*this);
  }

  uint getDepth() const override {
    return hooks->depth();
  }
  kj::Rc<IoChannelFactory::ActorChannel> getFacet(
      kj::StringPtr name, kj::Function<kj::Promise<StartInfo>()> getStartInfo) override {
    return subrequest_channel_into_kj(
        hooks->facet(toRust(name), kj::heap<FacetStart>(kj::mv(getStartInfo))));
  }
  void abortFacet(kj::StringPtr name, kj::Exception reason) override {
    hooks->abort_facet(toRust(name), reason);
  }
  void deleteFacet(kj::StringPtr name) override {
    hooks->delete_facet(toRust(name));
    lockOutputWhileCommitting();
  }
  void cloneFacet(kj::StringPtr src, kj::StringPtr dst) override {
    hooks->clone_facet(toRust(src), toRust(dst));
    lockOutputWhileCommitting();
  }

  void active() override {
    hooks->active();
  }
  void inactive() override {
    hooks->inactive();
  }

 private:
  ::rust::Box<ActorHooks> hooks;

  // In a cluster a change to the facet tree is acknowledged once it is durable, as a commit is.
  void lockOutputWhileCommitting() {
    if (!hooks->replicated()) return;
    auto& context = IoContext::current();
    auto commit = result_task_run(hooks->committer()->commit());
    context.addTask(context.lockOutputWhile(kj::mv(commit)).catch_([](kj::Exception&&) {
      // A failed commit broke the output gate, which breaks the actor.
    }));
  }
};

// Starts scheduling a root actor's alarms with the namespace's scheduler at once, and in a cluster
// indexes them after `priorTask`, as production's alarm manager orders its requests: the index
// takes them in the order they were made. Under `workerd serve --multithreaded` the scheduler runs
// on the coordinator thread, and `scheduleRun` waits asynchronously until it has stored the alarm.
class ActorSqliteHooks final: public ActorSqlite::Hooks, private kj::TaskSet::ErrorHandler {
 public:
  ActorSqliteHooks(kj::Own<ActorStorage::Impl> storage,
      ::rust::Box<ActorAlarms> alarms,
      kj::String actorId,
      uint64_t epoch,
      kj::Maybe<kj::String> name)
      : storage(kj::mv(storage)),
        alarms(kj::mv(alarms)),
        actorId(kj::mv(actorId)),
        epoch(epoch),
        name(kj::mv(name)),
        tasks(*this) {}

  kj::Promise<void> scheduleRun(
      kj::Maybe<kj::Date> newAlarmTime, kj::Promise<void> priorTask) override {
    auto scheduled = schedule(newAlarmTime);
    if (!storage->actors->replicated()) return kj::mv(scheduled);
    kj::Maybe<uint64_t> atMs = newAlarmTime.map([](kj::Date scheduledTime) {
      auto ms = (scheduledTime - kj::UNIX_EPOCH) / kj::MILLISECONDS;
      return ms > 0 ? static_cast<uint64_t>(ms) : static_cast<uint64_t>(0);
    });
    // A new or earlier alarm is in the cluster's index before the commit setting it starts, so
    // that a peer wakes the object if this instance dies once it is durable, acknowledged or not.
    // Sequence numbers are assigned synchronously here so callers with different `priorTask`
    // chains cannot invert mutation ordering in the System DO index.
    uint64_t seq = next_alarm_seq();
    auto ownedName = name.map([](const kj::String& n) { return kj::str(n); });
    auto indexed = priorTask.then([storage = kj::addRef(*storage), id = kj::str(actorId),
                                      epoch = epoch, seq = seq, name = kj::mv(ownedName), atMs]() {
      auto nameSlice = name.map([](const kj::String& n) { return bytes(n); });
      return result_task_run(storage->actors->alarm_set(toRust(id), epoch, seq, nameSlice, atMs));
    });
    return kj::joinPromisesFailFast(kj::arr(kj::mv(scheduled), kj::mv(indexed)));
  }

  // The object opened with an alarm at `time` in its SQLite database; ensure the namespace's
  // scheduler has an alarm at `time` or earlier (for cluster handoffs, prior coordinator write
  // errors, or crash recovery), and in a cluster also reconcile it in the cluster's alarm index.
  // Synchronous scheduling failures propagate to fail actor open; async local scheduler failures
  // break `outputGate`. Cluster alarm index reconciliation runs in the background without locking
  // `outputGate` so a transient System DO crash cannot stall or break unrelated DO opens.
  void opened(kj::Date time, OutputGate& outputGate) {
    auto timeNs = (time - kj::UNIX_EPOCH) / kj::NANOSECONDS;
    auto task = alarms->ensure(toRust(actorId), namePtr().map(bytes), timeNs);
    if (!task->is_ready()) {
      tasks.add(outputGate.lockWhile(result_task_run(kj::mv(task)), nullptr));
    }
    if (storage->actors->replicated()) {
      auto ms = (time - kj::UNIX_EPOCH) / kj::MILLISECONDS;
      uint64_t atMs = ms > 0 ? static_cast<uint64_t>(ms) : 0;
      tasks.add(result_task_run(
          storage->actors->alarm_opened(toRust(actorId), epoch, namePtr().map(bytes), atMs)));
    }
  }

 private:
  kj::Own<ActorStorage::Impl> storage;
  // Holds the namespace's alarm store, which keeps an alarm set once the namespace is gone.
  ::rust::Box<ActorAlarms> alarms;
  kj::String actorId;
  // The actor's cluster leadership epoch (0 when not replicated).
  uint64_t epoch;
  // The name the actor was created with by `idFromName()`, if any.
  kj::Maybe<kj::String> name;
  // Declared last so pending open-time reconciliation tasks cancel before member state tears down.
  kj::TaskSet tasks;

  void taskFailed(kj::Exception&& e) override {
    KJ_LOG(WARNING, "scheduling an alarm that came with its object failed", e);
  }

  kj::Maybe<kj::StringPtr> namePtr() {
    return name.map([](kj::String& n) -> kj::StringPtr { return n; });
  }

  // A name's bytes, which are not UTF-8 for a name with a lone surrogate.
  static ::rust::Slice<const uint8_t> bytes(kj::StringPtr name) {
    return ::rust::Slice<const uint8_t>(name.asBytes().begin(), name.size());
  }

  // Sets the alarm (none: deletes it) with the namespace's scheduler, or once the namespace is
  // gone in its storage, for the next run; resolves once it is stored. Returns `kj::READY_NOW`
  // when already committed synchronously (single-threaded / local mode) to avoid an extra
  // event-loop turn.
  kj::Promise<void> schedule(kj::Maybe<kj::Date> time) {
    auto timeNs =
        time.map([](kj::Date t) -> int64_t { return (t - kj::UNIX_EPOCH) / kj::NANOSECONDS; });
    auto task = alarms->schedule(toRust(actorId), namePtr().map(bytes), timeNs);
    if (task->is_ready()) return kj::READY_NOW;
    return result_task_run(kj::mv(task));
  }
};

// Facets have their own storage but no alarms: the scheduler delivers only to root actors.
class FacetAlarmHooks final: public ActorSqlite::Hooks {
 public:
  kj::Promise<void> scheduleRun(
      kj::Maybe<kj::Date> newAlarmTime, kj::Promise<void> priorTask) override {
    // The same message as the production storage factory's.
    JSG_FAIL_REQUIRE(Error, "Facets currently cannot set alarms.");
  }
};

// The actor's storage: SQLite in the namespace's directory, or an in-memory cache over empty
// storage when the namespace has no directory. None for an ephemeral actor.
Worker::Actor::MakeActorCacheFunc makeActorCacheFunc(kj::Own<ActorStorage::Impl> storage,
    const ActorStorageSpec& spec,
    kj::String rootKey,
    kj::Maybe<kj::String> actorName,
    kj::Maybe<::rust::Box<Committer>> committer) {
  return [storage = kj::mv(storage), durable = spec.durable, facetId = spec.facet_id,
             rootKey = kj::mv(rootKey), actorName = kj::mv(actorName),
             committer = kj::mv(committer)](const ActorCache::SharedLru& sharedLru,
             OutputGate& outputGate, ActorCache::Hooks& hooks,
             SqliteObserver& sqliteObserver) mutable -> kj::Maybe<kj::Own<ActorCacheInterface>> {
    if (!durable) return kj::none;
    if (storage->directory == kj::none) {
      // The cache never flushes (see SingleTenantIsolateLimitEnforcer), so this is in-memory storage.
      return kj::heap<ActorCache>(newEmptyReadOnlyActorStorage(), sharedLru, outputGate, hooks);
    }

    kj::Own<ActorSqlite::Hooks> sqliteHooks;
    kj::Maybe<ActorSqliteHooks&> rootHooks;
    uint selfId = facetId.orDefault(0);
    uint64_t epoch = 0;
    KJ_IF_SOME(c, committer) {
      epoch = c->epoch();
    } else {
      KJ_ASSERT(!storage->actors->replicated(), "replicated actor missing committer");
    }
    if (facetId == kj::none) {
      auto root = kj::heap<ActorSqliteHooks>(kj::addRef(*storage), storage->actors->alarms(),
          kj::str(rootKey), epoch, actorName.map([](kj::String& n) { return kj::str(n); }));
      rootHooks = *root;
      sqliteHooks = kj::mv(root);
    } else {
      sqliteHooks = kj::heap<FacetAlarmHooks>();
    }

    auto db =
        kj::heap<SqliteDatabase>(storage->vfs, ActorStorage::Impl::getSqlitePath(rootKey, selfId),
            kj::WriteMode::CREATE | kj::WriteMode::MODIFY);
    // The database runs in WAL mode, also after `reset()` (which `deleteAll()` uses, and which
    // also deletes the child facets' storage; that is not transactional with the reset, as it is
    // in production).
    db->run("PRAGMA journal_mode=WAL;");
    db->afterReset([storage = kj::addRef(*storage), rootKey = kj::str(rootKey), selfId](
                       SqliteDatabase& db) mutable {
      storage->actors->database_reset(
          toRust(ActorStorage::Impl::getSqlitePath(rootKey, selfId).toString()));
      db.run("PRAGMA journal_mode=WAL;");
      storage->deleteDescendantStorage(*KJ_ASSERT_NONNULL(storage->directory), rootKey, selfId);
    });
    kj::Function<kj::Promise<void>(SpanParent)> commit = [](SpanParent) -> kj::Promise<void> {
      return kj::READY_NOW;
    };
    KJ_IF_SOME(c, committer) {
      commit = [c = kj::mv(c)](
                   SpanParent) -> kj::Promise<void> { return result_task_run(c->commit()); };
      committer = kj::none;
    }
    auto sqlite = kj::heap<ActorSqlite>(kj::mv(db), outputGate, kj::mv(commit), *sqliteHooks);
    KJ_IF_SOME(root, rootHooks) {
      KJ_IF_SOME(alarm, sqlite->getAlarm({}).tryGet<kj::Maybe<kj::Date>>()) {
        KJ_IF_SOME(time, alarm) {
          root.opened(time, outputGate);
        }
      }
    }
    return sqlite.attach(kj::mv(sqliteHooks));
  };
}

}  // namespace

void stamp_current_actor_cause(RequestMetadata& metadata) {
  if (!IoContext::hasCurrent()) return;
  KJ_IF_SOME(actor, IoContext::current().getActor()) {
    auto loopback = actor.getLoopback();
    KJ_IF_SOME(hooks, kj::dynamicDowncastIfAvailable<ActorHooksImpl>(*loopback)) {
      hooks.getHooks().stamp_cause(metadata);
    }
  }
}

ActorHandle::ActorHandle(kj::Own<CompiledWorker::Impl> worker,
    kj::Own<Worker::Actor::FacetManager> hooks,
    kj::Own<RequestTracker> tracker,
    kj::Own<Worker::Actor> actor)
    : worker(kj::mv(worker)),
      hooks(kj::mv(hooks)),
      tracker(kj::mv(tracker)),
      actor(kj::mv(actor)) {}
ActorHandle::~ActorHandle() noexcept(false) {
  tracker->shutdown();
}
Worker::Actor& ActorHandle::getActor() const {
  return *actor;
}
kj::Own<Worker::Actor> ActorHandle::addRef() const {
  return actor->addRef().attachToThisReference(kj::addRef(*worker));
}

kj::Own<ActorHandle> worker_new_actor(const CompiledWorker& worker,
    ::rust::Str className,
    kj::Maybe<kj::Own<Frankenvalue>> props,
    kj::Own<ActorIdHandle> id,
    const ActorStorage& storage,
    const ActorStorageSpec& spec,
    ::rust::Box<ActorHooks> hooks,
    kj::Maybe<kj::Rc<HibernationManager>> hibernationManager,
    kj::Maybe<const ContainerRef&> container,
    kj::Maybe<kj::Rc<capnp::ClientHook>> containerClient) {
  auto& impl = worker.getImpl();
  auto actorId = Worker::Actor::cloneId(*id);

  // The name the actor was created with (`idFromName()`), for the alarm scheduler to persist so
  // that `ctx.id.name` is restored when the alarm fires after an eviction.
  kj::Maybe<kj::String> actorName;
  KJ_IF_SOME(doId, actorId.tryGet<kj::Own<ActorIdFactory::ActorId>>()) {
    actorName = doId->getName().map([](kj::StringPtr n) { return kj::str(n); });
  }
  kj::Maybe<::rust::Box<Committer>> committer;
  if (spec.replicated) committer = hooks->committer();
  auto makeActorCache = makeActorCacheFunc(kj::addRef(storage.getImpl()), spec,
      kj::str(spec.root_key), kj::mv(actorName), kj::mv(committer));

  auto makeStorage = [enableSql = spec.enable_sql](jsg::Lock& js, const Worker::Api& api,
                         ActorCacheInterface& actorCache) -> jsg::Ref<api::DurableObjectStorage> {
    return js.alloc<api::DurableObjectStorage>(
        js, IoContext::current().addObject(actorCache), enableSql);
  };

  Frankenvalue propsValue;
  KJ_IF_SOME(p, props) propsValue = kj::mv(*p);

  jsg::Dict<kj::String> images;
  KJ_IF_SOME(ref, container) {
    auto& factory = impl.factory.getImpl();
    auto workerConf = factory.config.getServices()[ref.service_index].getWorker();
    auto options = workerConf.getDurableObjectNamespaces()[ref.namespace_index].getContainer();
    images.fields = KJ_MAP(image, options.getImages()) {
      return jsg::Dict<kj::String>::Field{
        .name = kj::str(image.getName()), .value = kj::str(image.getImage())};
    };
  }
  kj::Maybe<rpc::Container::Client> containerCap;
  KJ_IF_SOME(client, containerClient) {
    containerCap = rpc::Container::Client(kj::mv(client));
  }

  auto actorHooks = kj::refcounted<ActorHooksImpl>(kj::mv(hooks));
  auto requestTracker = kj::refcounted<RequestTracker>(*actorHooks);
  auto classNameStr = kj::str(className);
  // The hibernation event type id is defined outside workerd; WebSocket hibernation needs one.
  static constexpr uint16_t hibernationEventTypeId = 8;
  auto actor = kj::refcounted<Worker::Actor>(impl.getWorker(), *requestTracker, kj::mv(actorId),
      true, kj::mv(makeActorCache), classNameStr.asPtr(), kj::mv(propsValue), kj::mv(makeStorage),
      kj::addRef(*actorHooks), impl.timerChannel, kj::refcounted<ActorObserver>(),
      kj::mv(hibernationManager), hibernationEventTypeId, kj::mv(containerCap), kj::mv(images),
      *actorHooks);
  return kj::heap<ActorHandle>(
      kj::addRef(impl), kj::mv(actorHooks), kj::mv(requestTracker), kj::mv(actor));
}

kj::Own<ActorBroken> actor_on_broken(const ActorHandle& actor) {
  return kj::heap(actor.getActor().onBroken());
}

kj::Promise<void> actor_broken(kj::Own<ActorBroken> broken) {
  return kj::mv(*broken);
}

void actor_abort(const ActorHandle& actor, kj::Exception reason) {
  actor.getActor().abort(reason);
}

void actor_stop(const ActorHandle& actor) {
  actor.getActor().shutdown(0, kj::none);
}

void actor_shut_down_storage(const ActorHandle& actor, kj::Exception reason) {
  actor.getActor().shutdownActorCache(reason);
}

bool actor_has_on_hibernate_handler(const ActorHandle& actor) {
  return actor.getActor().hasOnHibernateHandler();
}

bool actor_is_shared(const ActorHandle& actor) {
  return actor.getActor().isShared();
}

kj::Promise<kj::Own<ActorLock>> actor_lock(const ActorHandle& actor) {
  co_return kj::heap<ActorLock>(
      co_await actor.getActor().getWorker().takeAsyncLockWithoutRequest(nullptr));
}

bool actor_shutdown(
    const ActorHandle& handle, ::rust::Str reason, kj::Maybe<kj::Own<ActorLock>> lock) {
  auto& actor = handle.getActor();
  if (actor.isShared()) return false;
  KJ_IF_SOME(asyncLock, lock) {
    KJ_IF_SOME(manager, actor.getHibernationManager()) {
      actor.getWorker().runInLockScope(
          *asyncLock, [&](Worker::Lock& lock) { manager->hibernateWebSockets(lock); });
    }
  }
  actor.shutdown(0, KJ_EXCEPTION(DISCONNECTED, kj::str(reason)));
  return true;
}

void actor_reset_storage(const ActorHandle& actor) {
  KJ_IF_SOME(cache, actor.getActor().getPersistent()) {
    KJ_IF_SOME(db, cache.getSqliteDatabase()) {
      db.reset();
    }
  }
}

void actor_close_storage(const ActorHandle& actor) {
  KJ_IF_SOME(cache, actor.getActor().getPersistent()) {
    KJ_IF_SOME(db, cache.getSqliteDatabase()) {
      db.close();
    }
  }
}

kj::Maybe<kj::Rc<HibernationManager>> actor_hibernation_manager(const ActorHandle& actor) {
  return actor.getActor().getHibernationManager();
}

kj::Promise<FacetStartInfo> facet_start_resolve(kj::Own<FacetStart> start) {
  auto info = co_await (*start)();
  co_await info.ensureAllResolved();
  co_return FacetStartInfo{
    .id = kj::heap<ActorIdHandle>(kj::mv(info.id)),
    .actor_class = KJ_REQUIRE_NONNULL(ActorClassChannelHandle::tryUnwrap(*info.actorClass),
        "a facet's class must be one the server made"),
  };
}

}  // namespace workerd::server
