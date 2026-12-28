// Copyright (c) 2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "sentry.h"
#include "sqlite.h"

#include <workerd/util/autogate.h>

#include <fcntl.h>
#include <sqlite3.h>

#include <kj/refcount.h>
#include <kj/test.h>
#include <kj/thread.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>

#if _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace workerd {
namespace {

struct GlobalInit {
  GlobalInit() {
    installSqliteCustomAllocator();
  }
};

static GlobalInit init;

// Initialize the database with some data.
void setupSql(SqliteDatabase& db) {
  // TODO(sqlite): Do this automatically and don't permit it via run().
  db.run("PRAGMA journal_mode=WAL;");

  {
    auto query = db.run(R"(
      CREATE TABLE people (
        id INTEGER PRIMARY KEY,
        name TEXT NOT NULL,
        email TEXT NOT NULL UNIQUE
      );

      INSERT INTO people (id, name, email)
      VALUES (?, ?, ?),
            (?, ?, ?);
    )",
        123, "Bob"_kj, "bob@example.com"_kj, 321, "Alice"_kj, "alice@example.com"_kj);

    KJ_EXPECT(query.changeCount() == 2);
  }
}

// Do some read-only queries on `db` to check that it's in the state that `setupSql()` ought to
// have left it in.
void checkSql(SqliteDatabase& db) {
  {
    auto query = db.run("SELECT * FROM people ORDER BY name");

    KJ_ASSERT(!query.isDone());
    KJ_ASSERT(query.columnCount() == 3);
    KJ_EXPECT(query.getInt(0) == 321);
    KJ_EXPECT(query.getText(1) == "Alice");
    KJ_EXPECT(query.getText(2) == "alice@example.com");

    query.nextRow();
    KJ_ASSERT(!query.isDone());
    KJ_EXPECT(query.getInt(0) == 123);
    KJ_EXPECT(query.getText(1) == "Bob");
    KJ_EXPECT(query.getText(2) == "bob@example.com");

    query.nextRow();
    KJ_EXPECT(query.isDone());
  }

  {
    auto query = db.run("SELECT * FROM people WHERE people.id = ?", 123l);

    KJ_ASSERT(!query.isDone());
    KJ_ASSERT(query.columnCount() == 3);
    KJ_EXPECT(query.getInt(0) == 123);
    KJ_EXPECT(query.getText(1) == "Bob");
    KJ_EXPECT(query.getText(2) == "bob@example.com");

    query.nextRow();
    KJ_EXPECT(query.isDone());
  }

  {
    auto query = db.run("SELECT * FROM people WHERE people.name = ?", "Alice"_kj);

    KJ_ASSERT(!query.isDone());
    KJ_ASSERT(query.columnCount() == 3);
    KJ_EXPECT(query.getInt(0) == 321);
    KJ_EXPECT(query.getText(1) == "Alice");
    KJ_EXPECT(query.getText(2) == "alice@example.com");

    query.nextRow();
    KJ_EXPECT(query.isDone());
  }
}

class MockSqliteObserver: public SqliteObserver {
 public:
  struct Event {
    kj::Maybe<kj::String> queryStatement;
    uint64_t queryRowsRead;
    uint64_t queryRowsWritten;
    kj::Duration queryLatency;
    uint64_t dbWalBytesWritten;
    int queryError;
    int extendedErrorCode;
    bool isInternalQuery;
    kj::Maybe<kj::String> queryErrorDescription;
    kj::Maybe<SqliteQueryId> queryId;
  };

  uint64_t rowsRead = 0;
  uint64_t rowsWritten = 0;
  kj::Vector<Event> events;

  void addQueryStats(uint64_t read, uint64_t written) override {
    rowsRead += read;
    rowsWritten += written;
  }

  void reportQueryEvent(kj::Maybe<kj::String> queryStatement,
      uint64_t queryRowsRead,
      uint64_t queryRowsWritten,
      kj::Duration queryLatency,
      uint64_t dbWalBytesWritten,
      int queryError,
      int extendedErrorCode,
      bool isInternalQuery,
      kj::Maybe<kj::String> queryErrorDescription,
      kj::Maybe<uint64_t> queryId) override {
    events.add(Event{
      .queryStatement = kj::mv(queryStatement),
      .queryRowsRead = queryRowsRead,
      .queryRowsWritten = queryRowsWritten,
      .queryLatency = queryLatency,
      .dbWalBytesWritten = dbWalBytesWritten,
      .queryError = queryError,
      .extendedErrorCode = extendedErrorCode,
      .isInternalQuery = isInternalQuery,
      .queryErrorDescription = kj::mv(queryErrorDescription),
      .queryId = queryId,
    });
  }
};

class DefaultRegulatorForTest: public SqliteDatabase::Regulator {
 public:
  bool isAllowedName(kj::StringPtr name) const override {
    return name.size() < 4 || sqlite3_strnicmp(name.begin(), "_cf_", 4) != 0;
  }
};
static constexpr DefaultRegulatorForTest DEFAULT_REGULATOR_FOR_TEST;

KJ_TEST("SQLite backed by in-memory directory") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);

  {
    SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

    setupSql(db);
    checkSql(db);

    {
      auto files = dir->listNames();
      KJ_ASSERT(files.size() == 2);
      KJ_EXPECT(files[0] == "foo");
      KJ_EXPECT(files[1] == "foo-wal");
    }
  }

  {
    auto files = dir->listNames();
    KJ_ASSERT(files.size() == 1);
    KJ_EXPECT(files[0] == "foo");
  }

  // Open it again and make sure the data is still there!
  {
    SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::MODIFY);

    checkSql(db);
  }

  // Check read-only-mode.
  {
    SqliteDatabase db(vfs, kj::Path({"foo"}));
    checkSql(db);
    KJ_EXPECT_THROW_MESSAGE("attempt to write a readonly database",
        db.run("INSERT INTO people (id, name, email) VALUES (?, ?, ?);", 234, "Carol"_kj,
            "carol@example.com"));
  }
}

class TempDirOnDisk {
 public:
  TempDirOnDisk() {}
  ~TempDirOnDisk() noexcept(false) {
    dir = nullptr;
    disk->getRoot().remove(path);
  }

  const kj::Directory* operator->() {
    return dir;
  }
  const kj::Directory& operator*() {
    return *dir;
  }

 private:
  kj::Own<kj::Filesystem> disk = kj::newDiskFilesystem();
  kj::Path path = makeTmpPath();
  kj::Own<const kj::Directory> dir = disk->getRoot().openSubdir(path, kj::WriteMode::MODIFY);

  kj::Path makeTmpPath() {
    const char* tmpDir = getenv("TEST_TMPDIR");
    kj::String pathStr =
        kj::str(tmpDir != nullptr ? tmpDir : "/var/tmp", "/workerd-sqlite-test.XXXXXX");
#if _WIN32
    if (_mktemp(pathStr.begin()) == nullptr) {
      KJ_FAIL_SYSCALL("_mktemp", errno, pathStr);
    }
    auto path = disk->getCurrentPath().evalNative(pathStr);
    disk->getRoot().openSubdir(
        path, kj::WriteMode::CREATE | kj::WriteMode::MODIFY | kj::WriteMode::CREATE_PARENT);
    return path;
#else
    if (mkdtemp(pathStr.begin()) == nullptr) {
      KJ_FAIL_SYSCALL("mkdtemp", errno, pathStr);
    }
    return disk->getCurrentPath().evalNative(pathStr);
#endif
  }
};

KJ_TEST("SQLite backed by real disk") {
  // Well, I made it possible to use an in-memory directory so that unit tests wouldn't have to
  // use real disk. But now I have to test that it does actually work on real disk. So here we are,
  // in a unit test, using real disk.

  TempDirOnDisk dir;
  SqliteDatabase::Vfs vfs(*dir);

  {
    SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

    setupSql(db);
    checkSql(db);

    {
      auto files = dir->listNames();
      KJ_ASSERT(files.size() == 3);
      KJ_EXPECT(files[0] == "foo");
      KJ_EXPECT(files[1] == "foo-shm");
      KJ_EXPECT(files[2] == "foo-wal");
    }
  }

  {
    auto files = dir->listNames();
    KJ_ASSERT(files.size() == 1);
    KJ_EXPECT(files[0] == "foo");
  }

  // Open it again and make sure the data is still there!
  {
    SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::MODIFY);

    checkSql(db);
  }

  // Check read-only-mode.
  {
    SqliteDatabase db(vfs, kj::Path({"foo"}));

    checkSql(db);
    KJ_EXPECT_THROW_MESSAGE("attempt to write a readonly database",
        db.run("INSERT INTO people (id, name, email) VALUES (?, ?, ?);", 234, "Carol"_kj,
            "carol@example.com"));
  }
}

// Tests that a read-only database client picks up changes made to the database by a read/write
// client.
void doReadOnlyUpdateTest(const kj::Directory& dir) {
  SqliteDatabase::Vfs vfs(dir);

  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  setupSql(db);
  checkSql(db);

  SqliteDatabase rodb(vfs, kj::Path({"foo"}));
  checkSql(rodb);

  uint64_t startWalSize = 0;
  {
    auto file = KJ_ASSERT_NONNULL(dir.tryOpenFile(kj::Path({"foo-wal"})));
    startWalSize = file->stat().size;
  }

  db.run("INSERT INTO people (id, name, email) VALUES (?, ?, ?);", 234, "Carol"_kj,
      "carol@example.com");

  {
    // Make sure there's we added some WAL, since that's where the read-only database will have to
    // read new rows from.
    auto file = KJ_ASSERT_NONNULL(dir.tryOpenFile(kj::Path({"foo-wal"})));
    KJ_EXPECT(file->stat().size > startWalSize);
  }

  {
    auto query = db.run("SELECT COUNT(*) FROM people");
    KJ_EXPECT(query.getInt(0) == 3);
  }

  {
    auto query = rodb.run("SELECT COUNT(*) FROM people");
    KJ_EXPECT(query.getInt(0) == 3);
  }
}

KJ_TEST("Read-only database picks up on changes from mutable database (in-memory)") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  doReadOnlyUpdateTest(*dir);
}

KJ_TEST("Read-only database picks up on changes from mutable database (on-disk)") {
#if !_WIN32
  // doReadOnlyUpdateTest triggers the subsequent error in our memory metering because it creates
  // two databases in the same thread. This will not happen in production. The on-disk test variant
  // is impacted because it uses SQLite's native OS VFS, which can enable shared memory.
  KJ_EXPECT_LOG(ERROR, "sqliteMemFree would have triggered a memoryBytes underflow.");
#endif
  TempDirOnDisk dir;
  doReadOnlyUpdateTest(*dir);
}

KJ_TEST("In-memory read-only crash regression") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);

  {
    SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);
    setupSql(db);
    checkSql(db);
  }

  // When using the in-memory file system, if we first create a read-only database
  kj::Maybe<SqliteDatabase> rodb;
  rodb.emplace(vfs, kj::Path({"foo"}));
  checkSql(KJ_ASSERT_NONNULL(rodb));

  // then create a read/write database
  kj::Maybe<SqliteDatabase> db;
  db.emplace(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);
  checkSql(KJ_ASSERT_NONNULL(db));

  // then write into the read/write database:
  KJ_ASSERT_NONNULL(db).run("INSERT INTO people (id, name, email) VALUES (?, ?, ?);", 234,
      "Carol"_kj, "carol@example.com");

  // we can destroy the read/write database with no problems,
  db = kj::none;

  // but we would crash when destroying the read-only database:
  rodb = kj::none;
}

// Tests that concurrent database clients don't clobber each other. This verifies that the
// LockManager interface is able to protect concurrent access and that our default implementation
// works.
void doLockTest(bool walMode) {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);

  auto expectBusy = [](const kj::Exception& e) {
    KJ_EXPECT(e.getDescription().contains("database is locked"), e);
    KJ_EXPECT(!e.getDescription().contains("NOSENTRY"), e);
    auto sentryTag = KJ_ASSERT_NONNULL(e.getDetail(SENTRY_TAG_DETAIL_ID));
    KJ_EXPECT(sentryTag.asChars() == "NOSENTRY"_kj, e);
  };

  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  if (walMode) {
    db.run("PRAGMA journal_mode=WAL;");
  }

  db.run(R"(
    CREATE TABLE foo (
      id INTEGER PRIMARY KEY,
      counter INTEGER
    );

    INSERT INTO foo VALUES (0, 1)
  )");

  static constexpr char GET_COUNT[] = "SELECT counter FROM foo WHERE id = 0";
  static constexpr char INCREMENT[] = "UPDATE foo SET counter = counter + 1 WHERE id = 0";

  KJ_EXPECT(db.run(GET_COUNT).getInt(0) == 1);

  // Concurrent write allowed, as long as we're not writing at the same time.
  // Deliberately not assigning this to a variable: We want to create a thread and join it
  // immediately.
  // NOLINTNEXTLINE(bugprone-unused-raii)
  kj::Thread([&vfs = vfs]() noexcept {
    SqliteDatabase db2(vfs, kj::Path({"foo"}), kj::WriteMode::MODIFY);
    KJ_EXPECT(db2.run(GET_COUNT).getInt(0) == 1);
    db2.run(INCREMENT);
    KJ_EXPECT(db2.run(GET_COUNT).getInt(0) == 2);
  });

  KJ_EXPECT(db.run(GET_COUNT).getInt(0) == 2);

  std::atomic<bool> stop = false;
  std::atomic<uint> counter = 2;

  {
    // Arrange for two threads to increment in a loop simultaneously. Eventually one will fail with
    // a conflict.
    kj::Thread thread([&vfs = vfs, &stop, &counter, &expectBusy]() noexcept {
      KJ_DEFER(stop.store(true, std::memory_order_relaxed););
      SqliteDatabase db2(vfs, kj::Path({"foo"}), kj::WriteMode::MODIFY);
      while (!stop.load(std::memory_order_relaxed)) {
        KJ_IF_SOME(e, kj::runCatchingExceptions([&]() {
          db2.run(INCREMENT);
          counter.fetch_add(1, std::memory_order_relaxed);
        })) {
          expectBusy(e);
          break;
        }
      }
    });

    {
      KJ_DEFER(stop.store(true, std::memory_order_relaxed););

      while (!stop.load(std::memory_order_relaxed)) {
        KJ_IF_SOME(e, kj::runCatchingExceptions([&]() {
          db.run(INCREMENT);
          counter.fetch_add(1, std::memory_order_relaxed);
        })) {
          expectBusy(e);
          break;
        }
      }
    }
  }

  // The final value should be consistent with the number of increments that succeeded.
  KJ_EXPECT(db.run(GET_COUNT).getInt(0) == counter.load(std::memory_order_relaxed));
}

