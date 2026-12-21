// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "worker-factory-impl.h"

#include <workerd/server/facet-tree-index.h>

#include <kj/filesystem.h>
#include <kj/test.h>

namespace workerd::server {
namespace {

// A directory whose removal of any path in `failing` fails, as does a listing with types, which on
// a disk may stat each entry and so fail on one that goes meanwhile; it is the in-memory `inner`
// otherwise. `listings` counts the listings of its names.
class FailingRemoval final: public kj::Directory {
 public:
  FailingRemoval(const kj::Directory& inner, kj::Path failingPath): inner(inner) {
    failing.add(kj::mv(failingPath));
  }

  FailingRemoval(const kj::Directory& inner, std::initializer_list<kj::StringPtr> failingNames)
      : inner(inner) {
    for (auto name: failingNames) {
      failing.add(kj::Path({kj::str(name)}));
    }
  }

  bool tryRemove(kj::PathPtr path) const override {
    for (auto& blocked: failing) {
      KJ_REQUIRE(path != blocked, "cannot remove", path);
    }
    return inner.tryRemove(path);
  }

  kj::Maybe<kj::Own<const kj::File>> tryOpenFile(
      kj::PathPtr path, kj::WriteMode mode) const override {
    return inner.tryOpenFile(path, mode);
  }
  kj::Maybe<kj::Own<const kj::ReadableFile>> tryOpenFile(kj::PathPtr path) const override {
    return inner.tryOpenFile(path);
  }
  bool exists(kj::PathPtr path) const override {
    return inner.exists(path);
  }
  kj::Own<const FsNode> cloneFsNode() const override {
    KJ_UNIMPLEMENTED("unused");
  }
  Metadata stat() const override {
    return inner.stat();
  }
  mutable uint listings = 0;

  void sync() const override {}
  void datasync() const override {}
  kj::Array<kj::String> listNames() const override {
    ++listings;
    return inner.listNames();
  }
  kj::Array<Entry> listEntries() const override {
    KJ_FAIL_REQUIRE("an entry went while the directory was listed");
  }
  kj::Maybe<FsNode::Metadata> tryLstat(kj::PathPtr path) const override {
    return inner.tryLstat(path);
  }
  kj::Maybe<kj::Own<const ReadableDirectory>> tryOpenSubdir(kj::PathPtr path) const override {
    KJ_UNIMPLEMENTED("unused");
  }
  kj::Maybe<kj::String> tryReadlink(kj::PathPtr path) const override {
    KJ_UNIMPLEMENTED("unused");
  }
  kj::Maybe<kj::Own<const Directory>> tryOpenSubdir(
      kj::PathPtr path, kj::WriteMode mode) const override {
    KJ_UNIMPLEMENTED("unused");
  }
  kj::Own<Replacer<kj::File>> replaceFile(kj::PathPtr path, kj::WriteMode mode) const override {
    KJ_UNIMPLEMENTED("unused");
  }
  kj::Own<const kj::File> createTemporary() const override {
    KJ_UNIMPLEMENTED("unused");
  }
  kj::Maybe<kj::Own<kj::AppendableFile>> tryAppendFile(
      kj::PathPtr path, kj::WriteMode mode) const override {
    KJ_UNIMPLEMENTED("unused");
  }
  kj::Own<Replacer<Directory>> replaceSubdir(kj::PathPtr path, kj::WriteMode mode) const override {
    KJ_UNIMPLEMENTED("unused");
  }
  bool trySymlink(kj::PathPtr linkpath, kj::StringPtr content, kj::WriteMode mode) const override {
    KJ_UNIMPLEMENTED("unused");
  }
  bool tryTransfer(kj::PathPtr toPath,
      kj::WriteMode toMode,
      const Directory& fromDirectory,
      kj::PathPtr fromPath,
      kj::TransferMode mode) const override {
    KJ_UNIMPLEMENTED("unused");
  }

