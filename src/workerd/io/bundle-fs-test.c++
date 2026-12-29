// Copyright (c) 2024-2029 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/io/bundle-fs.h>
#include <workerd/tests/test-fixture.h>

#include <capnp/message.h>
#include <kj/debug.h>
#include <kj/encoding.h>
#include <kj/test.h>

namespace workerd {
namespace {
workerd::WorkerSource readConfig() {

  kj::Vector<WorkerSource::Module> modules(8);

  modules.add(WorkerSource::Module{.name = "a/esModule"_kj,
    .content = WorkerSource::EsModule{.body = "this is an esm module"_kj}});

  modules.add(WorkerSource::Module{.name = "a/commonJsModule"_kj,
    .content = WorkerSource::CommonJsModule{.body = "this is a commonjs module"_kj}});

  modules.add(WorkerSource::Module{
    .name = "b/text"_kj, .content = WorkerSource::TextModule{.body = "this is a text module"_kj}});

  modules.add(WorkerSource::Module{.name = "b/data"_kj,
    .content = WorkerSource::DataModule{.body = "this is a data module"_kj.asArray().asBytes()}});

  modules.add(WorkerSource::Module{.name = "c/wasm"_kj,
    .content = WorkerSource::WasmModule{.body = "this is a wasm module"_kj.asArray().asBytes()}});

  modules.add(WorkerSource::Module{
    .name = "c/json"_kj, .content = WorkerSource::JsonModule{.body = "this is a json module"_kj}});

  modules.add(WorkerSource::Module{.name = "a/pythonModule"_kj,
    .content = WorkerSource::PythonModule{.body = "this is a python module"_kj}});

  return workerd::WorkerSource(workerd::WorkerSource::ModulesSource{
    .mainModule = "worker"_kj, .modules = modules.releaseAsArray()});
}

KJ_TEST("The BundleDirectoryDelegate works") {
  TestFixture fixture;

  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto config = readConfig();
    auto dir = getBundleDirectory(config);

    KJ_REQUIRE_NONNULL(dir->tryOpen(env.js, kj::Path({"a"})));
    KJ_REQUIRE_NONNULL(dir->tryOpen(env.js, kj::Path({"a", "esModule"})));
    KJ_REQUIRE_NONNULL(dir->tryOpen(env.js, kj::Path({"a", "commonJsModule"})));
    KJ_REQUIRE_NONNULL(dir->tryOpen(env.js, kj::Path({"b"})));
    KJ_REQUIRE_NONNULL(dir->tryOpen(env.js, kj::Path({"b", "text"})));
    KJ_REQUIRE_NONNULL(dir->tryOpen(env.js, kj::Path({"b", "data"})));
    KJ_REQUIRE_NONNULL(dir->tryOpen(env.js, kj::Path({"c"})));
    KJ_REQUIRE_NONNULL(dir->tryOpen(env.js, kj::Path({"c", "wasm"})));
    KJ_REQUIRE_NONNULL(dir->tryOpen(env.js, kj::Path({"c", "json"})));
    KJ_EXPECT(dir->tryOpen(env.js, kj::Path({"a", "foo"})) == kj::none);
    KJ_EXPECT(dir->tryOpen(env.js, kj::Path({"zzz", "yyy"})) == kj::none);

    // Iterating over the directory should work.
    size_t counter = 0;
    for (auto& _ KJ_UNUSED: *dir) {
      counter++;
    }
    KJ_EXPECT(counter, 3);

    KJ_EXPECT(dir->count(env.js) == 3);

    auto maybeEsModule = dir->tryOpen(env.js, kj::Path({"a", "esModule"}));
    auto& esmodule = KJ_ASSERT_NONNULL(maybeEsModule).get<kj::Rc<File>>();
    auto stat = esmodule->stat(env.js);
    KJ_EXPECT(stat.type == FsType::FILE);
    KJ_EXPECT(stat.size == 21);

    auto maybeFile = dir->tryOpen(env.js, kj::Path({"a", "commonJsModule"}));
    auto& file = KJ_ASSERT_NONNULL(maybeFile).get<kj::Rc<File>>();

    auto readText = file->readAllText(env.js).get<jsg::JsString>();
    KJ_EXPECT(readText == env.js.str("this is a commonjs module"_kj));

    auto readBytes = file->readAllBytes(env.js).get<jsg::JsRef<jsg::JsUint8Array>>();
    KJ_EXPECT(readBytes.getHandle(env.js).asArrayPtr() == "this is a commonjs module"_kjb);

    // Reading five bytes from offset 20 should return "odule".
    kj::byte buffer[5]{};
    size_t r = file->read(env.js, 20, buffer);
    KJ_EXPECT(r == 5);
    KJ_EXPECT(kj::ArrayPtr<kj::byte>(buffer, r) == "odule"_kjb);

    // Attempt to read beyond EOF return nothing.
    KJ_EXPECT(file->read(env.js, 100, buffer) == 0);

    // Attempts to modify anything should fail.
    auto error = dir->remove(env.js, kj::Path({"a", "esModule"})).get<FsError>();
    KJ_EXPECT(error == FsError::READ_ONLY);

    // Attempting to create a file should fail.
    auto maybeErr = dir->tryOpen(env.js, kj::Path({"a", "something", "else"}),
        Directory::OpenOptions{
          .createAs = FsType::FILE,
        });
    KJ_EXPECT(KJ_ASSERT_NONNULL(maybeErr).get<FsError>() == FsError::READ_ONLY);
  });
}