KJ_TEST("SQLite locks: rollback journal mode") {
  doLockTest(false);
}

KJ_TEST("SQLite locks: WAL mode") {
  doLockTest(true);
}

KJ_TEST("SQLite Regulator") {
  TempDirOnDisk dir;
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  class RegulatorImpl: public SqliteDatabase::Regulator {
   public:
    RegulatorImpl(kj::StringPtr blocked): blocked(blocked) {}

    bool isAllowedName(kj::StringPtr name) const override {
      if (alwaysFail) return false;
      return sqlite3_stricmp(name.cStr(), blocked.cStr()) != 0;
    }

    bool alwaysFail = false;

   private:
    kj::StringPtr blocked;
  };

  db.run(R"(
    CREATE TABLE foo(value INTEGER);
    CREATE TABLE bar(value INTEGER);
    INSERT INTO foo VALUES (123);
    INSERT INTO bar VALUES (456);
  )");

  static RegulatorImpl noFoo("foo");
  static RegulatorImpl noBar("bar");

  // We can prepare and run statements that comply with the regulator.
  auto getFoo = db.prepare(noBar, "SELECT value FROM foo");
  auto getBar = db.prepare(noFoo, "SELECT value FROM bar");

  KJ_EXPECT(getFoo.run().getInt(0) == 123);
  KJ_EXPECT(getBar.run().getInt(0) == 456);

  // Trying to prepare a statement that violates the regulator fails.
  KJ_EXPECT_THROW_MESSAGE(
      "access to foo.value is prohibited", db.prepare(noFoo, "SELECT value FROM foo"));

  // If we create a new table, all statements must be re-prepared, which re-runs the regulator.
  // Make sure that works.
  db.run("CREATE TABLE baz(value INTEGER)");

  KJ_EXPECT(getFoo.run().getInt(0) == 123);

  // Let's screw with SQLite and make the regulator fail on re-run to see what happens.
  noFoo.alwaysFail = true;
  KJ_EXPECT_THROW_MESSAGE(
      "access to bar.value is prohibited", KJ_EXPECT(getBar.run().getInt(0) == 456));
}

KJ_TEST("SQLite onWrite callback") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  bool sawWrite = false;
  db.onWrite([&](bool allowUnconfirmed) { sawWrite = true; });

  setupSql(db);
  KJ_EXPECT(sawWrite);
  sawWrite = false;

  checkSql(db);
  KJ_EXPECT(!sawWrite);  // checkSql() only does reads

  // Test for bug where the write callback would only be called for the last statement in a
  // multi-statement execution.
  auto q = db.run(R"(
    INSERT INTO people (id, name, email) VALUES (12321, "Eve", "eve@example.com");
    SELECT COUNT(*) FROM people;
  )");
  KJ_EXPECT(q.getInt(0) == 3);
  KJ_EXPECT(sawWrite);
}

struct RowCounts {
  uint64_t found;
  uint64_t read;
  uint64_t written;
};

template <typename... Params>
RowCounts countRowsTouched(SqliteDatabase& db,
    SqliteDatabase::StaticRegulator regulator,
    kj::StringPtr sqlCode,
    Params... bindParams) {
  uint64_t rowsFound = 0;

  // Runs a query; retrieves and discards all the data.
  auto query = db.run({.regulator = regulator}, sqlCode, bindParams...);
  while (!query.isDone()) {
    rowsFound++;
    query.nextRow();
  }

  return {.found = rowsFound, .read = query.getRowsRead(), .written = query.getRowsWritten()};
}

template <typename... Params>
RowCounts countRowsTouched(SqliteDatabase& db, kj::StringPtr sqlCode, Params... bindParams) {
  return countRowsTouched(db, SqliteDatabase::TRUSTED, sqlCode, kj::fwd<Params>(bindParams)...);
}

KJ_TEST("SQLite read row counters (basic)") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  db.run(R"(
    CREATE TABLE things (
      id INTEGER PRIMARY KEY,
      unindexed_int INTEGER,
      value TEXT
    );
  )");

  constexpr int dbRowCount = 1000;
  auto insertStmt = db.prepare("INSERT INTO things (id, unindexed_int, value) VALUES (?, ?, ?)");
  for (int i = 0; i < dbRowCount; i++) {
    auto query = insertStmt.run(i, i * 1000, kj::str("value", i));
    KJ_EXPECT(query.getRowsRead() == 1);
    KJ_EXPECT(query.getRowsWritten() == 1);
  }

  // Sanity check that the inserts worked.
  {
    auto getCount = db.prepare("SELECT COUNT(*) FROM things");
    KJ_EXPECT(getCount.run().getInt(0) == dbRowCount);
  }

  // Selecting all the rows reads all the rows.
  {
    RowCounts stats = countRowsTouched(db, "SELECT * FROM things");
    KJ_EXPECT(stats.found == dbRowCount);
    KJ_EXPECT(stats.read == dbRowCount);
    KJ_EXPECT(stats.written == 0);
  }

  // Selecting one row using an index reads one row.
  {
    RowCounts stats = countRowsTouched(db, "SELECT * FROM things WHERE id=?", 5);
    KJ_EXPECT(stats.found == 1);
    KJ_EXPECT(stats.read == 1);
    KJ_EXPECT(stats.written == 0);
  }

  // Selecting one row using an index reads one row, even if that row is in the middle of the table.
  {
    RowCounts stats = countRowsTouched(db, "SELECT * FROM things WHERE id=?", dbRowCount / 2);
    KJ_EXPECT(stats.found == 1);
    KJ_EXPECT(stats.read == 1);
    KJ_EXPECT(stats.written == 0);
  }

  // Selecting a row by an unindexed value reads the whole table.
  {
    RowCounts stats = countRowsTouched(db, "SELECT * FROM things WHERE unindexed_int = ?", 5000);
    KJ_EXPECT(stats.found == 1);
    KJ_EXPECT(stats.read == dbRowCount);
    KJ_EXPECT(stats.written == 0);
  }

  // Selecting an unindexed aggregate scans all the rows, which counts as reading them.
  {
    RowCounts stats = countRowsTouched(db, "SELECT MAX(unindexed_int) FROM things");
    KJ_EXPECT(stats.found == 1);
    KJ_EXPECT(stats.read == dbRowCount);
    KJ_EXPECT(stats.written == 0);
  }

  // Selecting an indexed aggregate can use the index, so it only reads the row it found.
  {
    RowCounts stats = countRowsTouched(db, "SELECT MIN(id) FROM things");
    KJ_EXPECT(stats.found == 1);
    KJ_EXPECT(stats.read == 1);
    KJ_EXPECT(stats.written == 0);
  }

  // Selecting with a limit only reads the returned rows.
  {
    RowCounts stats = countRowsTouched(db, "SELECT * FROM things LIMIT 5");
    KJ_EXPECT(stats.found == 5);
    KJ_EXPECT(stats.read == 5);
    KJ_EXPECT(stats.written == 0);
  }
}

KJ_TEST("SQLite write row counters (basic)") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  db.run(R"(
    CREATE TABLE things (
      id INTEGER PRIMARY KEY
    );
  )");

  db.run(R"(
    CREATE TABLE unindexed_things (
      id INTEGER
    );
  )");

  // Inserting a row counts as one row written.
  {
    RowCounts stats = countRowsTouched(db, "INSERT INTO unindexed_things (id) VALUES (?)", 1);
    KJ_EXPECT(stats.read == 0);
    KJ_EXPECT(stats.written == 1);
  }

  // Inserting a row into a table with a primary key will also do a read (to ensure there's no
  // duplicate PK).
  {
    RowCounts stats = countRowsTouched(db, "INSERT INTO things (id) VALUES (?)", 1);
    KJ_EXPECT(stats.read == 1);
    KJ_EXPECT(stats.written == 1);
  }

  // Deleting a row counts as a write.
  {
    RowCounts stats = countRowsTouched(db, "INSERT INTO things (id) VALUES (?)", 123);
    KJ_EXPECT(stats.written == 1);

    stats = countRowsTouched(db, "DELETE FROM things WHERE id=?", 123);
    KJ_EXPECT(stats.read == 1);
    KJ_EXPECT(stats.written == 1);
  }

  // Deleting nothing is not a write.
  {
    RowCounts stats = countRowsTouched(db, "DELETE FROM things WHERE id=?", 998877112233);
    KJ_EXPECT(stats.written == 0);
  }

  // Inserting many things is many writes.
  {
    db.run("DELETE FROM things");
    db.run("INSERT INTO things (id) VALUES (1)");
    db.run("INSERT INTO things (id) VALUES (3)");
    db.run("INSERT INTO things (id) VALUES (5)");

    RowCounts stats =
        countRowsTouched(db, "INSERT INTO unindexed_things (id) SELECT id FROM things");
    KJ_EXPECT(stats.read == 3);
    KJ_EXPECT(stats.written == 3);
  }

  // Each updated row is a write.
  {
    db.run("DELETE FROM unindexed_things");
    db.run("INSERT INTO unindexed_things (id) VALUES (1)");
    db.run("INSERT INTO unindexed_things (id) VALUES (2)");
    db.run("INSERT INTO unindexed_things (id) VALUES (3)");
    db.run("INSERT INTO unindexed_things (id) VALUES (4)");

    RowCounts stats =
        countRowsTouched(db, "UPDATE unindexed_things SET id = id * 10 WHERE id >= 3");
    KJ_EXPECT(stats.written == 2);
  }

  // Same as above, but with an index.
  {
    db.run("DELETE FROM things");
    db.run("INSERT INTO things (id) VALUES (1)");
    db.run("INSERT INTO things (id) VALUES (2)");
    db.run("INSERT INTO things (id) VALUES (3)");
    db.run("INSERT INTO things (id) VALUES (4)");

    RowCounts stats = countRowsTouched(db, "UPDATE things SET id = id * 10 WHERE id >= 3");
    KJ_EXPECT(stats.read >= 4);  // At least one read per updated row
    KJ_EXPECT(stats.written == 2);
  }
}

KJ_TEST("SQLite read/write row counters (large row insert)") {
  // This is used to verify reading/writing a large row (bigger than the size of one page in sqlite)
  // results only in 1 read/row count as returned by the DB

  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  db.run("CREATE TABLE large_things (id INTEGER PRIMARY KEY, large_value TEXT)");

  // SQLite's default page size is 4096 bytes
  // So create a string significantly larger than that
  KJ_EXPECT(db.run("PRAGMA page_size").getInt(0) == 4096);
  kj::String largeValue = kj::str(kj::repeat('A', 100000));

  // Insert the large row
  RowCounts insertStats = countRowsTouched(
      db, "INSERT INTO large_things (id, large_value) VALUES (?, ?)", 1, kj::mv(largeValue));

  KJ_EXPECT(insertStats.found == 0);
  KJ_EXPECT(insertStats.read == 1);
  KJ_EXPECT(insertStats.written == 1);

  // Verify the insert
  auto verifyStmt = db.prepare("SELECT COUNT(*) FROM large_things");
  KJ_EXPECT(verifyStmt.run().getInt(0) == 1);

  // Read the large row
  RowCounts readStats = countRowsTouched(db, "SELECT * FROM large_things WHERE id = ?", 1);
  KJ_EXPECT(readStats.found == 1);
  KJ_EXPECT(readStats.read == 1);
  KJ_EXPECT(readStats.written == 0);
}

KJ_TEST("SQLite row counters with triggers") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  class RegulatorImpl: public SqliteDatabase::Regulator {
   public:
    RegulatorImpl() = default;

    bool isAllowedTrigger(kj::StringPtr name) const override {
      // SqliteDatabase::TRUSTED doesn't let us use triggers at all.
      return true;
    }
  };

  static RegulatorImpl regulator;

  db.run(R"(
    CREATE TABLE things (
      id INTEGER PRIMARY KEY
    );

    CREATE TABLE log (
      id INTEGER,
      verb TEXT
    );

    CREATE TRIGGER log_inserts AFTER INSERT ON things
    BEGIN
      insert into log (id, verb) VALUES (NEW.id, "INSERT");
    END;

    CREATE TRIGGER log_deletes AFTER DELETE ON things
    BEGIN
      insert into log (id, verb) VALUES (OLD.id, "DELETE");
    END;
  )");

  // Each insert incurs two writes: one for the row in `things` and one for the row in `log`.
  {
    RowCounts stats = countRowsTouched(db, regulator, "INSERT INTO things (id) VALUES (1)");
    KJ_EXPECT(stats.written == 2);
  }

  // A deletion incurs two writes: one for the row and one for the log.
  {
    db.run({.regulator = regulator}, "DELETE FROM things");
    db.run({.regulator = regulator}, "INSERT INTO things (id) VALUES (1)");
    db.run({.regulator = regulator}, "INSERT INTO things (id) VALUES (2)");
    db.run({.regulator = regulator}, "INSERT INTO things (id) VALUES (3)");

    RowCounts stats = countRowsTouched(db, regulator, "DELETE FROM things");
    KJ_EXPECT(stats.written == 6);
  }
}