 private:
  const kj::Directory& inner;
  kj::Vector<kj::Path> failing;
};

kj::Path named(kj::StringPtr name) {
  return kj::Path({kj::str(name)});
}

// Object "k" with the facets "a" (ID 1) and "b" (ID 2), each with a database and a WAL.
kj::Own<const kj::Directory> objectWithTwoFacets() {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  FacetTreeIndex index(dir->openFile(named("k.facets"), kj::WriteMode::CREATE));
  KJ_EXPECT(index.getId(0, "a") == 1);
  KJ_EXPECT(index.getId(0, "b") == 2);
  for (auto name: {"k.sqlite", "k.1.sqlite", "k.1.sqlite-wal", "k.2.sqlite", "k.2.sqlite-wal"}) {
    dir->openFile(named(name), kj::WriteMode::CREATE)->writeAll("data");
  }
  return dir;
}

KJ_TEST("clearing an object removes its databases, its facets' and the facet index") {
  auto dir = objectWithTwoFacets();
  ActorStorage::Impl::clear(*dir, "k");
  KJ_EXPECT(dir->listNames().size() == 0, kj::strArray(dir->listNames(), ", "));
}

KJ_TEST("clearing an object does not need the types of the directory's entries") {
  auto dir = objectWithTwoFacets();
  FailingRemoval failing(*dir, named("none"));
  ActorStorage::Impl::clear(failing, "k");
  KJ_EXPECT(dir->listNames().size() == 0, kj::strArray(dir->listNames(), ", "));
}

KJ_TEST("a facet's database that cannot be removed keeps the facet index") {
  auto dir = objectWithTwoFacets();
  FailingRemoval failing(*dir, named("k.1.sqlite"));
  KJ_EXPECT_THROW_MESSAGE("cannot remove", ActorStorage::Impl::clear(failing, "k"));
  // Every other file goes, the other facet's and the root's too.
  KJ_EXPECT(dir->exists(named("k.1.sqlite")));
  for (auto name: {"k.sqlite", "k.1.sqlite-wal", "k.2.sqlite", "k.2.sqlite-wal"}) {
    KJ_EXPECT(!dir->exists(named(name)), name);
  }
  // The index stays, so the surviving database is still facet "a"'s, and a new facet does not
  // get its ID.
  FacetTreeIndex index(dir->openFile(named("k.facets"), kj::WriteMode::MODIFY));
  KJ_EXPECT(index.getId(0, "c") == 3);
  KJ_EXPECT(index.getId(0, "a") == 1);
}

KJ_TEST("a WAL that cannot be removed keeps its database") {
  auto dir = objectWithTwoFacets();
  FailingRemoval failing(*dir, named("k.1.sqlite-wal"));
  KJ_EXPECT_THROW_MESSAGE("cannot remove", ActorStorage::Impl::clear(failing, "k"));
  // The database the WAL would be replayed into stays with it, and so does the index.
  for (auto name: {"k.1.sqlite-wal", "k.1.sqlite", "k.facets"}) {
    KJ_EXPECT(dir->exists(named(name)), name);
  }
  for (auto name: {"k.sqlite", "k.2.sqlite", "k.2.sqlite-wal"}) {
    KJ_EXPECT(!dir->exists(named(name)), name);
  }
}

KJ_TEST("clearing an object removes the files of facets that its index does not list") {
  // An index that ends early lists only the first facet, "a" (ID 1), of those with files.
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  {
    FacetTreeIndex index(dir->openFile(named("k.facets"), kj::WriteMode::CREATE));
    KJ_EXPECT(index.getId(0, "a") == 1);
  }
  for (auto name: {"k.sqlite", "k.1.sqlite", "k.2.sqlite", "k.2.sqlite-wal", "k.3.sqlite-shm"}) {
    dir->openFile(named(name), kj::WriteMode::CREATE)->writeAll("data");
  }
  ActorStorage::Impl::clear(*dir, "k");
  KJ_EXPECT(dir->listNames().size() == 0, kj::strArray(dir->listNames(), ", "));
}

KJ_TEST("clearing an object removes its facets' files, and only those") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  { FacetTreeIndex index(dir->openFile(named("k.facets"), kj::WriteMode::CREATE)); }
  for (auto name: {"k.sqlite", "k.1.sqlite", "k.1.sqlite-wal", "k.12.sqlite-shm", "k.01.sqlite",
         "k.1.sqlite-journal", "j.1.sqlite"}) {
    dir->openFile(named(name), kj::WriteMode::CREATE)->writeAll("data");
  }
  ActorStorage::Impl::clear(*dir, "k");
  // What is left is not a name `getSqlitePath` gives a facet of "k".
  auto names = dir->listNames();
  KJ_EXPECT(kj::strArray(names, ", ") == "j.1.sqlite, k.01.sqlite, k.1.sqlite-journal"_kj,
      kj::strArray(names, ", "));
}

KJ_TEST("clearing an object without a facet index removes only its own database") {
  // A facet gets its ID from the index, so without one there are no facets' databases, and the
  // directory is not listed.
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  for (auto name: {"k.sqlite", "k.sqlite-wal", "k.sqlite-shm", "k.1.sqlite", "j.sqlite"}) {
    dir->openFile(named(name), kj::WriteMode::CREATE)->writeAll("data");
  }
  FailingRemoval counting(*dir, named("none"));
  ActorStorage::Impl::clear(counting, "k");
  KJ_EXPECT(counting.listings == 0, counting.listings);
  auto names = dir->listNames();
  KJ_EXPECT(kj::strArray(names, ", ") == "j.sqlite, k.1.sqlite"_kj, kj::strArray(names, ", "));
  // With an index, the directory is listed once.
  { FacetTreeIndex index(dir->openFile(named("k.facets"), kj::WriteMode::CREATE)); }
  ActorStorage::Impl::clear(counting, "k");
  KJ_EXPECT(counting.listings == 1, counting.listings);
  names = dir->listNames();
  KJ_EXPECT(kj::strArray(names, ", ") == "j.sqlite"_kj, kj::strArray(names, ", "));
}

KJ_TEST("a directory with the name of an object's file is not its and outlives a clear") {
  // Another namespace's directory can lie in this one under any name; it is left with whatever it
  // holds, and does not keep the facet index.
  auto dir = objectWithTwoFacets();
  dir->openSubdir(named("k.3.sqlite"), kj::WriteMode::CREATE)
      ->openFile(named("k.sqlite"), kj::WriteMode::CREATE)
      ->writeAll("another namespace's");
  dir->openSubdir(named("k.1.sqlite-shm"), kj::WriteMode::CREATE);
  ActorStorage::Impl::clear(*dir, "k");
  auto names = dir->listNames();
  KJ_EXPECT(
      kj::strArray(names, ", ") == "k.1.sqlite-shm, k.3.sqlite"_kj, kj::strArray(names, ", "));
  KJ_EXPECT(dir->openFile(kj::Path({"k.3.sqlite", "k.sqlite"}))->readAllText() ==
      "another namespace's"_kj);
}

KJ_TEST("a directory with the name of a facet's file is not its and outlives deleting the facet") {
  auto dir = objectWithTwoFacets();
  for (auto name: {"k.1.sqlite", "k.1.sqlite-wal", "k.1.sqlite-shm"}) {
    dir->tryRemove(named(name));
    dir->openSubdir(named(name), kj::WriteMode::CREATE)
        ->openFile(named("k.sqlite"), kj::WriteMode::CREATE)
        ->writeAll("another namespace's");
  }
  // Facet "a"'s child "c" has a database of its own, which goes with "a".
  FacetTreeIndex index(dir->openFile(named("k.facets"), kj::WriteMode::MODIFY));
  KJ_EXPECT(index.getId(1, "c") == 3);
  for (auto name: {"k.3.sqlite", "k.3.sqlite-wal"}) {
    dir->openFile(named(name), kj::WriteMode::CREATE)->writeAll("data");
  }
  ActorStorage::Impl::deleteFacet(*dir, "k", index, 1);
  for (auto name: {"k.1.sqlite", "k.1.sqlite-wal", "k.1.sqlite-shm"}) {
    KJ_EXPECT(
        dir->openFile(kj::Path({name, "k.sqlite"}))->readAllText() == "another namespace's"_kj,
        name);
  }
  for (auto name: {"k.3.sqlite", "k.3.sqlite-wal"}) {
    KJ_EXPECT(!dir->exists(named(name)), name);
  }
  // The other facet's files are not facet 1's.
  KJ_EXPECT(dir->exists(named("k.2.sqlite")));
}

KJ_TEST("a symlink with the name of an object's file goes in a clear, and its target stays") {
  auto dir = objectWithTwoFacets();
  dir->openFile(named("other.sqlite"), kj::WriteMode::CREATE)->writeAll("other data");
  dir->openSubdir(named("other"), kj::WriteMode::CREATE)
      ->openFile(named("k.sqlite"), kj::WriteMode::CREATE)
      ->writeAll("another namespace's");
  dir->symlink(named("k.sqlite-wal"), "other.sqlite", kj::WriteMode::CREATE);
  dir->symlink(named("k.3.sqlite"), "other.sqlite", kj::WriteMode::CREATE);
  dir->symlink(named("k.4.sqlite-shm"), "other", kj::WriteMode::CREATE);
  ActorStorage::Impl::clear(*dir, "k");
  auto names = dir->listNames();
  KJ_EXPECT(kj::strArray(names, ", ") == "other, other.sqlite"_kj, kj::strArray(names, ", "));
  KJ_EXPECT(dir->openFile(named("other.sqlite"))->readAllText() == "other data"_kj);
  KJ_EXPECT(
      dir->openFile(kj::Path({"other", "k.sqlite"}))->readAllText() == "another namespace's"_kj);
}

KJ_TEST("a facet that takes the ID of a cleared one does not get the data a symlink led to") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  {
    FacetTreeIndex index(dir->openFile(named("k.facets"), kj::WriteMode::CREATE));
    KJ_EXPECT(index.getId(0, "a") == 1);
  }
  dir->openFile(named("old.sqlite"), kj::WriteMode::CREATE)->writeAll("old data");
  dir->symlink(named("k.1.sqlite"), "old.sqlite", kj::WriteMode::CREATE);
  auto path = ActorStorage::Impl::getSqlitePath("k", 1);
  KJ_EXPECT(dir->openFile(path)->readAllText() == "old data"_kj);
  ActorStorage::Impl::clear(*dir, "k");
  // The index is gone, so the next facet gets ID 1, and finds no database of that name.
  FacetTreeIndex index(dir->openFile(named("k.facets"), kj::WriteMode::CREATE));
  KJ_EXPECT(index.getId(0, "b") == 1);
  KJ_EXPECT(dir->tryOpenFile(path) == kj::none);
  KJ_EXPECT(dir->openFile(named("old.sqlite"))->readAllText() == "old data"_kj);
}