KJ_TEST("Guarding against circular symlinks works") {
  // This isn't the best location for this particular test since it is
  // not specific to bundle-fs. However, the test needs the TestFixture
  // and it's a bit of a pain to move it to the other test file so for
  // now it will live here.
  TestFixture fixture;

  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    // We don't need to set up a TmpDirStorageScope since we are running
    // within a test fixture that sets up an IoContext...
    auto vfs = newVirtualFileSystem(kj::heap<FsMap>(), getTmpDirectoryImpl());

    // Set up circular symlinks
    auto maybeTemp = KJ_ASSERT_NONNULL(vfs->resolve(env.js, "file:///"_url));
    auto& tempDir = maybeTemp.get<kj::Rc<Directory>>();

    KJ_EXPECT(tempDir->add(env.js, "a", vfs->newSymbolicLink(env.js, "file:///b"_url)) == kj::none);
    KJ_EXPECT(tempDir->add(env.js, "b", vfs->newSymbolicLink(env.js, "file:///c"_url)) == kj::none);
    KJ_EXPECT(tempDir->add(env.js, "c", vfs->newSymbolicLink(env.js, "file:///a"_url)) == kj::none);
    KJ_EXPECT(tempDir->add(env.js, "d", vfs->newSymbolicLink(env.js, "file:///e"_url)) == kj::none);

    // This symlink goes no where. A kj::none should be returned.
    KJ_EXPECT(vfs->resolve(env.js, "file:///d"_url) == kj::none);

    auto resolved = KJ_ASSERT_NONNULL(vfs->resolve(env.js, "file:///a"_url));
    KJ_EXPECT(resolved.get<workerd::FsError>() == workerd::FsError::SYMLINK_DEPTH_EXCEEDED);

    auto resolvedStat = KJ_ASSERT_NONNULL(vfs->resolveStat(env.js, "file:///a"_url));
    KJ_EXPECT(resolvedStat.get<workerd::FsError>() == workerd::FsError::SYMLINK_DEPTH_EXCEEDED);

    resolved = KJ_ASSERT_NONNULL(vfs->resolve(env.js, "file:///b"_url));
    KJ_EXPECT(resolved.get<workerd::FsError>() == workerd::FsError::SYMLINK_DEPTH_EXCEEDED);

    resolved = KJ_ASSERT_NONNULL(vfs->resolve(env.js, "file:///c"_url));
    KJ_EXPECT(resolved.get<workerd::FsError>() == workerd::FsError::SYMLINK_DEPTH_EXCEEDED);

    // And while we're at it, let's check that a symlink can be removed
    KJ_EXPECT(tempDir->remove(env.js, kj::Path({"a"})).get<bool>());
    // Removing the symlink means that the cycle is broken and a resolve for
    // c or b should return kj::none.
    KJ_EXPECT(vfs->resolve(env.js, "file:///a"_url) == kj::none);
    KJ_EXPECT(vfs->resolve(env.js, "file:///b"_url) == kj::none);
    KJ_EXPECT(vfs->resolve(env.js, "file:///c"_url) == kj::none);
  });
}