KJ_TEST("DELETE with LIMIT") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  db.run(R"(
    CREATE TABLE things (
      id INTEGER PRIMARY KEY
    );
  )");

  db.run(R"(INSERT INTO things (id) VALUES (1))");
  db.run(R"(INSERT INTO things (id) VALUES (2))");
  db.run(R"(INSERT INTO things (id) VALUES (3))");
  db.run(R"(INSERT INTO things (id) VALUES (4))");
  db.run(R"(INSERT INTO things (id) VALUES (5))");
  db.run(R"(DELETE FROM things LIMIT 2)");
  auto q = db.run(R"(SELECT COUNT(*) FROM things;)");
  KJ_EXPECT(q.getInt(0) == 3);
}

KJ_TEST("setBroken() fails every query") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  db.run("CREATE TABLE things (id INTEGER PRIMARY KEY)");
  auto count = db.prepare("SELECT COUNT(*) FROM things");

  // An open transaction already holds every lock that its queries need.
  db.run("BEGIN TRANSACTION");
  db.run("INSERT INTO things VALUES (1), (2)");
  auto query = db.run("SELECT id FROM things");
  KJ_EXPECT(query.getInt(0) == 1);

  db.setBroken(KJ_EXCEPTION(FAILED, "the files are gone"));
  KJ_EXPECT_THROW_MESSAGE("the files are gone", count.run());

  db.setBroken(KJ_EXCEPTION(DISCONNECTED, "somebody else has the files"));
  KJ_EXPECT_THROW(DISCONNECTED, query.nextRow());
  KJ_EXPECT_THROW(DISCONNECTED, count.run());
  KJ_EXPECT_THROW(DISCONNECTED, db.run("SELECT COUNT(*) FROM things"));
  KJ_EXPECT_THROW(DISCONNECTED, db.prepare("SELECT COUNT(*) FROM things"));
  KJ_EXPECT_THROW(DISCONNECTED, db.run("ROLLBACK"));
}

KJ_TEST("setBroken() while a query starts") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  db.run("CREATE TABLE things (id INTEGER PRIMARY KEY)");
  auto insert = db.prepare("INSERT INTO things VALUES (1)");
  db.onWrite([&](bool) { db.setBroken(KJ_EXCEPTION(DISCONNECTED, "broke")); });

  KJ_EXPECT_THROW(DISCONNECTED, insert.run());
}

KJ_TEST("setBroken() while a query of several statements starts") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  db.run("CREATE TABLE things (id INTEGER PRIMARY KEY)");
  db.onWrite([&](bool) { db.setBroken(KJ_EXCEPTION(DISCONNECTED, "broke")); });

  KJ_EXPECT_THROW(DISCONNECTED, db.run("INSERT INTO things VALUES (1); SELECT 1"));

  // The first statement didn't run either.
  SqliteDatabase other(vfs, kj::Path({"foo"}), kj::WriteMode::MODIFY);
  KJ_EXPECT(other.run("SELECT COUNT(*) FROM things").getInt(0) == 0);
}

KJ_TEST("setBroken() while the database is being reset") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  db.run("CREATE TABLE things (id INTEGER PRIMARY KEY)");
  auto count = db.prepare("SELECT COUNT(*) FROM things");

  db.afterReset([](SqliteDatabase& db) {
    db.setBroken(KJ_EXCEPTION(DISCONNECTED, "broke"));
    KJ_FAIL_REQUIRE("the reset failed");
  });
  KJ_EXPECT_THROW_MESSAGE("the reset failed", db.reset());

  KJ_EXPECT_THROW(DISCONNECTED, count.run());
  KJ_EXPECT_THROW(DISCONNECTED, db.run("SELECT 1"));
}

KJ_TEST("reset database") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  db.run("PRAGMA journal_mode=WAL;");

  db.run("CREATE TABLE things (id INTEGER PRIMARY KEY)");

  db.run("INSERT INTO things VALUES (123)");
  db.run("INSERT INTO things VALUES (321)");

  auto stmt = db.prepare("SELECT * FROM things");

  auto query = stmt.run();
  KJ_ASSERT(!query.isDone());
  KJ_EXPECT(query.getInt(0) == 123);

  db.reset();
  db.run("PRAGMA journal_mode=WAL;");

  // The query was canceled.
  KJ_EXPECT_THROW_MESSAGE("query canceled because reset()", query.nextRow());
  KJ_EXPECT_THROW_MESSAGE("query canceled because reset()", query.getInt(0));

  // The statement doesn't work because the table is gone.
  KJ_EXPECT_THROW_MESSAGE("no such table: things: SQLITE_ERROR", stmt.run());

  // But we can recreate it.
  db.run("CREATE TABLE things (id INTEGER PRIMARY KEY)");
  db.run("INSERT INTO things VALUES (456)");

  // Now the statement works.
  {
    auto q2 = stmt.run();
    KJ_ASSERT(!q2.isDone());
    KJ_EXPECT(q2.getInt(0) == 456);
    q2.nextRow();
    KJ_EXPECT(q2.isDone());
  }
}

KJ_TEST("reset() that fails closes the new database") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  auto walPath = kj::Path({"foo-wal"});
  db.afterReset([&](SqliteDatabase& db) {
    db.run("PRAGMA journal_mode=WAL;");
    db.run("CREATE TABLE things (id INTEGER PRIMARY KEY)");
    KJ_EXPECT(dir->exists(walPath));
    KJ_FAIL_REQUIRE("can't set up the database");
  });
  KJ_EXPECT_THROW_MESSAGE("can't set up the database", db.reset());

  // SQLite deletes the WAL when the last connection is closed.
  KJ_EXPECT(!dir->exists(walPath));
  KJ_EXPECT_THROW_MESSAGE("previous reset() failed", db.run("SELECT 1"));
}

// Counts 2^21 rows 5^5 times over, which takes a row count past 2^32, all in its first step.
constexpr uint64_t HUGE_ROW_COUNT = 3125ull << 21;
constexpr kj::StringPtr HUGE_ROW_COUNT_QUERY = R"(
  WITH
    a AS NOT MATERIALIZED (
      SELECT count(*) FROM things UNION ALL SELECT count(*) FROM things
      UNION ALL SELECT count(*) FROM things UNION ALL SELECT count(*) FROM things
      UNION ALL SELECT count(*) FROM things),
    b AS NOT MATERIALIZED (
      SELECT * FROM a UNION ALL SELECT * FROM a UNION ALL SELECT * FROM a
      UNION ALL SELECT * FROM a UNION ALL SELECT * FROM a),
    c AS NOT MATERIALIZED (
      SELECT * FROM b UNION ALL SELECT * FROM b UNION ALL SELECT * FROM b
      UNION ALL SELECT * FROM b UNION ALL SELECT * FROM b),
    d AS NOT MATERIALIZED (
      SELECT * FROM c UNION ALL SELECT * FROM c UNION ALL SELECT * FROM c
      UNION ALL SELECT * FROM c UNION ALL SELECT * FROM c),
    e(n) AS NOT MATERIALIZED (
      SELECT * FROM d UNION ALL SELECT * FROM d UNION ALL SELECT * FROM d
      UNION ALL SELECT * FROM d UNION ALL SELECT * FROM d)
  SELECT sum(n) FROM e
)"_kj;

struct HugeRowCounts {
  // As reported for a statement which isn't the last in its code.
  uint64_t intermediate;
  // As returned by the last statement's Query.
  uint64_t last;
};

HugeRowCounts countHugeQueryRowsRead() {
  // The authorizer treats a CTE's name as a trigger's.
  class AllowCtesRegulator: public SqliteDatabase::Regulator {
   public:
    bool isAllowedTrigger(kj::StringPtr name) const override {
      return true;
    }
  };
  static AllowCtesRegulator regulator;

  class MaxRowsReadObserver: public SqliteObserver {
   public:
    void reportQueryEvent(kj::Maybe<kj::String> queryStatement,
        uint64_t queryRowsRead,
        uint64_t queryRowsWritten,
        kj::Duration queryLatency,
        uint64_t dbWalBytesWritten,
        int queryResult,
        int extendedErrorCode,
        bool isInternalQuery,
        kj::Maybe<kj::String> queryErrorDescription,
        kj::Maybe<uint64_t> queryId) override {
      maxRowsRead = kj::max(maxRowsRead, queryRowsRead);
    }

    uint64_t maxRowsRead = 0;
  };
  MaxRowsReadObserver observer;

  TempDirOnDisk dir;
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY,
      /*sqliteMaxMemoryBytes=*/kj::maxValue, /*sqliteMaxMemoryPerProcessBytes=*/kj::maxValue,
      observer);
  // count(*) takes a page at a time, so this is fast with large pages which all stay cached.
  db.run("PRAGMA page_size = 65536");
  db.run("PRAGMA cache_size = -65536");
  db.run("CREATE TABLE things (id INTEGER PRIMARY KEY)");
  db.run({.regulator = regulator}, R"(
    WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 2097152)
    INSERT INTO things SELECT i FROM n
  )"_kj);

  observer.maxRowsRead = 0;
  auto code = kj::str(HUGE_ROW_COUNT_QUERY, "; ", HUGE_ROW_COUNT_QUERY);
  auto query = db.run({.regulator = regulator}, code);
  while (!query.isDone()) query.nextRow();
  return {.intermediate = observer.maxRowsRead, .last = query.getRowsRead()};
}

KJ_TEST("SQLite row counts past 2^32") {
  util::Autogate::initAutogateNamesForTest({"sqlite-64bit-row-counts"_kj});
  KJ_DEFER(util::Autogate::deinitAutogate());
  auto counts = countHugeQueryRowsRead();
  KJ_EXPECT(counts.intermediate == HUGE_ROW_COUNT);
  KJ_EXPECT(counts.last == HUGE_ROW_COUNT);
}

KJ_TEST("SQLite row counts past 2^32 with the gate off") {
  util::Autogate::initAutogateNamesForTest({}, util::IgnoreAllAutogatesEnv::YES);
  KJ_DEFER(util::Autogate::deinitAutogate());
  // The low 32 bits, sign-extended.
  constexpr uint64_t WRAPPED = HUGE_ROW_COUNT - (2ull << 32);
  auto counts = countHugeQueryRowsRead();
  KJ_EXPECT(counts.intermediate == WRAPPED);
  KJ_EXPECT(counts.last == WRAPPED);
}

KJ_TEST("SQLite observer addQueryStats") {
  class TestQueryStatsRegulator: public SqliteDatabase::Regulator {
   public:
    bool shouldAddQueryStats() const override {
      return true;
    }
  };

  TempDirOnDisk dir;
  SqliteDatabase::Vfs vfs(*dir);
  MockSqliteObserver sqliteObserver = MockSqliteObserver();
  static TestQueryStatsRegulator regulator;
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY,
      /*sqliteMaxMemoryBytes=*/kj::maxValue, /*sqliteMaxMemoryPerProcessBytes=*/kj::maxValue,
      sqliteObserver);

  db.run(R"(
    CREATE TABLE things (
      id INTEGER PRIMARY KEY
    );
  )");

  // There are some rows read and written when we create the db, we offset this in the test
  int rowsReadBefore = sqliteObserver.rowsRead;
  int rowsWrittenBefore = sqliteObserver.rowsWritten;
  constexpr int dbRowCount = 3;
  {
    db.run({.regulator = regulator}, "INSERT INTO things (id) VALUES (10)");
    db.run({.regulator = regulator}, "INSERT INTO things (id) VALUES (11)");
    db.run({.regulator = regulator}, "INSERT INTO things (id) VALUES (12)");
  }
  KJ_EXPECT(sqliteObserver.rowsRead - rowsReadBefore == dbRowCount);
  KJ_EXPECT(sqliteObserver.rowsWritten - rowsWrittenBefore == dbRowCount);

  rowsReadBefore = sqliteObserver.rowsRead;
  rowsWrittenBefore = sqliteObserver.rowsWritten;
  {
    auto getCount = db.prepare(regulator, "SELECT COUNT(*) FROM things");
    KJ_EXPECT(getCount.run().getInt(0) == dbRowCount);
  }
  KJ_EXPECT(sqliteObserver.rowsRead - rowsReadBefore == dbRowCount);
  KJ_EXPECT(sqliteObserver.rowsWritten - rowsWrittenBefore == 0);

  // Verify if addQueryStats works correctly when we call query.nextRow()
  rowsReadBefore = sqliteObserver.rowsRead;
  rowsWrittenBefore = sqliteObserver.rowsWritten;
  {
    auto stmt = db.prepare(regulator, "SELECT * FROM things");
    auto query = stmt.run();
    KJ_ASSERT(!query.isDone());
    while (!query.isDone()) {
      query.nextRow();
    }
  }
  KJ_EXPECT(sqliteObserver.rowsRead - rowsReadBefore == dbRowCount);
  KJ_EXPECT(sqliteObserver.rowsWritten - rowsWrittenBefore == 0);

  // Verify system queries don't affect stats.
  rowsReadBefore = sqliteObserver.rowsRead;
  rowsWrittenBefore = sqliteObserver.rowsWritten;
  db.run("INSERT INTO things (id) VALUES (13)");
  {
    auto query = db.run("SELECT * FROM things");
    while (!query.isDone()) {
      query.nextRow();
    }
  }
  KJ_EXPECT(sqliteObserver.rowsRead == rowsReadBefore);
  KJ_EXPECT(sqliteObserver.rowsWritten == rowsWrittenBefore);

  // Verify addQueryStats works correctly when db is reset
  rowsReadBefore = sqliteObserver.rowsRead;
  rowsWrittenBefore = sqliteObserver.rowsWritten;
  {
    auto query = db.run({.regulator = regulator}, "INSERT INTO things (id) VALUES (100)");
    db.reset();
  }
  KJ_EXPECT(sqliteObserver.rowsRead - rowsReadBefore == 1);
  KJ_EXPECT(sqliteObserver.rowsWritten - rowsWrittenBefore == 1);
}