// Object "k" with an index that cannot be read, the databases of facets 1 and 2 and of the
// objects "j" and "kk".
kj::Own<const kj::Directory> objectWithUnreadableIndex() {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  dir->openFile(named("k.facets"), kj::WriteMode::CREATE)->writeAll("not a facet index");
  for (auto name: {"k.sqlite", "k.1.sqlite", "k.1.sqlite-wal", "k.2.sqlite", "k.2.sqlite-shm",
         "j.sqlite", "j.1.sqlite", "kk.sqlite", "kk.1.sqlite"}) {
    dir->openFile(named(name), kj::WriteMode::CREATE)->writeAll("data");
  }
  return dir;
}

KJ_TEST("clearing an object whose facet index cannot be read removes its facets and the index") {
  auto dir = objectWithUnreadableIndex();
  KJ_EXPECT_THROW_MESSAGE("unknown magic number",
      FacetTreeIndex(dir->openFile(named("k.facets"), kj::WriteMode::MODIFY)));
  ActorStorage::Impl::clear(*dir, "k");
  auto names = dir->listNames();
  KJ_EXPECT(kj::strArray(names, ", ") == "j.1.sqlite, j.sqlite, kk.1.sqlite, kk.sqlite"_kj,
      kj::strArray(names, ", "));
}