KJ_TEST("Guarding against deep non-circular symlink chains works") {
  // Regression test: a deep chain of distinct symlinks (no cycle) must not
  // cause a stack overflow. The recursion guard should reject the chain once
  // the depth limit is exceeded.
  TestFixture fixture;

  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto vfs = newVirtualFileSystem(kj::heap<FsMap>(), getTmpDirectoryImpl());

    auto maybeTemp = KJ_ASSERT_NONNULL(vfs->resolve(env.js, "file:///"_url));
    auto& tempDir = maybeTemp.get<kj::Rc<Directory>>();

    // Create a target file at the end of the chain.
    auto targetResult = KJ_ASSERT_NONNULL(tempDir->tryOpen(
        env.js, kj::Path({"target"}), Directory::OpenOptions{.createAs = FsType::FILE}));
    auto& targetFile = targetResult.get<kj::Rc<File>>();
    KJ_EXPECT(targetFile->write(env.js, 0, "hello"_kjb).get<uint32_t>() == 5);

    // Build a chain of 300 distinct symlinks: link_0 -> link_1 -> ... -> link_299 -> target.
    // This exceeds the depth limit (256) without forming a cycle.
    constexpr int chainLen = 300;
    for (int i = chainLen - 1; i >= 0; i--) {
      kj::String target =
          i == chainLen - 1 ? kj::str("file:///target") : kj::str("file:///link_", i + 1);
      auto targetUrl = KJ_ASSERT_NONNULL(jsg::Url::tryParse(target.asPtr()));
      KJ_EXPECT(tempDir->add(env.js, kj::str("link_", i),
                    vfs->newSymbolicLink(env.js, targetUrl)) == kj::none);
    }

    // Resolving a link near the end of the chain should succeed (under the limit).
    KJ_ASSERT_NONNULL(vfs->resolve(env.js, "file:///link_299"_url));

    // Resolving from the start of the chain must fail with SYMLINK_DEPTH_EXCEEDED,
    // not crash with a stack overflow.
    auto resolved = KJ_ASSERT_NONNULL(vfs->resolve(env.js, "file:///link_0"_url));
    KJ_EXPECT(resolved.get<workerd::FsError>() == workerd::FsError::SYMLINK_DEPTH_EXCEEDED);

    // stat should also fail gracefully.
    auto resolvedStat = KJ_ASSERT_NONNULL(vfs->resolveStat(env.js, "file:///link_0"_url));
    KJ_EXPECT(resolvedStat.get<workerd::FsError>() == workerd::FsError::SYMLINK_DEPTH_EXCEEDED);
  });
}

KJ_TEST("Links in the middle of a path are followed when the last one isn't") {
  TestFixture fixture;

  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto vfs = newVirtualFileSystem(kj::heap<FsMap>(), getTmpDirectoryImpl());
    auto maybeTemp = KJ_ASSERT_NONNULL(vfs->resolve(env.js, "file:///"_url));
    auto& tempDir = maybeTemp.get<kj::Rc<Directory>>();

    // /store/pkg/{file, main -> /store/pkg/file}, /pkg -> /store/pkg, /again -> /pkg.
    KJ_ASSERT_NONNULL(tempDir->tryOpen(env.js, kj::Path({"store", "pkg", "file"}),
        Directory::OpenOptions{.createAs = FsType::FILE}));
    auto maybePkg = KJ_ASSERT_NONNULL(vfs->resolve(env.js, "file:///store/pkg"_url));
    auto& pkgDir = maybePkg.get<kj::Rc<Directory>>();
    KJ_EXPECT(pkgDir->add(env.js, "main",
                  vfs->newSymbolicLink(env.js, "file:///store/pkg/file"_url)) == kj::none);
    KJ_EXPECT(tempDir->add(env.js, "pkg", vfs->newSymbolicLink(env.js, "file:///store/pkg"_url)) ==
        kj::none);
    KJ_EXPECT(
        tempDir->add(env.js, "again", vfs->newSymbolicLink(env.js, "file:///pkg"_url)) == kj::none);

    auto noFollow = VirtualFileSystem::ResolveOptions{.followLinks = false};
    auto file = KJ_ASSERT_NONNULL(vfs->resolve(env.js, "file:///again/file"_url, noFollow));
    KJ_EXPECT(file.is<kj::Rc<File>>());
    auto main = KJ_ASSERT_NONNULL(vfs->resolve(env.js, "file:///again/main"_url, noFollow));
    KJ_EXPECT(main.is<kj::Rc<SymbolicLink>>());
    // The last component is still not followed.
    auto pkg = KJ_ASSERT_NONNULL(vfs->resolve(env.js, "file:///again"_url, noFollow));
    KJ_EXPECT(pkg.is<kj::Rc<SymbolicLink>>());
    KJ_EXPECT(vfs->resolve(env.js, "file:///again/missing"_url, noFollow) == kj::none);
  });
}