KJ_TEST("SQLite observer reportQueryEvent") {
  class TestSqliteObserver: public SqliteObserver {
   public:
    int capturedEvents = 0;

    void reportQueryEvent(kj::Maybe<kj::String> queryStatement,
        uint64_t queryRowsRead,
        uint64_t queryRowsWritten,
        kj::Duration,
        uint64_t dbWalBytesWritten,
        int queryError,
        int extendedErrorCode,
        bool isInternalQuery,
        kj::Maybe<kj::String> queryErrorDescription,
        kj::Maybe<uint64_t> queryId) override {
      KJ_IF_SOME(err, queryErrorDescription) {
        KJ_ASSERT(err.contains("query canceled because reset()"));
      }
      capturedEvents++;
    }
  };

  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  MockSqliteObserver sqliteObserver;
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY,
      /*sqliteMaxMemoryBytes=*/kj::maxValue, /*sqliteMaxMemoryPerProcessBytes=*/kj::maxValue,
      sqliteObserver);

  db.run("PRAGMA journal_mode=WAL;");

  db.run(R"(
      CREATE TABLE people (
        id INTEGER PRIMARY KEY,
        name TEXT NOT NULL,
        email TEXT NOT NULL UNIQUE
      );

      INSERT INTO people (id, name, email)
      VALUES (?, ?, ?),
             (?, ?, ?);
    )",
      123, "Bob"_kj, "bob@example.com"_kj, 321, "Alice"_kj, "alice@example.com"_kj);

  {
    auto stmt = db.prepare("SELECT * FROM people");
    auto query = stmt.run();
  }
  {
    // Expect 4 events so far: PRAGMA, CREATE, INSERT, SELECT.
    KJ_ASSERT(sqliteObserver.events.size() == 4);

    // SELECT #2 (canceled due to reset later)
    auto stmt = db.prepare("SELECT * FROM people");
    auto query = stmt.run();

    KJ_ASSERT(!query.isDone());
    KJ_EXPECT(query.getInt(0) == 123);

    db.reset();

    db.run("PRAGMA journal_mode=WAL;");

    KJ_EXPECT_THROW_MESSAGE("query canceled because reset()", query.nextRow());
    KJ_EXPECT_THROW_MESSAGE("query canceled because reset()", query.getInt(0));

    // 1 more event: PRAGMA
    KJ_ASSERT(sqliteObserver.events.size() == 5);
  }

  // Cancelled SELECT #2 emiited with an errorDesc after query goes out of scope
  KJ_ASSERT(sqliteObserver.events.size() == 6);

  // Assert that the test failed because of reset
  auto& err = KJ_ASSERT_NONNULL(sqliteObserver.events[5].queryErrorDescription);
  KJ_EXPECT(err.contains("query canceled because reset()"), err);
}

KJ_TEST("SQLite observer reportQueryEvent covers prepare failures") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  MockSqliteObserver sqliteObserver;
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY,
      /*sqliteMaxMemoryBytes=*/kj::maxValue, /*sqliteMaxMemoryPerProcessBytes=*/kj::maxValue,
      sqliteObserver);

  KJ_EXPECT_THROW_MESSAGE("no such table: table_does_not_exist: SQLITE_ERROR",
      db.run("SELECT * FROM table_does_not_exist"));

  KJ_ASSERT(sqliteObserver.events.size() == 1);

  auto& event = sqliteObserver.events[0];
  auto& queryStmt = KJ_ASSERT_NONNULL(event.queryStatement);

  KJ_EXPECT(event.queryError == SQLITE_ERROR, event.queryError);
  KJ_EXPECT(queryStmt.contains("table_does_not_exist"), queryStmt);
  KJ_EXPECT(event.queryErrorDescription == kj::none, event.queryErrorDescription);
  KJ_EXPECT(event.queryRowsRead == 0, event.queryRowsRead);
  KJ_EXPECT(event.queryRowsWritten == 0, event.queryRowsWritten);
}

KJ_TEST("SQLite failed statement reset") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  db.run(R"(
    CREATE TABLE things (
      id INTEGER PRIMARY KEY
    );
  )");

  auto stmt = db.prepare("INSERT INTO things VALUES (?)");

  // Run the statement a couple times.
  stmt.run(1);
  stmt.run(2);

  // Now run it with a duplicate value, should fail.
  KJ_EXPECT_THROW_MESSAGE("UNIQUE constraint failed: things.id", stmt.run(1));

  // The statement shouldn't be left broken. Run it again with a non-duplicate.
  stmt.run(3);

  // Same as above but with ValuePtrs, since these use a different path.
  using ValuePtr = SqliteDatabase::Query::ValuePtr;
  ValuePtr value = static_cast<int64_t>(1);
  KJ_EXPECT_THROW_MESSAGE(
      "UNIQUE constraint failed: things.id", stmt.run(kj::arrayPtr<const ValuePtr>(value)));
  value = static_cast<int64_t>(4);
  stmt.run(kj::arrayPtr<const ValuePtr>(value));

  // Sanity check that those queries were doing something.
  KJ_EXPECT(db.run("SELECT COUNT(*) FROM things").getInt(0) == 4);
}

KJ_TEST("SQLite observer reportQueryEvent groups statements by queryId") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  MockSqliteObserver sqliteObserver;
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY,
      /*sqliteMaxMemoryBytes=*/kj::maxValue, /*sqliteMaxMemoryPerProcessBytes=*/kj::maxValue,
      sqliteObserver);

  auto& regulator = DEFAULT_REGULATOR_FOR_TEST;

  // A multi-statement operation stamps every statement it runs with the one id it was given. The
  // leading statements are reported from prepareSql(); the final statement is reported when the
  // Query is destroyed.
  auto id1 = db.generateQueryId();
  {
    db.run({.regulator = regulator, .queryId = id1},
        "CREATE TABLE t (a INTEGER); INSERT INTO t VALUES (1); SELECT * FROM t"_kj);
  }

  KJ_ASSERT(sqliteObserver.events.size() == 3);
  for (auto& event: sqliteObserver.events) {
    KJ_EXPECT(KJ_ASSERT_NONNULL(event.queryId) == id1);
  }

  // A second top-level operation gets a distinct id, and nextQueryId() keeps advancing.
  auto id2 = db.generateQueryId();
  KJ_EXPECT(id2 != id1);
  size_t before = sqliteObserver.events.size();
  { db.run({.regulator = regulator, .queryId = id2}, "SELECT * FROM t"_kj); }
  KJ_ASSERT(sqliteObserver.events.size() == before + 1);
  KJ_EXPECT(KJ_ASSERT_NONNULL(sqliteObserver.events[before].queryId) == id2);

  // An operation run without an id leaves queryId unset.
  before = sqliteObserver.events.size();
  { db.run({.regulator = regulator}, "SELECT * FROM t"_kj); }
  KJ_ASSERT(sqliteObserver.events.size() == before + 1);
  KJ_EXPECT(sqliteObserver.events[before].queryId == kj::none);
}

KJ_TEST("SQLite extended error codes in messages") {
  // Verify that error messages include named extended error codes when they differ from the
  // primary error code.
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  db.run(R"(
    CREATE TABLE things (
      id INTEGER PRIMARY KEY,
      name TEXT NOT NULL
    );
  )");

  db.run("INSERT INTO things VALUES (1, 'alice')");

  // UNIQUE/PRIMARY KEY constraint: extended code should be SQLITE_CONSTRAINT_PRIMARYKEY.
  KJ_EXPECT_THROW_MESSAGE(
      "(extended: SQLITE_CONSTRAINT_PRIMARYKEY)", db.run("INSERT INTO things VALUES (1, 'bob')"));

  // NOT NULL constraint: extended code should be SQLITE_CONSTRAINT_NOTNULL.
  KJ_EXPECT_THROW_MESSAGE(
      "(extended: SQLITE_CONSTRAINT_NOTNULL)", db.run("INSERT INTO things VALUES (2, NULL)"));

  // Errors where extended == primary should NOT have a parenthesized suffix.
  // SQLITE_ERROR for "no such table" has no extended variant.
  try {
    db.run("SELECT * FROM nonexistent");
    KJ_FAIL_ASSERT("expected exception");
  } catch (kj::Exception& e) {
    auto desc = e.getDescription();

    KJ_EXPECT(desc.contains("SQLITE_ERROR"), desc);
    // The message should NOT have a parenthesized extended code like "(SQLITE_ERROR_...)".
    KJ_EXPECT(!desc.contains("(SQLITE_ERROR_"), desc);
  }
}

KJ_TEST("SQLite error context is appended to internal errors only") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);
  db.setErrorContext(kj::str("actorId = abc123"));

  db.run("CREATE TABLE things (id INTEGER PRIMARY KEY)");
  db.run("INSERT INTO things VALUES (1)");

  // Failures while preparing and while stepping both carry the context.
  KJ_EXPECT_THROW_MESSAGE("no such table: nonexistent: SQLITE_ERROR; actorId = abc123",
      db.run("SELECT * FROM nonexistent"));
  KJ_EXPECT_THROW_MESSAGE(
      "SQLITE_CONSTRAINT_PRIMARYKEY); actorId = abc123", db.run("INSERT INTO things VALUES (1)"));

  // Errors reported by the regulator do not.
  class ReportingRegulator: public SqliteDatabase::Regulator {
   public:
    void onError(kj::Maybe<int> sqliteErrorCode, kj::StringPtr message) const override {
      kj::throwException(KJ_EXCEPTION(FAILED, "reported", message));
    }
  };
  static ReportingRegulator regulator;
  auto exception = KJ_ASSERT_NONNULL(kj::runCatchingExceptions(
      [&]() { db.run({.regulator = regulator}, "SELECT * FROM nonexistent"); }));
  KJ_EXPECT(exception.getDescription().contains("no such table: nonexistent"), exception);
  KJ_EXPECT(!exception.getDescription().contains("abc123"), exception);
}

class MockRollbackCallback {
 public:
  kj::Function<void()> create() {
    KJ_ASSERT(!created);
    created = true;
    return [this, destructor = kj::defer([this]() { destroyed = true; })]() {
      KJ_ASSERT(!called, "callback called multiple times?");
      called = true;
    };
  }

  bool isStillLive() {
    return !destroyed && !called;
  }
  bool wasRolledBack() {
    return called && destroyed;
  }
  bool wasCommitted() {
    return !called && destroyed;
  }

 private:
  bool created = false;
  bool called = false;
  bool destroyed = false;
};

KJ_TEST("SQLite onRollback") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  // With no transactions open, the callback is dropped immediately.
  {
    MockRollbackCallback cb;
    db.onRollback(cb.create());
    KJ_EXPECT(cb.wasCommitted());
  }

  // Committed transactions drop the callback without invoking it.
  {
    db.run("BEGIN TRANSACTION");

    MockRollbackCallback cb;
    db.onRollback(cb.create());
    KJ_EXPECT(cb.isStillLive());

    db.run("COMMIT TRANSACTION");

    KJ_EXPECT(cb.wasCommitted());
  }

  {
    db.run("SAVEPOINT foo");

    MockRollbackCallback cb;
    db.onRollback(cb.create());
    KJ_EXPECT(cb.isStillLive());

    db.run("RELEASE SAVEPOINT FOO");

    KJ_EXPECT(cb.wasCommitted());
  }

  // Rollbacks invoke the callback.
  {
    db.run("BEGIN TRANSACTION");

    MockRollbackCallback cb;
    db.onRollback(cb.create());
    KJ_EXPECT(cb.isStillLive());

    db.run("ROLLBACK TRANSACTION");

    KJ_EXPECT(cb.wasRolledBack());
  }

  {
    db.run("SAVEPOINT foo");

    MockRollbackCallback cb;
    db.onRollback(cb.create());
    KJ_EXPECT(cb.isStillLive());

    db.run("ROLLBACK TO SAVEPOINT foo");
    KJ_EXPECT(cb.wasRolledBack());

    // The savepoint still exists until we release it...
    db.run("RELEASE SAVEPOINT foo");
  }

  // Prepared statements work.
  {
    auto begin = db.prepare("BEGIN TRANSACTION");
    auto commit = db.prepare("COMMIT TRANSACTION");

    // No transactions are open yet (we only prepared some statements, we didn't execute them), so
    // the callback is dropped immediately.
    MockRollbackCallback cb1;
    db.onRollback(cb1.create());
    KJ_EXPECT(cb1.wasCommitted());

    begin.run();

    // Now a transaction is actually open.
    MockRollbackCallback cb2;
    db.onRollback(cb2.create());
    KJ_EXPECT(cb2.isStillLive());

    commit.run();

    KJ_EXPECT(cb2.wasCommitted());
  }

  // Make a whole stack, do partial rollbacks...
  {
    db.run("BEGIN TRANSACTION");

    MockRollbackCallback cb1;
    db.onRollback(cb1.create());

    db.run("SAVEPOINT foo");
    db.run("SAVEPOINT bar");

    MockRollbackCallback cb2;
    db.onRollback(cb2.create());

    db.run("RELEASE bar");

    KJ_EXPECT(cb1.isStillLive());
    KJ_EXPECT(cb2.isStillLive());

    db.run("SAVEPOINT baz");
    db.run("ROLLBACK TO baz");

    KJ_EXPECT(cb1.isStillLive());
    KJ_EXPECT(cb2.isStillLive());

    db.run("SAVEPOINT qux");
    db.run("ROLLBACK TO foo");

    KJ_EXPECT(cb1.isStillLive());
    KJ_EXPECT(cb2.wasRolledBack());

    db.run("COMMIT TRANSACTION");

    KJ_EXPECT(cb1.wasCommitted());
  }
}