KJ_TEST("an unreadable facet index stays while a facet's database does") {
  auto dir = objectWithUnreadableIndex();
  FailingRemoval failing(*dir, named("k.2.sqlite"));
  KJ_EXPECT_THROW_MESSAGE("cannot remove", ActorStorage::Impl::clear(failing, "k"));
  for (auto name: {"k.2.sqlite", "k.facets"}) {
    KJ_EXPECT(dir->exists(named(name)), name);
  }
  for (auto name: {"k.sqlite", "k.1.sqlite", "k.1.sqlite-wal", "k.2.sqlite-shm"}) {
    KJ_EXPECT(!dir->exists(named(name)), name);
  }
  // Once the database can go, so does the index.
  ActorStorage::Impl::clear(*dir, "k");
  KJ_EXPECT(!dir->exists(named("k.facets")));
  KJ_EXPECT(!dir->exists(named("k.2.sqlite")));
}

KJ_TEST("deleting a facet whose WAL cannot be removed keeps its database") {
  auto dir = objectWithTwoFacets();
  FacetTreeIndex index(dir->openFile(named("k.facets"), kj::WriteMode::MODIFY));
  FailingRemoval failing(*dir, named("k.1.sqlite-wal"));
  KJ_EXPECT_THROW_MESSAGE("cannot remove", ActorStorage::Impl::deleteFacet(failing, "k", index, 1));
  // The database stays because removing its WAL failed first, and the other facet is untouched.
  for (auto name: {"k.1.sqlite-wal", "k.1.sqlite", "k.2.sqlite", "k.2.sqlite-wal", "k.facets"}) {
    KJ_EXPECT(dir->exists(named(name)), name);
  }
}

KJ_TEST("clearing an object tries every database and reports multiple failures together") {
  auto dir = objectWithTwoFacets();
  FailingRemoval failing(*dir, {"k.1.sqlite", "k.2.sqlite-wal"});
  auto exception = kj::runCatchingExceptions([&]() { ActorStorage::Impl::clear(failing, "k"); });
  KJ_IF_SOME(e, exception) {
    auto desc = e.getDescription();
    KJ_EXPECT(desc.contains("removing databases"_kj), desc);
    KJ_EXPECT(desc.contains("k.1.sqlite"_kj), desc);
    KJ_EXPECT(desc.contains("k.2.sqlite-wal"_kj), desc);
    KJ_EXPECT(desc.contains("; "_kj), desc);
  } else {
    KJ_FAIL_EXPECT("expected clear to report multiple removal failures");
  }
  // Every database that could go did, while the failed ones, facet 2's database (kept behind its
  // WAL) and the facet index stayed.
  for (auto name: {"k.sqlite", "k.1.sqlite-wal"}) {
    KJ_EXPECT(!dir->exists(named(name)), name);
  }
  for (auto name: {"k.1.sqlite", "k.2.sqlite-wal", "k.2.sqlite", "k.facets"}) {
    KJ_EXPECT(dir->exists(named(name)), name);
  }
}

}  // namespace
}  // namespace workerd::server