KJ_TEST("VirtualFileSystem::realpath follows every link in the path") {
  TestFixture fixture;

  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto vfs = newVirtualFileSystem(kj::heap<FsMap>(), getTmpDirectoryImpl());
    auto maybeTemp = KJ_ASSERT_NONNULL(vfs->resolve(env.js, "file:///"_url));
    auto& tempDir = maybeTemp.get<kj::Rc<Directory>>();

    KJ_ASSERT_NONNULL(tempDir->tryOpen(env.js, kj::Path({"store", "pkg", "file"}),
        Directory::OpenOptions{.createAs = FsType::FILE}));
    auto link = [&](kj::StringPtr name, const jsg::Url& target) {
      KJ_EXPECT(tempDir->add(env.js, name, vfs->newSymbolicLink(env.js, target)) == kj::none);
    };
    link("pkg", "file:///store/pkg"_url);
    link("again", "file:///pkg"_url);
    link("filelink", "file:///store/pkg/file"_url);
    link("back", "file:///again/file"_url);
    link("dangling", "file:///nowhere"_url);
    link("loop1", "file:///loop2"_url);
    link("loop2", "file:///loop1"_url);

    auto realpath = [&](const jsg::Url& url) -> kj::String {
      auto result = KJ_ASSERT_NONNULL(vfs->realpath(env.js, url));
      return result.get<kj::Path>().toString(true);
    };
    KJ_EXPECT(realpath("file:///"_url) == "/");
    KJ_EXPECT(realpath("file:///store/pkg/file"_url) == "/store/pkg/file");
    KJ_EXPECT(realpath("file:///pkg"_url) == "/store/pkg");
    KJ_EXPECT(realpath("file:///again"_url) == "/store/pkg");
    KJ_EXPECT(realpath("file:///again/file"_url) == "/store/pkg/file");
    KJ_EXPECT(realpath("file:///filelink"_url) == "/store/pkg/file");
    // A link whose target itself goes through two more links.
    KJ_EXPECT(realpath("file:///back"_url) == "/store/pkg/file");
    // A path may pass through the same link more than once.
    auto maybePkg = KJ_ASSERT_NONNULL(vfs->resolve(env.js, "file:///store/pkg"_url));
    KJ_EXPECT(maybePkg.get<kj::Rc<Directory>>()->add(env.js, "twice",
                  vfs->newSymbolicLink(env.js, "file:///pkg/file"_url)) == kj::none);
    KJ_EXPECT(realpath("file:///again/twice"_url) == "/store/pkg/file");

    KJ_EXPECT(vfs->realpath(env.js, "file:///dangling"_url) == kj::none);
    KJ_EXPECT(vfs->realpath(env.js, "file:///again/missing"_url) == kj::none);
    // A file in the middle of the path doesn't resolve, link or not.
    KJ_EXPECT(vfs->realpath(env.js, "file:///filelink/x"_url) == kj::none);
    KJ_EXPECT(vfs->realpath(env.js, "file:///store/pkg/file/x"_url) == kj::none);

    auto loop = KJ_ASSERT_NONNULL(vfs->realpath(env.js, "file:///loop1/x"_url));
    KJ_EXPECT(loop.get<FsError>() == FsError::SYMLINK_DEPTH_EXCEEDED);
  });
}