KJ_TEST("SQLite prepareMulti") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  auto stmt = db.prepareMulti(SqliteDatabase::TRUSTED, kj::str(R"(
    CREATE TABLE IF NOT EXISTS things (
      id INTEGER PRIMARY KEY AUTOINCREMENT,
      value INTEGER
    );
    INSERT INTO things(value) VALUES (123);
    INSERT INTO things(value) VALUES (456);
    INSERT INTO things(value) VALUES (789);
    SELECT id, value FROM things;
  )"));

  {
    auto query = stmt.run();

    KJ_ASSERT(!query.isDone());
    KJ_ASSERT(query.getInt(0) == 1);
    KJ_ASSERT(query.getInt(1) == 123);
    query.nextRow();
    KJ_ASSERT(!query.isDone());
    KJ_ASSERT(query.getInt(0) == 2);
    KJ_ASSERT(query.getInt(1) == 456);
    query.nextRow();
    KJ_ASSERT(!query.isDone());
    KJ_ASSERT(query.getInt(0) == 3);
    KJ_ASSERT(query.getInt(1) == 789);
    query.nextRow();

    KJ_ASSERT(query.isDone());
  }

  {
    auto query = stmt.run();

    KJ_ASSERT(!query.isDone());
    KJ_ASSERT(query.getInt(0) == 1);
    KJ_ASSERT(query.getInt(1) == 123);
    query.nextRow();
    KJ_ASSERT(!query.isDone());
    KJ_ASSERT(query.getInt(0) == 2);
    KJ_ASSERT(query.getInt(1) == 456);
    query.nextRow();
    KJ_ASSERT(!query.isDone());
    KJ_ASSERT(query.getInt(0) == 3);
    KJ_ASSERT(query.getInt(1) == 789);
    query.nextRow();

    // Re-running the statement inserted duplicates, so we'll see those in the results.
    KJ_ASSERT(!query.isDone());
    KJ_ASSERT(query.getInt(0) == 4);
    KJ_ASSERT(query.getInt(1) == 123);
    query.nextRow();
    KJ_ASSERT(!query.isDone());
    KJ_ASSERT(query.getInt(0) == 5);
    KJ_ASSERT(query.getInt(1) == 456);
    query.nextRow();
    KJ_ASSERT(!query.isDone());
    KJ_ASSERT(query.getInt(0) == 6);
    KJ_ASSERT(query.getInt(1) == 789);
    query.nextRow();

    KJ_ASSERT(query.isDone());
  }

  // Test resetting the database, which will force re-parsing each statement.
  db.reset();

  {
    auto query = stmt.run();

    KJ_ASSERT(!query.isDone());
    KJ_ASSERT(query.getInt(0) == 1);
    KJ_ASSERT(query.getInt(1) == 123);
    query.nextRow();
    KJ_ASSERT(!query.isDone());
    KJ_ASSERT(query.getInt(0) == 2);
    KJ_ASSERT(query.getInt(1) == 456);
    query.nextRow();
    KJ_ASSERT(!query.isDone());
    KJ_ASSERT(query.getInt(0) == 3);
    KJ_ASSERT(query.getInt(1) == 789);
    query.nextRow();

    KJ_ASSERT(query.isDone());
  }
}

KJ_TEST("SQLite prepareMulti with failure") {
  // Test running a multi-line prepared statement that fails in the middle.

  // TODO(soon): Currently the failure does not roll back previous lines, but we should probably
  //   change that so it does. If/when we do that, this test will have to get more complicated:
  //   we'll need a prepared statement that fails on one call and then succeeds on a later call,
  //   so that we can figure out whether duplicate statements were added to the prelude, which
  //   is the bug being checked for here.

  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  auto stmt = db.prepareMulti(SqliteDatabase::TRUSTED, kj::str(R"(
    CREATE TABLE IF NOT EXISTS things (
      id INTEGER PRIMARY KEY AUTOINCREMENT,
      value INTEGER
    );
    INSERT INTO things(value) VALUES (123);
    INSERT INTO things(id, value) VALUES (1, 456);  -- fails, duplicate primary key
  )"));

  KJ_EXPECT_THROW_MESSAGE("SQLITE_CONSTRAINT", stmt.run());
  KJ_EXPECT_THROW_MESSAGE("SQLITE_CONSTRAINT", stmt.run());
  KJ_EXPECT_THROW_MESSAGE("SQLITE_CONSTRAINT", stmt.run());

  // We ran the statement three times. Each time it should have inserted a new row containing
  // `123`, before failing on the second insert. So there should be three rows. (At one point there
  // was a bug where the successful prefix of statements would get duplicated on each run leading
  // to there being 1 + 2 + 3 = 6 rows here.)
  auto query = db.run("SELECT COUNT(*) FROM things");
  KJ_ASSERT(!query.isDone());
  KJ_EXPECT(query.getInt(0) == 3);
}

KJ_TEST("SQLite prepareMulti w/BEGIN TRANSACTION") {
  // Test running a multi-line prepared statement where a transaction state change statement
  // appears in the middle. At one point, there was a bug causing the state not to be tracked
  // correctly on the second (and subsequent) execution of the statement.

  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  auto stmt = db.prepareMulti(SqliteDatabase::TRUSTED, kj::str(R"(
    CREATE TABLE IF NOT EXISTS things (
      id INTEGER PRIMARY KEY AUTOINCREMENT,
      value INTEGER
    );
    INSERT INTO things(value) VALUES (123);
    BEGIN TRANSACTION;
    INSERT INTO things(value) VALUES (456);
    SELECT id, value FROM things;
  )"));

  {
    auto query = stmt.run();

    KJ_ASSERT(!query.isDone());
    KJ_ASSERT(query.getInt(0) == 1);
    KJ_ASSERT(query.getInt(1) == 123);
    query.nextRow();
    KJ_ASSERT(!query.isDone());
    KJ_ASSERT(query.getInt(0) == 2);
    KJ_ASSERT(query.getInt(1) == 456);
    query.nextRow();

    KJ_ASSERT(query.isDone());
  }

  db.run("ROLLBACK");

  {
    auto query = stmt.run();

    KJ_ASSERT(!query.isDone());
    KJ_ASSERT(query.getInt(0) == 1);
    KJ_ASSERT(query.getInt(1) == 123);
    query.nextRow();
    KJ_ASSERT(!query.isDone());
    KJ_ASSERT(query.getInt(0) == 2);
    KJ_ASSERT(query.getInt(1) == 123);
    query.nextRow();
    KJ_ASSERT(!query.isDone());
    KJ_ASSERT(query.getInt(0) == 3);
    KJ_ASSERT(query.getInt(1) == 456);
    query.nextRow();

    KJ_ASSERT(query.isDone());
  }

  db.run("ROLLBACK");

  {
    auto query = db.run("SELECT id, value FROM things;");

    KJ_ASSERT(!query.isDone());
    KJ_ASSERT(query.getInt(0) == 1);
    KJ_ASSERT(query.getInt(1) == 123);
    query.nextRow();
    KJ_ASSERT(!query.isDone());
    KJ_ASSERT(query.getInt(0) == 2);
    KJ_ASSERT(query.getInt(1) == 123);
    query.nextRow();

    KJ_ASSERT(query.isDone());
  }
}

// =======================================================================================
// Error pass-through test
//
// TODO(cleanup): There is a LOT of boilerplate here to inject an exception into the VFS. Do we
//   need better test utils for KJ filesystem APIs?

// kj::File that throws errors when written.
class ErrorInjectableFile final: public kj::File, public kj::AtomicRefcounted {
 public:
  // Initialize `error` to cause writes to fail.
  kj::Maybe<kj::Exception> error;
  // When set, counts calls to sync() and datasync().
  kj::Maybe<uint&> syncCount;

  void write(uint64_t offset, kj::ArrayPtr<const byte> data) const override {
    KJ_IF_SOME(e, error) {
      kj::throwException(e.clone());
    }
    inner->write(offset, data);
  }

  // All other operations just pass through.
  // TODO(cleanup): Do we need a FileWrapper base class in KJ?
  Metadata stat() const override {
    return inner->stat();
  }
  void sync() const override {
    countSync();
    inner->sync();
  }
  void datasync() const override {
    countSync();
    inner->datasync();
  }
  size_t read(uint64_t offset, kj::ArrayPtr<byte> buffer) const override {
    return inner->read(offset, buffer);
  }
  kj::Array<const byte> mmap(uint64_t offset, uint64_t size) const override {
    return inner->mmap(offset, size);
  }
  kj::Array<byte> mmapPrivate(uint64_t offset, uint64_t size) const override {
    return inner->mmapPrivate(offset, size);
  }
  void zero(uint64_t offset, uint64_t size) const override {
    inner->zero(offset, size);
  }
  void truncate(uint64_t size) const override {
    inner->truncate(size);
  }
  kj::Own<const kj::WritableFileMapping> mmapWritable(
      uint64_t offset, uint64_t size) const override {
    return inner->mmapWritable(offset, size);
  }
  size_t copy(uint64_t offset,
      const ReadableFile& from,
      uint64_t fromOffset,
      uint64_t size) const override {
    return inner->copy(offset, from, fromOffset, size);
  }

 private:
  kj::Own<const kj::File> inner = kj::newInMemoryFile(kj::nullClock());

  void countSync() const {
    KJ_IF_SOME(count, syncCount) {
      ++count;
    }
  }

  kj::Own<const FsNode> cloneFsNode() const override {
    return kj::atomicAddRef(*this);
  }
};

// kj::Directory that serves ErrorInjectableFiles to SQLite.
class ErrorInjectableDirectory final: public kj::Directory, public kj::AtomicRefcounted {
 public:
  kj::Maybe<kj::Exception> error;
  // When set, counts the syncs of the files this creates, including removed ones.
  kj::Maybe<uint&> syncCount;
  kj::Maybe<kj::Own<ErrorInjectableFile>> dbFile;
  kj::Maybe<kj::Own<ErrorInjectableFile>> walFile;
  kj::Maybe<kj::Own<ErrorInjectableFile>> journalFile;

  // Map filenames to the three Maybe<File>s above.
  kj::Maybe<kj::Own<ErrorInjectableFile>>& getSlot(kj::PathPtr path) {
    if (path.size() == 1) {
      kj::StringPtr name = path[0];
      if (name == "db"_kj) {
        return dbFile;
      } else if (name == "db-wal"_kj) {
        return walFile;
      } else if (name == "db-journal"_kj) {
        return journalFile;
      }
    }
    KJ_FAIL_ASSERT("unexpected file opened", path);
  }

  kj::Maybe<kj::Own<ErrorInjectableFile>>& getSlot(kj::PathPtr path) const {
    // const_cast OK because it's test code
    return const_cast<ErrorInjectableDirectory*>(this)->getSlot(path);
  }

  // ---------------------------------------------------------------------------
  // implements kj::Directory

  kj::Maybe<kj::Own<const kj::ReadableFile>> tryOpenFile(kj::PathPtr path) const override {
    KJ_IF_SOME(e, error) {
      kj::throwException(e.clone());
    }
    return getSlot(path).map([](kj::Own<ErrorInjectableFile>& file) { return file->clone(); });
  }

  kj::Maybe<kj::Own<const kj::File>> tryOpenFile(
      kj::PathPtr path, kj::WriteMode mode) const override {
    auto& slot = getSlot(path);

    KJ_IF_SOME(file, slot) {
      if (kj::has(mode, kj::WriteMode::MODIFY)) {
        return file->clone();
      } else {
        return kj::none;
      }
    } else {
      if (kj::has(mode, kj::WriteMode::CREATE)) {
        auto& file = slot.emplace(kj::atomicRefcounted<ErrorInjectableFile>());
        KJ_IF_SOME(count, syncCount) {
          file->syncCount = count;
        }
        return file->clone();
      } else {
        return kj::none;
      }
    }
  }

  bool exists(kj::PathPtr path) const override {
    return getSlot(path) != kj::none;
  }

  bool tryRemove(kj::PathPtr path) const override {
    auto& slot = getSlot(path);
    bool result = slot != kj::none;
    slot = kj::none;
    return result;
  }

  kj::Own<const FsNode> cloneFsNode() const override {
    KJ_UNIMPLEMENTED("this method is unused by SQLite");
  }
  Metadata stat() const override {
    KJ_UNIMPLEMENTED("this method is unused by SQLite");
  }
  void sync() const override {
    KJ_UNIMPLEMENTED("this method is unused by SQLite");
  }
  void datasync() const override {
    KJ_UNIMPLEMENTED("this method is unused by SQLite");
  }
  kj::Array<kj::String> listNames() const override {
    KJ_UNIMPLEMENTED("this method is unused by SQLite");
  }
  kj::Array<Entry> listEntries() const override {
    KJ_UNIMPLEMENTED("this method is unused by SQLite");
  }
  kj::Maybe<FsNode::Metadata> tryLstat(kj::PathPtr path) const override {
    KJ_UNIMPLEMENTED("this method is unused by SQLite");
  }
  kj::Maybe<kj::Own<const ReadableDirectory>> tryOpenSubdir(kj::PathPtr path) const override {
    KJ_UNIMPLEMENTED("this method is unused by SQLite");
  }
  kj::Maybe<kj::String> tryReadlink(kj::PathPtr path) const override {
    KJ_UNIMPLEMENTED("this method is unused by SQLite");
  }
  kj::Own<Replacer<kj::File>> replaceFile(kj::PathPtr path, kj::WriteMode mode) const override {
    KJ_UNIMPLEMENTED("this method is unused by SQLite");
  }
  kj::Own<const kj::File> createTemporary() const override {
    KJ_UNIMPLEMENTED("this method is unused by SQLite");
  }
  kj::Maybe<kj::Own<kj::AppendableFile>> tryAppendFile(
      kj::PathPtr path, kj::WriteMode mode) const override {
    KJ_UNIMPLEMENTED("this method is unused by SQLite");
  }
  kj::Maybe<kj::Own<const kj::Directory>> tryOpenSubdir(
      kj::PathPtr path, kj::WriteMode mode) const override {
    KJ_UNIMPLEMENTED("this method is unused by SQLite");
  }
  kj::Own<Replacer<kj::Directory>> replaceSubdir(
      kj::PathPtr path, kj::WriteMode mode) const override {
    KJ_UNIMPLEMENTED("this method is unused by SQLite");
  }
  bool trySymlink(kj::PathPtr linkpath, kj::StringPtr content, kj::WriteMode mode) const override {
    KJ_UNIMPLEMENTED("this method is unused by SQLite");
  }
};

void expectDoSentryDisposition(const kj::Exception& exception) {
  auto disposition = KJ_ASSERT_NONNULL(exception.getDetail(SENTRY_TAG_DETAIL_ID));
  KJ_EXPECT(disposition.asChars() == "SENTRY_DO"_kj, exception);
}

KJ_TEST("SQLite open errors are tagged for DO Sentry") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  auto exception = KJ_ASSERT_NONNULL(
      kj::runCatchingExceptions([&]() { SqliteDatabase(vfs, kj::Path({"missing"}), kj::none); }));
  KJ_EXPECT(exception.getDescription().contains("unable to open database file: SQLITE_CANTOPEN"),
      exception);
  expectDoSentryDisposition(exception);
}

KJ_TEST("SQLite open preserves directory VFS exceptions") {
  auto dir = kj::atomicRefcounted<ErrorInjectableDirectory>();
  dir->error = KJ_EXCEPTION(FAILED, "test-directory-vfs-error");
  SqliteDatabase::Vfs vfs(*dir);
  auto exception = KJ_ASSERT_NONNULL(
      kj::runCatchingExceptions([&]() { SqliteDatabase(vfs, kj::Path({"db"}), kj::none); }));
  KJ_EXPECT(exception.getDescription() == "test-directory-vfs-error", exception);
  auto disposition = KJ_ASSERT_NONNULL(exception.getDetail(SENTRY_TAG_DETAIL_ID));
  KJ_EXPECT(disposition.asChars() == "SENTRY_DO"_kj, exception);
}

KJ_TEST("SQLite VFS skips syncs when its sync option is off") {
  auto commitAndCountSyncs = [](SqliteDatabase::Vfs::Options options) {
    uint syncs = 0;
    auto dir = kj::atomicRefcounted<ErrorInjectableDirectory>();
    dir->syncCount = syncs;
    SqliteDatabase::Vfs vfs(*dir, options);
    SqliteDatabase db(vfs, kj::Path({"db"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);
    db.run("CREATE TABLE t (x INTEGER)");
    db.run("INSERT INTO t VALUES (123)");
    KJ_EXPECT(db.run("SELECT x FROM t").getInt(0) == 123);
    return syncs;
  };
  KJ_EXPECT(commitAndCountSyncs({}) > 0);
  KJ_EXPECT(commitAndCountSyncs({.sync = false}) == 0);
}

#if _WIN32
KJ_TEST("SQLite on Windows disk doesn't sync when its VFS's sync option is off") {
  // On Windows, databases on disk are opened with SQLite's own VFS, which syncs without asking
  // ours, so the option has to reach SQLite as a pragma.
  TempDirOnDisk dir;
  auto synchronous = [&](SqliteDatabase::Vfs::Options options) {
    SqliteDatabase::Vfs vfs(*dir, options);
    SqliteDatabase db(vfs, kj::Path({"db"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);
    return db.run("PRAGMA synchronous").getInt(0);
  };
  KJ_EXPECT(synchronous({}) != 0);
  KJ_EXPECT(synchronous({.sync = false}) == 0);
}
#endif

class BilledRegulatorForTest: public SqliteDatabase::Regulator {
 public:
  bool shouldAddQueryStats() const override {
    return true;
  }
  // The authorizer passes the name of a common table expression as a trigger name.
  bool isAllowedTrigger(kj::StringPtr) const override {
    return true;
  }
};
constexpr BilledRegulatorForTest BILLED;

// Runs `sql`, which fails after writing some rows, and returns the rows written that were reported.
uint64_t rowsWrittenByFailedStatement(
    kj::StringPtr sql, kj::StringPtr setup, kj::StringPtr expectedError) {
  static constexpr size_t kMemoryLimit = 4 * 1024 * 1024;
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  MockSqliteObserver observer;
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY,
      kMemoryLimit, kj::maxValue, observer);

  db.run("CREATE TABLE things (value TEXT)");
  db.run({.regulator = SqliteDatabase::TRUSTED}, setup);
  db.run("BEGIN");

  auto before = observer.rowsWritten;
  KJ_EXPECT_THROW_MESSAGE(expectedError, db.run({.regulator = BILLED}, sql));
  KJ_EXPECT(db.run("SELECT count(*) FROM things").getInt(0) == 0);
  return observer.rowsWritten - before;
}

// The 100th row is too big for the memory limit.
constexpr kj::StringPtr INSERT_OUT_OF_MEMORY = R"(
  WITH RECURSIVE c(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM c WHERE n < 100)
  INSERT INTO things SELECT CASE n WHEN 100 THEN hex(zeroblob(8000000)) ELSE n END FROM c
)"_kj;

// The 100th row is over SQLite's length limit.
constexpr kj::StringPtr INSERT_TOO_BIG = R"(
  WITH RECURSIVE c(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM c WHERE n < 100)
  INSERT INTO things SELECT CASE n WHEN 100 THEN zeroblob(100000000) ELSE n END FROM c
)"_kj;

constexpr kj::StringPtr INSERT_PAST_PAGE_LIMIT = R"(
  WITH RECURSIVE c(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM c WHERE n < 1000)
  INSERT INTO things SELECT hex(zeroblob(500)) FROM c
)"_kj;

KJ_TEST("SQLite counts no rows written for a statement undone by running out of memory or space") {
  util::Autogate::initAutogateNamesForTest({"sqlite-undone-rows-not-counted"});
  KJ_DEFER(util::Autogate::deinitAutogate());

  KJ_EXPECT(rowsWrittenByFailedStatement(
                INSERT_OUT_OF_MEMORY, "SELECT 1", "out of memory: SQLITE_NOMEM") == 0);
  KJ_EXPECT(rowsWrittenByFailedStatement(INSERT_PAST_PAGE_LIMIT, "PRAGMA max_page_count = 20",
                "database or disk is full: SQLITE_FULL") == 0);
  KJ_EXPECT(rowsWrittenByFailedStatement(
                INSERT_TOO_BIG, "SELECT 1", "string or blob too big: SQLITE_TOOBIG") == 0);
}

KJ_TEST("SQLite counts no rows written for a statement interrupted partway") {
  util::Autogate::initAutogateNamesForTest({"sqlite-undone-rows-not-counted"});
  KJ_DEFER(util::Autogate::deinitAutogate());

  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  MockSqliteObserver observer;
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY,
      kj::maxValue, kj::maxValue, observer);
  db.run("CREATE TABLE things (value TEXT)");
  db.run("BEGIN");

  auto before = observer.rowsWritten;
  {
    auto query = db.run(
        {.regulator = BILLED}, "INSERT INTO things VALUES ('a'), ('b'), ('c') RETURNING value");
    KJ_EXPECT(query.getRowsWritten() == 3);
    sqlite3_interrupt(db);
    KJ_EXPECT_THROW_MESSAGE("interrupted: SQLITE_INTERRUPT", query.nextRow());
    KJ_EXPECT(query.getRowsWritten() == 0);
  }
  KJ_EXPECT(observer.rowsWritten == before);
  KJ_EXPECT(db.run("SELECT count(*) FROM things").getInt(0) == 0);
}

