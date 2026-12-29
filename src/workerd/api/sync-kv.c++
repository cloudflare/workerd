// Copyright (c) 2017-2025 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "sync-kv.h"

#include <workerd/io/stored-value.h>
#include <workerd/util/sqlite-kv.h>

namespace workerd::api {

jsg::JsValue SyncKvStorage::get(jsg::Lock& js, kj::String key) {
  SqliteKv& sqliteKv = getSqliteKv(js);

  kj::Maybe<jsg::JsValue> result;
  if (sqliteKv.get(key,
          [&](kj::ArrayPtr<const byte> value) { result = deserializeV8Value(js, key, value); })) {
    return KJ_ASSERT_NONNULL(result);
  } else {
    return js.undefined();
  }
}

jsg::Ref<SyncKvStorage::ListIterator> SyncKvStorage::list(
    jsg::Lock& js, jsg::Optional<ListOptions> maybeOptions) {
  SqliteKv& sqliteKv = getSqliteKv(js);

  // Convert our options to DurableObjectStorageOperations::ListOptions (which also have the
  // `allowConcurrency` and `noCache` options, which are irrelevant in the sync interface).
  auto asyncOptions = kj::mv(maybeOptions).map([&](ListOptions&& options) {
    return DurableObjectStorageOperations::ListOptions{
      .start = kj::mv(options.start),
      .startAfter = kj::mv(options.startAfter),
      .end = kj::mv(options.end),
      .prefix = kj::mv(options.prefix),
      .reverse = options.reverse,
      .limit = options.limit,
    };
  });

  auto [start, end, reverse, limit] =
      KJ_UNWRAP_OR(DurableObjectStorageOperations::compileListOptions(asyncOptions), {
        // Key range is empty. Return empty iterator.
        return js.alloc<SyncKvStorage::ListIterator>(IoContext::current().addObject(
            kj::heap(ListState{.cursor = kj::heap<SqliteKv::ListCursor>(nullptr)})));
      });

  auto cursor = sqliteKv.list(start, end, limit, reverse ? SqliteKv::REVERSE : SqliteKv::FORWARD)
                    .attach(kj::mv(start), kj::mv(end));

  kj::Maybe<StoredExternalHandler::ExternalsSnapshot> firstExternals;
  KJ_IF_SOME(firstRow, cursor->peekFirst()) {
    KJ_IF_SOME(actor, IoContext::current().getActor()) {
      KJ_IF_SOME(handler, actor.getStoredExternalHandler()) {
        firstExternals = handler.readExternals(firstRow.key);
      } else if (sqliteKv.hasExternalsTable()) {
        firstExternals =
            StoredExternalHandler::ExternalsSnapshot(sqliteKv.getExternals(firstRow.key));
      }
    }
  }

  auto listState =
      kj::heap(ListState{.cursor = kj::mv(cursor), .firstRowExternals = kj::mv(firstExternals)});
  if (listState->firstRowExternals != kj::none) {
    // Release the pinned externals snapshot immediately if a later `list()` invalidates this
    // iterator so retained invalidated iterators cannot hold unbounded native snapshots.
    auto* statePtr = listState.get();
    listState->cursor->setOnCancel([statePtr]() { statePtr->firstRowExternals = kj::none; });
  }

  return js.alloc<SyncKvStorage::ListIterator>(IoContext::current().addObject(kj::mv(listState)));
}

kj::Maybe<jsg::JsArray> SyncKvStorage::listNext(jsg::Lock& js, IoOwn<ListState>& state) {
  auto& listState = *state;
  auto& cursor = *listState.cursor;
  KJ_IF_SOME(pair, cursor.next()) {
    auto pinnedExt = kj::mv(listState.firstRowExternals);
    listState.firstRowExternals = kj::none;
    auto val = [&]() {
      KJ_IF_SOME(ext, pinnedExt) {
        return deserializePinnedV8Value(js, pair.key, pair.value, kj::mv(ext));
      }
      return deserializeV8Value(js, pair.key, pair.value);
    }();
    return js.arr(js.str(pair.key), kj::mv(val));
  } else if (cursor.wasCanceled()) {
    JSG_FAIL_REQUIRE(Error,
        "kv.list() iterator was invalidated because a new call to kv.list() was started. Only one "
        "kv.list() iterator can exist at a time.");
  } else {
    return kj::none;
  }
}

void SyncKvStorage::put(jsg::Lock& js, kj::String key, jsg::JsValue value) {
  auto& sqliteKv = getSqliteKv(js);
  auto stagedExternals = StoredExternalHandler::Serializer::createStaged();
  auto data = serializeV8Value(js, value, stagedExternals);
  sqliteKv.put(key, data);
  stagedExternals.commit(key);
}

kj::OneOf<bool, int> SyncKvStorage::delete_(jsg::Lock& js, kj::String key) {
  auto& ioctx = IoContext::current();

  KJ_IF_SOME(handler, KJ_ASSERT_NONNULL(ioctx.getActor()).getStoredExternalHandler()) {
    handler.cancelPutExternals(key);
  }

  return getSqliteKv(js).delete_(key);
}

}  // namespace workerd::api