KJ_TEST("Module names exceeding max bundle path depth are skipped") {
  // Regression test for AUTOVULN-CLOUDFLARE-WORKERD-104: an attacker-controlled
  // module name with deeply nested path segments (e.g. "a/".repeat(100000) + "x.txt")
  // could cause stack exhaustion via recursive directory building.
  TestFixture fixture;

  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    kj::Vector<WorkerSource::Module> modules(3);

    // A normal module that should be included.
    modules.add(WorkerSource::Module{
      .name = "ok/module.js"_kj,
      .content = WorkerSource::EsModule{.body = "export default 1;"_kj},
    });

    kj::Vector<char> atLimit;
    for (size_t i = 0; i < 255; i++) {
      atLimit.addAll(kj::StringPtr("d/"));
    }
    atLimit.addAll(kj::StringPtr("leaf.txt"));
    atLimit.add('\0');
    kj::StringPtr atLimitName(atLimit.begin(), atLimit.size() - 1);
    modules.add(WorkerSource::Module{
      .name = atLimitName,
      .content = WorkerSource::EsModule{.body = "export default 2;"_kj},
    });

    kj::Vector<char> overLimit;
    for (size_t i = 0; i < 2000; i++) {
      overLimit.addAll(kj::StringPtr("x/"));
    }
    overLimit.addAll(kj::StringPtr("leaf.txt"));
    overLimit.add('\0');
    kj::StringPtr overLimitName(overLimit.begin(), overLimit.size() - 1);
    modules.add(WorkerSource::Module{
      .name = overLimitName,
      .content = WorkerSource::EsModule{.body = "export default 3;"_kj},
    });

    auto config = WorkerSource(WorkerSource::ModulesSource{
      .mainModule = "ok/module.js"_kj,
      .modules = modules.releaseAsArray(),
    });
    auto dir = getBundleDirectory(config);

    // The normal module should be accessible.
    KJ_REQUIRE_NONNULL(dir->tryOpen(env.js, kj::Path({"ok", "module.js"})));

    // The 256-segment module should be accessible — build the lookup path.
    kj::Vector<kj::String> atLimitSegments;
    for (size_t i = 0; i < 255; i++) {
      atLimitSegments.add(kj::str("d"));
    }
    atLimitSegments.add(kj::str("leaf.txt"));
    kj::Path atLimitPath(atLimitSegments.releaseAsArray());
    KJ_REQUIRE_NONNULL(dir->tryOpen(env.js, atLimitPath));

    // The too deep module should have been skipped entirely. Verify that
    // it is not reachable. We just need to check that the leaf doesn't exist —
    // if the module was skipped, looking up any part of the deep path will
    // return none.
    kj::Vector<kj::String> overLimitSegments;
    for (size_t i = 0; i < 2000; i++) {
      overLimitSegments.add(kj::str("x"));
    }
    overLimitSegments.add(kj::str("leaf.txt"));
    kj::Path overLimitPath(overLimitSegments.releaseAsArray());
    KJ_EXPECT(dir->tryOpen(env.js, overLimitPath) == kj::none);
  });
}

KJ_TEST("Bundle module names are stored decoded") {
  TestFixture fixture;

  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    kj::Vector<WorkerSource::Module> modules(2);
    modules.add(WorkerSource::Module{
      .name = "main.js"_kj,
      .content = WorkerSource::EsModule{.body = "export default 1;"_kj},
    });
    modules.add(WorkerSource::Module{
      .name = "sp ace/\xc3\xa5.js"_kj,
      .content = WorkerSource::EsModule{.body = "export default 2;"_kj},
    });
    auto config = WorkerSource(WorkerSource::ModulesSource{
      .mainModule = "main.js"_kj,
      .modules = modules.releaseAsArray(),
    });
    auto dir = getBundleDirectory(config);

    KJ_REQUIRE_NONNULL(dir->tryOpen(env.js, kj::Path({"sp ace", "\xc3\xa5.js"})));
    KJ_EXPECT(dir->tryOpen(env.js, kj::Path({"sp%20ace"})) == kj::none);
  });
}