KJ_TEST("SQLite reports no rows written for an undone statement followed by another") {
  util::Autogate::initAutogateNamesForTest({"sqlite-undone-rows-not-counted"});
  KJ_DEFER(util::Autogate::deinitAutogate());

  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  MockSqliteObserver observer;
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY,
      kj::maxValue, kj::maxValue, observer);
  db.run("CREATE TABLE things (value TEXT)");

  observer.events.clear();
  auto code = kj::str(INSERT_TOO_BIG, "; SELECT 1");
  KJ_EXPECT_THROW_MESSAGE("SQLITE_TOOBIG", db.run({.regulator = BILLED}, code));
  KJ_ASSERT(observer.events.size() == 1);
  KJ_EXPECT(observer.events[0].queryRowsWritten == 0);
}

KJ_TEST("SQLite undoes a too big update in a transaction and counts no rows written for it") {
  util::Autogate::initAutogateNamesForTest({"sqlite-undone-rows-not-counted"});
  KJ_DEFER(util::Autogate::deinitAutogate());

  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  MockSqliteObserver observer;
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY,
      kj::maxValue, kj::maxValue, observer);
  db.run("CREATE TABLE things (value TEXT)");
  db.run({.regulator = BILLED},
      "WITH RECURSIVE c(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM c WHERE n < 100) "
      "INSERT INTO things SELECT 'old' FROM c");
  db.run("BEGIN");

  // Only the 100th row is too big, so the other 99 are written before it fails.
  auto half = kj::str(kj::repeat('x', SqliteDatabase::MAX_ROW_LENGTH / 2 + 1));
  auto before = observer.rowsWritten;
  KJ_EXPECT_THROW_MESSAGE("SQLITE_TOOBIG",
      db.run({.regulator = BILLED},
          "UPDATE things SET value = CASE rowid WHEN 100 THEN ?1 || ?1 ELSE 'new' END",
          half.asPtr()));
  KJ_EXPECT(db.run("SELECT count(*) FROM things WHERE value = 'new'").getInt(0) == 0);
  KJ_EXPECT(observer.rowsWritten == before);
}

KJ_TEST("SQLite counts rows written by a statement that fails a constraint") {
  util::Autogate::initAutogateNamesForTest({"sqlite-undone-rows-not-counted"});
  KJ_DEFER(util::Autogate::deinitAutogate());

  // FAIL keeps the rows written before the failure, so this code must not clear the count.
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  MockSqliteObserver observer;
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY,
      kj::maxValue, kj::maxValue, observer);
  db.run("CREATE TABLE things (value TEXT UNIQUE)");

  auto before = observer.rowsWritten;
  KJ_EXPECT_THROW_MESSAGE("SQLITE_CONSTRAINT",
      db.run({.regulator = BILLED}, "INSERT OR FAIL INTO things VALUES ('a'), ('b'), ('a')"));
  KJ_EXPECT(db.run("SELECT count(*) FROM things").getInt(0) == 2);
  KJ_EXPECT(observer.rowsWritten - before > 0);
}

KJ_TEST("SQLite counts rows written by an undone statement with the gate off") {
  util::Autogate::initAutogateNamesForTest({}, util::IgnoreAllAutogatesEnv::YES);
  KJ_DEFER(util::Autogate::deinitAutogate());

  KJ_EXPECT(rowsWrittenByFailedStatement(
                INSERT_OUT_OF_MEMORY, "SELECT 1", "out of memory: SQLITE_NOMEM") == 99);
}

KJ_TEST("SQLite memory metering enforces SQLITE_NOMEM when limit is exceeded") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  // 64 KiB is large enough for the database to open and run simple queries,
  // but zeroblob(65536) requires allocating a 64 KiB buffer which, on top of
  // the memory already consumed by opening the database, pushes total usage
  // past the limit. This exercises our sqliteMemMalloc limit enforcement
  // rather than SQLite's own hard_heap_limit pragma.
  static constexpr size_t kTestMemoryLimit = 64 * 1024;
  SqliteDatabase db(
      vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY, kTestMemoryLimit);
  KJ_EXPECT_THROW_MESSAGE("out of memory: SQLITE_NOMEM", db.run("SELECT hex(zeroblob(65536))"));
}

KJ_TEST("SQLite PRAGMA quick_check succeeds on a schema with many tables") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  // PRAGMA quick_check compiles checks for every table and index into a single statement, so its
  // VDBE program grows with the schema. SQLITE_LIMIT_VDBE_OP must leave room for realistic schemas
  // like this one; exceeding it fails the prepare with a misleading SQLITE_NOMEM.
  for (auto i: kj::zeroTo(100)) {
    db.run({.regulator = SqliteDatabase::TRUSTED},
        kj::str("CREATE TABLE t", i,
            " (id INTEGER PRIMARY KEY, a TEXT NOT NULL, b INTEGER, c BLOB);", "CREATE INDEX t", i,
            "_a ON t", i, "(a);"));
  }

  auto query = db.run("PRAGMA quick_check");
  KJ_ASSERT(!query.isDone());
  KJ_EXPECT(query.getText(0) == "ok");
}

KJ_TEST("SQLite memory metering tracks allocations correctly") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY,
      /*sqliteMaxMemoryBytes=*/1024 * 1024);
  size_t memoryBytes = db.getSqliteMemoryBytes();
  KJ_EXPECT(memoryBytes > 0, "memory should be greater than zero after creating a database");
  size_t memoryBytesSnapshot = memoryBytes;

  db.run("CREATE TABLE test (id INTEGER PRIMARY KEY, data TEXT)");
  memoryBytes = db.getSqliteMemoryBytes();
  KJ_EXPECT(memoryBytes >= memoryBytesSnapshot, "memory should not decrease when creating a table");
  memoryBytesSnapshot = memoryBytes;

  db.run("INSERT INTO test VALUES (1, 'hello world')");
  memoryBytes = db.getSqliteMemoryBytes();
  KJ_EXPECT(
      memoryBytes >= memoryBytesSnapshot, "memory should not decrease when inserting into a table");
  memoryBytesSnapshot = memoryBytes;

  {
    // Note that query has a different scope so that it does not prevent `PRAGMA shrink_memory`
    // from taking effect.
    auto query = db.run("SELECT * FROM test WHERE id = 1");
    KJ_ASSERT(!query.isDone());
    KJ_EXPECT(query.getInt(0) == 1);
    KJ_EXPECT(query.getText(1) == "hello world");
    memoryBytes = db.getSqliteMemoryBytes();
    KJ_EXPECT(
        memoryBytes >= memoryBytesSnapshot, "memory should not decrease when querying a table");
    memoryBytesSnapshot = memoryBytes;
  }

  db.run("PRAGMA shrink_memory");
  memoryBytes = db.getSqliteMemoryBytes();
  KJ_EXPECT(memoryBytes < memoryBytesSnapshot,
      "memory should decrease when running `PRAGMA shrink_memory`");
}

KJ_TEST("SQLite memory metering counts text bound from an array in a UTF-16 database") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY,
      /*sqliteMaxMemoryBytes=*/16 * 1024 * 1024);
  // SQLite converts bound UTF-8 text to the database's encoding when it is bound, so binding text
  // allocates a copy, which SQLite frees when the binding is cleared.
  db.run("PRAGMA encoding = 'UTF-16'");
  db.run("CREATE TABLE t (v TEXT)");
  KJ_ASSERT(db.run("PRAGMA encoding").getText(0) == "UTF-16le");

  static constexpr size_t TEXT_LENGTH = 4096;
  auto text = kj::str(kj::repeat('x', TEXT_LENGTH));
  SqliteDatabase::Query::ValuePtr bindings[] = {text.asPtr()};
  auto statement = db.prepare("SELECT length(?)");
  auto run = [&]() {
    auto query = statement.run(kj::ArrayPtr<const SqliteDatabase::Query::ValuePtr>(bindings));
    KJ_ASSERT(query.getInt(0) == TEXT_LENGTH);
  };

  run();
  size_t memoryBytes = db.getSqliteMemoryBytes();
  for (auto i KJ_UNUSED: kj::zeroTo(100)) {
    run();
  }
  // Each binding's copy is counted when it is allocated as well as when it is freed.
  KJ_EXPECT(db.getSqliteMemoryBytes() >= memoryBytes, db.getSqliteMemoryBytes(), memoryBytes);
}

KJ_TEST("SQLite getCheckedBlob() and getCheckedText() throw when a conversion runs out of memory") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY,
      /*sqliteMaxMemoryBytes=*/1024 * 1024);

  // A zeroblob() takes no memory until it is read, which then allocates all of it. Its size is
  // read from a table, as SQLite would copy the result of a constant expression, allocating it.
  db.run("CREATE TABLE sizes (size INTEGER)");
  db.run("INSERT INTO sizes VALUES (2097152)");
  auto query = db.run("SELECT zeroblob(size), zeroblob(size), zeroblob(size), "
                      "NULL, x'', '', 5, 'text', x'ff' FROM sizes");
  KJ_ASSERT(!query.isDone());
  // getBlob() reads the failed conversion as an empty blob. SQLite then reads the value as NULL.
  KJ_EXPECT(query.getBlob(0).size() == 0);
  KJ_EXPECT(query.isNull(0));
  KJ_EXPECT_THROW_MESSAGE("out of memory: SQLITE_NOMEM", query.getCheckedBlob(1));
  KJ_EXPECT_THROW_MESSAGE("out of memory: SQLITE_NOMEM", query.getCheckedText(2));

  KJ_EXPECT(query.getCheckedBlob(3).size() == 0);
  KJ_EXPECT(query.getCheckedText(3) == "");
  KJ_EXPECT(query.getCheckedText(3).begin() != nullptr);
  KJ_EXPECT(query.getCheckedBlob(4).size() == 0);
  KJ_EXPECT(query.getCheckedText(4) == "");
  KJ_EXPECT(query.getCheckedBlob(5).size() == 0);
  KJ_EXPECT(query.getCheckedText(5) == "");
  KJ_EXPECT(query.getCheckedText(6) == "5");
  KJ_EXPECT(query.getCheckedBlob(6) == "5"_kjb);
  KJ_EXPECT(query.getCheckedText(7) == "text");
  KJ_EXPECT(query.getCheckedBlob(8) == "\xff"_kjb);
}

KJ_TEST("SQLite ownChangeCount() is the query's own count") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);
  db.run("CREATE TABLE t (v INTEGER)");

  auto insert = db.run("INSERT INTO t VALUES (1), (2), (3)");
  auto remove = db.run("DELETE FROM t WHERE v = 1");
  KJ_EXPECT(insert.ownChangeCount() == 3);
  KJ_EXPECT(remove.ownChangeCount() == 1);

  // changeCount() is still the DELETE's after a statement that changes no rows.
  auto create = db.run("CREATE TABLE u (v INTEGER)");
  KJ_EXPECT(create.changeCount() == 1);
  KJ_EXPECT(create.ownChangeCount() == 0);
  auto pragma = db.run("PRAGMA user_version = 1");
  KJ_EXPECT(pragma.ownChangeCount() == 0);

  // A statement with RETURNING counts once it is done.
  auto returning = db.run("UPDATE t SET v = v + 1 RETURNING v");
  KJ_ASSERT(!returning.isDone());
  returning.nextRow();
  returning.nextRow();
  KJ_ASSERT(returning.isDone());
  KJ_EXPECT(returning.ownChangeCount() == 2);

  // Another statement that finishes between this query's steps doesn't count.
  auto select = db.run("SELECT v FROM t");
  auto insertMore = db.run("INSERT INTO t VALUES (7), (8), (9)");
  KJ_EXPECT(insertMore.ownChangeCount() == 3);
  while (!select.isDone()) select.nextRow();
  KJ_EXPECT(select.ownChangeCount() == 0);
}

KJ_TEST("SQLite takes the per-process limit from the first database that has one") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  auto mode = kj::WriteMode::CREATE | kj::WriteMode::MODIFY;
  constexpr size_t LIMIT = static_cast<size_t>(1) << 40;
  SqliteDatabase unlimited(vfs, kj::Path({"unlimited"}), mode);
  SqliteDatabase limited(vfs, kj::Path({"limited"}), mode, kj::maxValue, LIMIT);
  SqliteDatabase later(vfs, kj::Path({"later"}), mode, kj::maxValue, LIMIT * 2);
  KJ_EXPECT(sqlite3_hard_heap_limit64(-1) == LIMIT);
  KJ_EXPECT(SqliteDatabase::setMaxMemoryPerProcessBytes(0) == LIMIT);
}

KJ_TEST("I/O exceptions pass through SQLite with the error context") {
  auto dir = kj::atomicRefcounted<ErrorInjectableDirectory>();
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"db"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);
  db.setErrorContext(kj::str("actorId = abc123"));

  db.run({.regulator = SqliteDatabase::TRUSTED}, kj::str(R"(
    CREATE TABLE IF NOT EXISTS things (
      id INTEGER PRIMARY KEY AUTOINCREMENT,
      value INTEGER
    );
    INSERT INTO things(value) VALUES (123);
  )"));

  // Now arrange for an error on write().
  auto vfsError = KJ_EXCEPTION(FAILED, "test-vfs-error");
  vfsError.setDetail(SENTRY_TAG_DETAIL_ID, kj::heapArray("NOSENTRY"_kj.asBytes()));
  KJ_ASSERT_NONNULL(dir->dbFile)->error = kj::mv(vfsError);

  // It should pass through.
  auto exception = KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() {
    db.run({.regulator = SqliteDatabase::TRUSTED}, kj::str(R"(
    INSERT INTO things(value) VALUES (456);
  )"));
  }));
  KJ_EXPECT(exception.getDescription() == "test-vfs-error; actorId = abc123", exception);
  auto disposition = KJ_ASSERT_NONNULL(exception.getDetail(SENTRY_TAG_DETAIL_ID));
  KJ_EXPECT(disposition.asChars() == "NOSENTRY"_kj, exception);

  // Application-visible exceptions pass through unchanged.
  KJ_ASSERT_NONNULL(dir->dbFile)->error = KJ_EXCEPTION(FAILED, "jsg.Error: test-vfs-error");
  auto tunneled = KJ_ASSERT_NONNULL(kj::runCatchingExceptions([&]() {
    db.run({.regulator = SqliteDatabase::TRUSTED}, "INSERT INTO things(value) VALUES (789)");
  }));
  KJ_EXPECT(tunneled.getDescription() == "jsg.Error: test-vfs-error", tunneled);
}

void testCriticalError(const char* expectedErrorMessage,
    kj::Function<void(SqliteDatabase&, SqliteDatabase::Vfs& vfs)> triggerErrorFn) {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  // Create a tracker to verify our callback is called
  bool criticalErrorCallbackCalled = false;

  // Register a critical error callback
  db.onCriticalError([&](kj::StringPtr errorMessage, kj::Maybe<kj::Exception> maybeException) {
    criticalErrorCallbackCalled = true;
    KJ_IF_SOME(exception, maybeException) {
      KJ_EXPECT(exception.getDescription().contains(expectedErrorMessage));
    } else {
      KJ_EXPECT(errorMessage.contains(expectedErrorMessage));
    }
  });

  KJ_EXPECT(!db.observedCriticalError());
  KJ_EXPECT_THROW_MESSAGE(expectedErrorMessage, triggerErrorFn(db, vfs));

  KJ_EXPECT(criticalErrorCallbackCalled);
  KJ_EXPECT(db.observedCriticalError());
}

KJ_TEST("SQLite critical error handling for SQLITE_IOERR") {
  auto dir = kj::atomicRefcounted<ErrorInjectableDirectory>();
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"db"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  // Create a tracker to verify our callback is called
  bool criticalErrorCallbackCalled = false;
  // Register a critical error callback
  db.onCriticalError([&](kj::StringPtr errorMessage, kj::Maybe<kj::Exception> maybeException) {
    criticalErrorCallbackCalled = true;
    KJ_IF_SOME(exception, maybeException) {
      KJ_EXPECT(exception.getDescription().contains("test-vfs-error"));
    } else {
      KJ_EXPECT(errorMessage.contains("test-vfs-error"));
    }
  });

  // Use a small cache size to force flushing to disk on even a small write
  db.run({.regulator = SqliteDatabase::TRUSTED}, "PRAGMA cache_size = 1");  // 1 page cache

  db.run({.regulator = SqliteDatabase::TRUSTED}, kj::str(R"(
    CREATE TABLE IF NOT EXISTS things (
      id INTEGER PRIMARY KEY AUTOINCREMENT,
      value INTEGER
    );
    INSERT INTO things(value) VALUES (123);
  )"));

  db.run("BEGIN TRANSACTION");

  // Now arrange for an error on write().
  KJ_ASSERT_NONNULL(dir->dbFile)->error = KJ_EXCEPTION(FAILED, "test-vfs-error");

  KJ_EXPECT(!db.observedCriticalError());
  KJ_EXPECT_THROW_MESSAGE(
      "test-vfs-error", db.run({.regulator = SqliteDatabase::TRUSTED}, kj::str(R"(
    INSERT INTO things(value) VALUES (456);
  )")));

  KJ_EXPECT(criticalErrorCallbackCalled);
  KJ_EXPECT(db.observedCriticalError());
}

// No test for SQLITE_BUSY as a critical error because we haven't been able to figure out how to
// trigger it in a way that causes an auto-rollback. It seems like an auto-rollback would only
// happen if the transaction had already included other writes before hitting SQLITE_BUSY,
// but if a transaction is open and has performed writes, then obviously the caller must hold
// the lock, and so would not be expected to see SQLITE_BUSY.

KJ_TEST("SQLite critical error handling for SQLITE_FULL") {
  testCriticalError("database or disk is full", [](SqliteDatabase& db, SqliteDatabase::Vfs& vfs) {
    // Set up a database with limited size
    db.run("PRAGMA max_page_count = 10");
    db.run("CREATE TABLE IF NOT EXISTS test_full (id INTEGER PRIMARY KEY, data BLOB)");

    db.run("BEGIN TRANSACTION");

    // Create a large blob to quickly fill the database
    auto largeData = kj::heapArray<byte>(100000, 'X');  // 100KB

    // This should eventually trigger SQLITE_FULL
    db.run({.regulator = SqliteDatabase::TRUSTED}, "INSERT INTO test_full VALUES (?, ?)", 1,
        largeData.asPtr());
  });
}

KJ_TEST("SQLite critical error handling for SQLITE_TOOBIG") {
  testCriticalError("string or blob too big", [](SqliteDatabase& db, SqliteDatabase::Vfs& vfs) {
    db.run("BEGIN TRANSACTION");
    db.run("CREATE TABLE test_toobig (a BLOB, b BLOB)");

    // Each value may be that large, but not a row of both.
    auto largeData = kj::heapArray<byte>(SqliteDatabase::MAX_ROW_LENGTH / 3 * 2, 'X');
    db.run({.regulator = SqliteDatabase::TRUSTED}, "INSERT INTO test_toobig VALUES (?, ?)",
        largeData.asPtr(), largeData.asPtr());
  });
}

KJ_TEST("SQLite Regulator blocks RENAME TO reserved name") {
  // Regression test: ALTER TABLE ... RENAME TO must be checked against the regulator's
  // isAllowedName for the DESTINATION name, not just the source.  Without the SQLite
  // patch (0005-authorizer-rename-to-destination-name.patch), the authorizer only sees
  // the source table name, allowing renames into the _cf_ reserved namespace.

  TempDirOnDisk dir;
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  auto& reg = DEFAULT_REGULATOR_FOR_TEST;

  // Create a user table and populate it.
  db.run("CREATE TABLE user_data (key TEXT PRIMARY KEY, value BLOB)");
  db.run("INSERT INTO user_data VALUES ('k', x'deadbeef')");

  // Renaming to a non-reserved name should succeed.
  db.run({.regulator = reg}, "ALTER TABLE user_data RENAME TO other_data");
  KJ_EXPECT(db.prepare(reg, "SELECT value FROM other_data").run().getBlob(0).size() == 4);

  // Renaming into the _cf_ namespace must be blocked by the authorizer.
  KJ_EXPECT_THROW_MESSAGE(
      "not authorized", db.run({.regulator = reg}, "ALTER TABLE other_data RENAME TO _cf_KV"));

  // Verify the table was NOT renamed — it should still be other_data.
  KJ_EXPECT(db.prepare(reg, "SELECT value FROM other_data").run().getBlob(0).size() == 4);
}

KJ_TEST("SQLite restrict internal functions to nested parse") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  db.run(
      "CREATE TABLE users (name TEXT DEFAULT (sqlite_drop_column(0, 'CREATE TABLE target(a, b)', 0)))");
  KJ_EXPECT_THROW_MESSAGE("unknown function: sqlite_drop_column(): SQLITE_ERROR",
      db.run("INSERT INTO users DEFAULT VALUES;"));
}

KJ_TEST("SQLite authorizer is called in default column expressions") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  auto& regulator = DEFAULT_REGULATOR_FOR_TEST;
  db.run("CREATE TABLE users (name TEXT DEFAULT (sqlite_version()))");
  KJ_EXPECT_THROW_MESSAGE(
      "not authorized", db.run({.regulator = regulator}, "INSERT INTO users DEFAULT VALUES;"));
}

KJ_TEST("SQLite authorizer matches default function names case-insensitively") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  auto& regulator = DEFAULT_REGULATOR_FOR_TEST;
  db.run("CREATE TABLE users (created TEXT DEFAULT CURRENT_TIMESTAMP)");
  db.run({.regulator = regulator}, "INSERT INTO users DEFAULT VALUES");

  auto query = db.run({.regulator = regulator}, "SELECT created FROM users");
  KJ_EXPECT(query.getText(0).size() > 0);
}