KJ_TEST("Deep directory chains do not overflow the stack on open, stat, remove, or destruction") {
  TestFixture fixture;

  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto vfs = newVirtualFileSystem(kj::heap<FsMap>(), getTmpDirectoryImpl());
    auto maybeRoot = KJ_ASSERT_NONNULL(vfs->resolve(env.js, "file:///"_url));
    auto& rootDir = maybeRoot.get<kj::Rc<Directory>>();

    // A directory refuses to add itself as an entry.
    auto selfDir = Directory::newWritable(env.js);
    KJ_EXPECT(selfDir->add(env.js, "self", selfDir.addRef()) == FsError::INVALID_PATH);

    auto first = Directory::newWritable(env.js);
    auto second = Directory::newWritable(env.js);
    KJ_EXPECT(first->add(env.js, "child", selfDir.addRef()) == kj::none);
    KJ_EXPECT(second->add(env.js, "other", selfDir.addRef()) == FsError::NOT_PERMITTED);
    KJ_EXPECT(first->rename(env.js, "child", *second, "bad/name") == FsError::INVALID_PATH);
    KJ_EXPECT(selfDir->add(env.js, "cycle", first.addRef()) == FsError::INVALID_PATH);
    KJ_EXPECT(first->rename(env.js, "child", *second, "other") == kj::none);
    // Only the new parent would create a cycle after the move.
    KJ_EXPECT(selfDir->add(env.js, "cycle", second.addRef()) == FsError::INVALID_PATH);
    KJ_EXPECT(selfDir->add(env.js, "former-parent", first.addRef()) == kj::none);
    KJ_EXPECT(second->remove(env.js, kj::Path({"other"}), {}).get<FsError>() == FsError::NOT_EMPTY);
    KJ_EXPECT(first->add(env.js, "cycle", second.addRef()) == FsError::INVALID_PATH);
    KJ_EXPECT(second->remove(env.js, kj::Path({"other"}), {.recursive = true}).get<bool>());
    KJ_EXPECT(second->add(env.js, "again", selfDir.addRef()) == kj::none);

    constexpr size_t kDepth = 25000;
    kj::Vector<kj::String> segments(kDepth + 1);
    for (size_t i = 0; i < kDepth; i++) {
      segments.add(kj::str("d"));
    }
    segments.add(kj::str("leaf.txt"));
    kj::Path deepPath(segments.releaseAsArray());

    auto created = KJ_ASSERT_NONNULL(
        rootDir->tryOpen(env.js, deepPath, Directory::OpenOptions{.createAs = FsType::FILE}));
    KJ_EXPECT(created.is<kj::Rc<File>>());

    auto statted = KJ_ASSERT_NONNULL(rootDir->stat(env.js, deepPath));
    KJ_EXPECT(statted.get<Stat>().type == FsType::FILE);

    auto opened = KJ_ASSERT_NONNULL(rootDir->tryOpen(env.js, deepPath, {}));
    KJ_EXPECT(opened.get<kj::Rc<File>>().get() == created.get<kj::Rc<File>>().get());
    KJ_EXPECT(rootDir->remove(env.js, deepPath, {}).get<bool>());
    KJ_EXPECT(rootDir->tryOpen(env.js, deepPath, {}) == kj::none);

    // Hold a strong reference to a child directory while its parent is removed and destroyed,
    // verifying that parent teardown clears the child's back-pointer cleanly.
    auto midNode =
        KJ_ASSERT_NONNULL(rootDir->tryOpen(env.js, kj::Path({"d", "d"}), Directory::OpenOptions{}));
    auto midDir = kj::mv(midNode.get<kj::Rc<Directory>>());
    KJ_EXPECT(rootDir->add(env.js, "saved", midDir.addRef()) == FsError::NOT_PERMITTED);

    KJ_EXPECT(rootDir->remove(env.js, kj::Path({"d"}), {.recursive = true}).get<bool>());
    KJ_EXPECT(rootDir->stat(env.js, deepPath) == kj::none);
    KJ_EXPECT(rootDir->add(env.js, "saved", midDir.addRef()) == kj::none);
  });
}

}  // namespace
}  // namespace workerd