KJ_TEST("SQLite printf and format preserve zero-padded expression index keys") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  // SQLite 3.54 stores the prefix in addition to the requested number of digits.
  db.run("CREATE TABLE items(id INTEGER)");
  db.run("CREATE INDEX items_hex ON items(printf('%#08x', id))");
  db.run("INSERT INTO items VALUES (42)");
  auto query = db.run("SELECT format('%#08X', id), printf('%#04o', id) FROM items "
                      "INDEXED BY items_hex WHERE printf('%#08x', id) = '0x0000002a'");
  KJ_ASSERT(!query.isDone());
  KJ_EXPECT(query.getText(0) == "0X0000002A");
  KJ_EXPECT(query.getText(1) == "00052");
}

KJ_TEST("SQLite JSON subtypes of new row values reach generated columns, CHECKs and indexes") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  // While a row is being written, a value that a JSON function produced still carries its JSON
  // subtype, so a JSON function applied to the column nests the value rather than quoting it as
  // a string. SQLite 3.54 computed stored columns and index keys this way.
  db.run("CREATE TABLE docs(id INTEGER PRIMARY KEY, a, "
         "wrapped AS (json_object('v', a)) STORED)");
  db.run("CREATE INDEX docs_list ON docs(json_array(a))");
  db.run("INSERT INTO docs(id, a) VALUES (1, json_object('x', 1))");
  // A value inserted as plain text has no subtype, so the same functions quote it.
  db.run("INSERT INTO docs(id, a) VALUES (2, '{\"x\":1}')");

  db.run("CREATE TABLE objects(a, CHECK(json_type(json_array(a), '$[0]') = 'object'))");
  db.run("INSERT INTO objects VALUES (json_object('x', 1))");
  KJ_EXPECT_THROW_MESSAGE(
      "CHECK constraint failed", db.run("INSERT INTO objects VALUES ('{\"x\":1}')"));

  {
    auto query = db.run("SELECT wrapped FROM docs ORDER BY id");
    KJ_ASSERT(!query.isDone());
    KJ_EXPECT(query.getText(0) == R"({"v":{"x":1}})");
    query.nextRow();
    KJ_ASSERT(!query.isDone());
    KJ_EXPECT(query.getText(0) == R"({"v":"{\"x\":1}"})");
  }

  {
    auto query = db.run(
        "SELECT id FROM docs INDEXED BY docs_list WHERE json_array(a) = ?", R"([{"x":1}])"_kj);
    KJ_ASSERT(!query.isDone());
    KJ_EXPECT(query.getInt(0) == 1);
    query.nextRow();
    KJ_EXPECT(query.isDone());
  }
}

KJ_TEST("SQLite JSON subtype of a VIRTUAL generated column") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  db.run("CREATE TABLE docs(id INTEGER PRIMARY KEY, a, list AS (json_array(a)) VIRTUAL)");
  db.run("INSERT INTO docs(id, a) VALUES (1, 'x')");

  // A VIRTUAL column is computed when it is read, so its value carries the JSON subtype, and an
  // outer JSON function nests it. That holds through a subquery.
  {
    auto query = db.run("SELECT json_array(list) FROM docs");
    KJ_ASSERT(!query.isDone());
    KJ_EXPECT(query.getText(0) == R"([["x"]])");
  }
  {
    auto query = db.run("SELECT json_array(list) FROM (SELECT list FROM docs)");
    KJ_ASSERT(!query.isDone());
    KJ_EXPECT(query.getText(0) == R"([["x"]])");
  }

  // A value read from an index on the column is stored text, which has no subtype, so the outer
  // function quotes it.
  db.run("CREATE INDEX docs_list ON docs(list)");
  {
    auto query = db.run("SELECT json_array(list) FROM docs INDEXED BY docs_list WHERE list >= ''");
    KJ_ASSERT(!query.isDone());
    KJ_EXPECT(query.getText(0) == R"(["[\"x\"]"])");
  }
}

KJ_TEST("SQLite R*Tree extension is enabled") {
  // Regression test to ensure that the SQLite R*Tree extension is enabled and usable.
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  auto& regulator = DEFAULT_REGULATOR_FOR_TEST;

  db.run({.regulator = regulator}, R"(
    CREATE VIRTUAL TABLE demo_index USING rtree(
      id,
      minX, maxX,
      minY, maxY
    );
  )");

  db.run({.regulator = regulator}, R"(
    INSERT INTO demo_index VALUES
      (1, -1.0, 1.0, -1.0, 1.0),
      (2, 10.0, 12.0, 10.0, 12.0),
      (3, -5.0, -3.0, -5.0, -3.0);
  )");

  {
    auto query = db.run({.regulator = regulator}, R"(
      SELECT id FROM demo_index
      WHERE minX <= 2.0 AND maxX >= -2.0
        AND minY <= 2.0 AND maxY >= -2.0
      ORDER BY id;
    )");

    KJ_ASSERT(!query.isDone());
    KJ_EXPECT(query.getInt(0) == 1);
    query.nextRow();
    KJ_EXPECT(query.isDone());
  }

  {
    auto query = db.run({.regulator = regulator}, R"(
      SELECT rtreecheck('demo_index');
    )");

    KJ_ASSERT(!query.isDone());
    KJ_EXPECT(query.getText(0) == "ok"_kj);
  }
}

KJ_TEST("SQLite prepared EXPLAIN survives its table being dropped and recreated") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  db.run("CREATE TABLE t (id TEXT PRIMARY KEY, name TEXT)");

  auto stmt = db.prepare("EXPLAIN INSERT INTO t VALUES (?, ?)");

  for (auto i KJ_UNUSED: kj::zeroTo(3)) {
    {
      auto query = stmt.run(nullptr, nullptr);
      uint rows = 0;
      for (; !query.isDone(); query.nextRow()) {
        ++rows;
      }
      KJ_EXPECT(rows > 0);
    }

    db.run("DROP TABLE t");
    db.run("CREATE TABLE t (id TEXT PRIMARY KEY, name TEXT)");
  }
}

KJ_TEST("SQLite fts5vocab join scan while modifying underlying FTS5 table") {
  // Regression test for upstream SQLite commit e11b67574319: re-filtering an fts5vocab cursor in a
  // join while inserting into the underlying FTS5 table must flush pending in-memory terms first,
  // avoiding a use-after-free when pending hash entries are flushed mid-scan.
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  auto& regulator = DEFAULT_REGULATOR_FOR_TEST;

  db.run({.regulator = regulator}, "CREATE VIRTUAL TABLE ft USING fts5(a)");
  db.run({.regulator = regulator}, "CREATE VIRTUAL TABLE v USING fts5vocab(ft, 'row')");
  db.run({.regulator = regulator}, "CREATE TABLE s(x)");
  db.run({.regulator = regulator}, "INSERT INTO s VALUES (1), (2)");
  db.run({.regulator = regulator}, "INSERT INTO ft VALUES ('aaa bbb')");

  db.run({.regulator = regulator},
      "INSERT INTO ft "
      "SELECT replace(hex(zeroblob(200)), '00', 'aaa bbb ') FROM s CROSS JOIN v");

  auto query = db.run({.regulator = regulator}, "SELECT count(*) FROM ft");
  KJ_ASSERT(!query.isDone());
  KJ_EXPECT(query.getInt(0) == 5);

  db.run({.regulator = regulator}, "INSERT INTO ft(ft) VALUES ('integrity-check')");
}

KJ_TEST("SQLite fts5vocab uses index range scans and ORDER BY pass-through under authorizer") {
  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  SqliteDatabase::Vfs vfs(*dir);
  SqliteDatabase db(vfs, kj::Path({"foo"}), kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

  auto& regulator = DEFAULT_REGULATOR_FOR_TEST;

  db.run({.regulator = regulator}, R"(
    CREATE VIRTUAL TABLE docs_fts USING fts5(body);
    INSERT INTO docs_fts(rowid, body) VALUES
      (1, 'alpha apricot'),
      (2, 'banana berry'),
      (3, 'cherry citrus'),
      (4, 'banana bread');
    CREATE VIRTUAL TABLE docs_vocab USING fts5vocab(docs_fts, row);
  )");

  // Verify EXPLAIN QUERY PLAN pushes range bounds into fts5vocab (FTS5_VOCAB_TERM_GE = 0x200 and
  // FTS5_VOCAB_TERM_LE = 0x400 set in idxNum) and does not add a temp B-tree sort for ORDER BY.
  {
    auto plan = db.run({.regulator = regulator},
        "EXPLAIN QUERY PLAN SELECT term, doc FROM docs_vocab "
        "WHERE term >= 'b' AND term < 'bzzzz' ORDER BY term");
    bool sawVocabRangeIndex = false;
    bool sawTempSort = false;
    for (; !plan.isDone(); plan.nextRow()) {
      auto detail = plan.getText(3);
      if (detail.contains("SCAN docs_vocab VIRTUAL TABLE INDEX ")) {
        // idxNum encodes colUsed in the low byte, 0x200 for GE/GT, and 0x400 for LE/LT.
        auto afterPrefix = detail.slice("SCAN docs_vocab VIRTUAL TABLE INDEX "_kj.size());
        auto colon = KJ_ASSERT_NONNULL(afterPrefix.findFirst(':'));
        auto idxNum = kj::str(afterPrefix.slice(0, colon)).parseAs<uint>();
        KJ_EXPECT((idxNum & 0x600) == 0x600, detail, idxNum);
        sawVocabRangeIndex = true;
      }
      if (detail.contains("USE TEMP B-TREE FOR ORDER BY")) {
        sawTempSort = true;
      }
    }
    KJ_EXPECT(sawVocabRangeIndex);
    KJ_EXPECT(!sawTempSort);
  }

  {
    auto query = db.run({.regulator = regulator},
        "SELECT term, doc FROM docs_vocab WHERE term >= 'b' AND term < 'bzzzz' ORDER BY term");
    KJ_ASSERT(!query.isDone());
    KJ_EXPECT(query.getText(0) == "banana");
    KJ_EXPECT(query.getInt(1) == 2);
    query.nextRow();
    KJ_ASSERT(!query.isDone());
    KJ_EXPECT(query.getText(0) == "berry");
    KJ_EXPECT(query.getInt(1) == 1);
    query.nextRow();
    KJ_ASSERT(!query.isDone());
    KJ_EXPECT(query.getText(0) == "bread");
    KJ_EXPECT(query.getInt(1) == 1);
    query.nextRow();
    KJ_EXPECT(query.isDone());
  }

  // Read-only PRAGMA encoding is allowed (needed by fts5vocab initialization), while setting an
  // encoding remains blocked.
  KJ_EXPECT(db.run({.regulator = regulator}, "PRAGMA encoding").getText(0) == "UTF-8");
  KJ_EXPECT_THROW_MESSAGE(
      "not authorized", db.run({.regulator = regulator}, "PRAGMA encoding = 'UTF-16'"));
}

// NOTE: This test sets a process-global SQLite hard_heap_limit that is never reset.
// It must remain the LAST test in this file.
KJ_TEST("SQLite critical error handling for SQLITE_NOMEM") {
  testCriticalError("out of memory", [](SqliteDatabase& db, SqliteDatabase::Vfs& vfs) {
    db.run("CREATE TABLE test_nomem (id INTEGER PRIMARY KEY, data BLOB)");
    db.run(
        "CREATE TABLE test_refs (id INTEGER PRIMARY KEY, ref_id INTEGER, FOREIGN KEY(ref_id) REFERENCES test_nomem(id) ON DELETE CASCADE)");

    db.run("BEGIN TRANSACTION");

    db.run("INSERT INTO test_nomem VALUES (1, 'small data')");
    db.run("INSERT INTO test_refs VALUES (1, 1)");

    // Set SQLite's memory limit very low to trigger SQLITE_NOMEM
    db.run("PRAGMA hard_heap_limit=8192");  // 8KB limit

    // Create data that will exceed the memory limit
    auto largeData = kj::heapArray<byte>(50000, 'X');  // 50KB

    db.run({.regulator = SqliteDatabase::TRUSTED}, "INSERT INTO test_nomem VALUES (?, ?)", 2,
        largeData.asPtr());
  });
}

}  // namespace
}  // namespace workerd
