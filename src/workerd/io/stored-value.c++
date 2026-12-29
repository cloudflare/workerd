// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "stored-value.h"

#include "io-context.h"

#include <workerd/util/sqlite-kv.h>

namespace workerd {

namespace {

// Return the id of the current actor (or the empty string if there is no current actor).
kj::Maybe<kj::String> getCurrentActorId() {
  KJ_IF_SOME(ioContext, IoContext::tryCurrent()) {
    KJ_IF_SOME(actor, ioContext.getActor()) {
      KJ_SWITCH_ONEOF(actor.getId()) {
        KJ_CASE_ONEOF(s, kj::String) {
          return kj::heapString(s);
        }
        KJ_CASE_ONEOF(actorId, kj::Own<ActorIdFactory::ActorId>) {
          return actorId->toString();
        }
      }
      KJ_UNREACHABLE;
    }
  }
  return kj::none;
}

}  // namespace

kj::Array<kj::byte> serializeV8Value(
    jsg::Lock& js, const jsg::JsValue& value, jsg::Serializer::ExternalHandler& externalHandler) {
  jsg::Serializer serializer(js,
      jsg::Serializer::Options{
        .version = 15,
        .omitHeader = false,
        .externalHandler = externalHandler,
      });
  serializer.write(js, value);
  auto released = serializer.release();
  return kj::mv(released.data);
}

kj::Array<kj::byte> serializeV8Value(jsg::Lock& js, kj::StringPtr key, const jsg::JsValue& value) {
  StoredExternalHandler::Serializer externalHandler(key);
  return serializeV8Value(js, value, externalHandler);
}

namespace {

jsg::JsValue deserializeV8ValueImpl(jsg::Lock& js,
    kj::StringPtr key,
    kj::ArrayPtr<const kj::byte> buf,
    StoredExternalHandler::Deserializer& externalHandler) {
  KJ_ASSERT(buf.size() > 0, "unexpectedly empty value buffer", key);
  try {
    // The js.tryCatch will handle the normal exception path. We wrap this in an
    // additional try/catch in case the js.tryCatch hits an exception that is
    // terminal for the isolate, causing exception to be rethrown, in which case
    // we throw a kj::Exception wrapping a jsg.Error.
    return js.tryCatch([&]() -> jsg::JsValue {
      jsg::Deserializer::Options options{
        .externalHandler = externalHandler,
      };
      if (buf[0] != 0xFF) {
        // When Durable Objects was first released, it did not properly write headers when serializing
        // to storage. If we find that the header is missing (as indicated by the first byte not being
        // 0xFF), it's safe to assume that the data was written at the only serialization version we
        // used during that early time period, so we explicitly set that version here.
        options.version = 13;
        options.readHeader = false;
      }

      jsg::Deserializer deserializer(js, buf, kj::none, kj::none, options);

      auto result = deserializer.readValue(js);
      externalHandler.assertDone();
      return result;
    }, [&](jsg::Value&& exception) mutable -> jsg::JsValue {
      // If we do hit a deserialization error, we log information that will be helpful in
      // understanding the problem but that won't leak too much about the customer's data. We
      // include the key (to help find the data in the database if it hasn't been deleted), the
      // length of the value, and the first three bytes of the value (which is just the v8-internal
      // version header and the tag that indicates the type of the value, but not its contents).
      kj::String actorId = getCurrentActorId().orDefault([]() { return kj::String(); });
      KJ_FAIL_ASSERT("actor storage deserialization failed", "failed to deserialize stored value",
          actorId, exception.getHandle(js), key, buf.size(),
          buf.first(std::min(static_cast<size_t>(3), buf.size())));
    });
  } catch (jsg::JsExceptionThrown&) {
    // We can occasionally hit an isolate termination here -- we prefix the error with jsg to avoid
    // counting it against our internal storage error metrics but also throw a KJ exception rather
    // than a jsExceptionThrown error to avoid confusing the normal termination handling code.
    // We don't expect users to ever actually see this error.
    JSG_FAIL_REQUIRE(Error,
        "isolate terminated while deserializing value from Durable Object "
        "storage; contact us if you're wondering why you're seeing this");
  }
}

}  // namespace

jsg::JsValue deserializeV8Value(
    jsg::Lock& js, kj::StringPtr key, kj::ArrayPtr<const kj::byte> buf) {
  StoredExternalHandler::Deserializer externalHandler(key);
  return deserializeV8ValueImpl(js, key, buf, externalHandler);
}

jsg::JsValue deserializePinnedV8Value(jsg::Lock& js,
    kj::StringPtr key,
    kj::ArrayPtr<const kj::byte> buf,
    StoredExternalHandler::ExternalsSnapshot pinnedExternals) {
  StoredExternalHandler::Deserializer externalHandler(key, kj::mv(pinnedExternals));
  return deserializeV8ValueImpl(js, key, buf, externalHandler);
}

void StoredExternalHandler::ensureTransactionBlocked() {
  if (onEmptyFulfiller == kj::none) {
    auto paf = kj::newPromiseAndFulfiller<void>();
    uint64_t gen = ++blockerGeneration;
    onEmptyFulfiller = kj::mv(paf.fulfiller);
    actorCache.blockTransaction(paf.promise.attach(kj::defer([weakHandler = addWeak(), gen]() {
      KJ_IF_SOME(handler, weakHandler.tryGet()) {
        if (handler.blockerGeneration == gen) {
          // If this blocker is dropped by a rollback or a rejected token write (before a newer
          // blocker replaced it), clear `onEmptyFulfiller` so the next async write blocks the next
          // transaction, and cancel any remaining pending writes.
          handler.onEmptyFulfiller = kj::none;
          handler.cancelAllPendingWrites();
        }
      }
    })));
  }
}

void StoredExternalHandler::cancelAllPendingWrites() {
  // Called on outer transaction rollback: clear both the active map and any saved maps held by
  // open SyncNestedTransactions so unwinding a child cannot resurrect rolled-back channels.
  pendingWrites.clear();
  kj::Maybe<SyncNestedTransaction&> txn = currentSyncTxn;
  for (;;) {
    auto& current = KJ_UNWRAP_OR(txn, break);
    current.savedWrites.clear();
    txn = current.parent;
  }
}

bool StoredExternalHandler::needsTombstone(kj::StringPtr key) {
  kj::Maybe<SyncNestedTransaction&> maybeTxn = currentSyncTxn;
  for (;;) {
    auto& txn = KJ_UNWRAP_OR(maybeTxn, break);
    if (txn.savedWrites.find(key) != kj::none) {
      // Key exists in a parent, so we need a tombstone if overwritten in children.
      return true;
    }
    maybeTxn = txn.parent;
  }
  return false;
}

void StoredExternalHandler::cancelPutExternals(kj::StringPtr key) {
  if (needsTombstone(key)) {
    pendingWrites.upsert(key.clone(), Tombstone(),
        [](auto& existing, auto&& replacement) { existing = kj::mv(replacement); });
  } else {
    pendingWrites.erase(key);
    fulfillIfEmpty();
  }
}

StoredExternalHandler::SyncNestedTransaction::SyncNestedTransaction(StoredExternalHandler& handler)
    : handler(handler),
      parent(handler.currentSyncTxn),
      savedWrites(kj::mv(handler.pendingWrites)) {
  handler.currentSyncTxn = this;
}

StoredExternalHandler::SyncNestedTransaction::~SyncNestedTransaction() noexcept(false) {
  // Cancel this child's own pending writes if they weren't already committed. (If commit() was
  // called, we already merged pendingWrites into our own savedWrites.)
  handler.pendingWrites.clear();

  // Restore handler state.
  handler.pendingWrites = kj::mv(savedWrites);
  handler.currentSyncTxn = parent;

  handler.fulfillIfEmpty();
}

void StoredExternalHandler::SyncNestedTransaction::commit() {
  // Merge all pending writes into the parent set.
  for (auto& entry: handler.pendingWrites) {
    if (parent == kj::none && entry.value.is<Tombstone>()) {
      // Parent is the root transaction, tombstones not needed anymore, just erase the entry.
      savedWrites.erase(entry.key);
    } else {
      // In all other cases, just merge.
      savedWrites.upsert(kj::mv(entry.key), kj::mv(entry.value),
          [](auto& existing, auto&& replacement) { existing = kj::mv(replacement); });
    }
  }
  handler.pendingWrites.clear();
}

// Check if it's time to fulfill `onEmptyFulfiller` and if so, do so.
void StoredExternalHandler::fulfillIfEmpty() {
  if (currentSyncTxn != kj::none) {
    // No need to fulfill yet, we'll do it when the nested transactions unwind.
    return;
  }

  if (pendingWrites.size() > 0) {
    // Not empty yet. Note that the top-level pendingWrites never contains tombstones so we don't
    // have to check for those.
    return;
  }

  KJ_IF_SOME(f, onEmptyFulfiller) {
    f->fulfill();
    onEmptyFulfiller = kj::none;
  }
}

// If there is a pending write for the given key, return its live channel objects. This is used
// when the app tries to read the key back before it is finished writing.
kj::Maybe<kj::Array<kj::Rc<IoChannelFactory::TokenizableChannel>>> StoredExternalHandler::
    findPendingWriteForRead(kj::StringPtr key) {
  // Loop up the sync transaction stack to find a matching key.
  decltype(pendingWrites)* nextMap = &pendingWrites;
  kj::Maybe<SyncNestedTransaction&> nextTxn = currentSyncTxn;
  for (;;) {
    KJ_IF_SOME(pending, nextMap->find(key)) {
      KJ_SWITCH_ONEOF(pending) {
        KJ_CASE_ONEOF(write, PendingWrite) {
          return KJ_MAP(channel, write.channels) { return channel.addRef(); };
        }
        KJ_CASE_ONEOF(_, Tombstone) {
          // In the current transaction, this key has been overwritten with something that has
          // no channels.
          return kj::Array<kj::Rc<IoChannelFactory::TokenizableChannel>>();
        }
      }
    }

    KJ_IF_SOME(txn, nextTxn) {
      nextMap = &txn.savedWrites;
      nextTxn = txn.parent;
    } else {
      break;
    }
  }

  return kj::none;
}

StoredExternalHandler::ExternalsSnapshot StoredExternalHandler::readExternals(kj::StringPtr key) {
  KJ_IF_SOME(pending, findPendingWriteForRead(key)) {
    return kj::mv(pending);
  }
  return sqliteKv.getExternals(key);
}

StoredExternalHandler& StoredExternalHandler::current() {
  // TODO(cleanup): It's a bit ugly that we're plucking the StoredExternalHandler out of the
  //   thread-local IoContext when needed. It really ought to be passed in by the caller of
  //   serializeV8Value() or deserializeV8Value(). However, stringing it through to all the call
  //   sites would be tedious. This tedium will probably be reduced if and when the legacy storage
  //   backend is removed.

  auto& actor = KJ_REQUIRE_NONNULL(
      IoContext::current().getActor(), "serializing/deserializing storage outside of an actor?");
  return actor.getOrCreateStoredExternalHandler();
}

StoredExternalHandler::Serializer::~Serializer() noexcept(false) {
  if (staged) return;
  if (std::uncaught_exceptions() > uncaughtOnEntry) return;
  publish(key);
}

void StoredExternalHandler::Serializer::commit(kj::StringPtr targetKey) {
  KJ_ASSERT(staged);
  publish(targetKey);
}

void StoredExternalHandler::Serializer::publish(kj::StringPtr targetKey) {
  KJ_IF_SOME(state, this->state) {
    PendingWrite pendingWrite;

    pendingWrite.channels = kj::mv(state.channels);

    // NOLINTBEGIN(custom-dtor-throw-during-unwind): continuations, not run by the destructor.
    pendingWrite.writePromise =
        kj::joinPromisesFailFast(state.tokenPromises.releaseAsArray())
            .then([key = targetKey.clone(), weakHandler = state.handler.addWeak()](
                      kj::Array<kj::Array<byte>> tokens) {
      auto& handler = KJ_REQUIRE_NONNULL(
          weakHandler.tryGet(), "StoredExternalHandler destroyed before externals were written");

      // We can't possibly have a sync transaction open at this point because we're in an async
      // continuation. Hence we can assume `pendingWrites` has the final merged set of writes.
      KJ_ASSERT(handler.currentSyncTxn == kj::none);

      // Write the tokens to storage.
      handler.sqliteKv.putExternals(key, kj::mv(tokens));

      // HACK: We're about to erase ourselves from the map, but this would result in
      // self-cancellation. To avoid that, detach this promise first. Since we know the promise
      // is about to be done, detaching it should be safe.
      auto& entry = KJ_ASSERT_NONNULL(handler.pendingWrites.findEntry(key));
      auto& pendingWrite = KJ_ASSERT_NONNULL(entry.value.tryGet<PendingWrite>());
      pendingWrite.writePromise.detach([](kj::Exception&& e) {});

      // Erase ourselves from the map.
      handler.pendingWrites.erase(entry);

      // If that was the last pending write, fulfill the on-empty fulfiller.
      handler.fulfillIfEmpty();
    }).eagerlyEvaluate([weakHandler = state.handler.addWeak()](kj::Exception&& e) {
      // NOLINTNEXTLINE(custom-dtor-throw-during-unwind): a continuation, not run by the destructor.
      auto& handler = KJ_REQUIRE_NONNULL(
          weakHandler.tryGet(), "StoredExternalHandler destroyed before externals were written");
      KJ_IF_SOME(f, handler.onEmptyFulfiller) {
        f->reject(e.clone());
      }
    });
    // NOLINTEND(custom-dtor-throw-during-unwind)

    state.handler.pendingWrites.upsert(targetKey.clone(), kj::mv(pendingWrite),
        [](auto& existing, auto&& replacement) { existing = kj::mv(replacement); });

    // If this was the first pending write, arrange to block the transaction until there are no
    // more writes.
    state.handler.ensureTransactionBlocked();
    this->state = kj::none;
  } else {
    // We didn't store any externals with this put, but we need to cancel any pending write
    // from a previous put.
    KJ_IF_SOME(handler, explicitHandler) {
      handler.cancelPutExternals(targetKey);
    } else KJ_IF_SOME(ioctx, IoContext::tryCurrent()) {
      KJ_IF_SOME(actor, ioctx.getActor()) {
        KJ_IF_SOME(handler, actor.getStoredExternalHandler()) {
          handler.cancelPutExternals(targetKey);
        }
      }
    }
  }
}

void StoredExternalHandler::Serializer::writeChannel(
    kj::Rc<IoChannelFactory::TokenizableChannel> channel,
    kj::Promise<kj::Array<byte>> tokenPromise) {
  State& state = getState();
  state.channels.add(kj::mv(channel));
  state.tokenPromises.add(kj::mv(tokenPromise));
}

StoredExternalHandler::Serializer::State& StoredExternalHandler::Serializer::getState() {
  KJ_IF_SOME(s, this->state) {
    return s;
  } else {
    KJ_IF_SOME(handler, explicitHandler) {
      return this->state.emplace(handler);
    }
    return this->state.emplace(StoredExternalHandler::current());
  }
}

kj::Rc<IoChannelFactory::SubrequestChannel> StoredExternalHandler::Deserializer::
    readSubrequestChannel(IoChannelFactory& factory) {
  KJ_SWITCH_ONEOF(readChannelImpl()) {
    KJ_CASE_ONEOF(channel, kj::Rc<IoChannelFactory::TokenizableChannel>) {
      return KJ_REQUIRE_NONNULL(kj::tryDowncast<IoChannelFactory::SubrequestChannel>(*channel))
          .addRef();
    }
    KJ_CASE_ONEOF(token, kj::ArrayPtr<const byte>) {
      return factory.subrequestChannelFromToken(
          IoChannelFactory::ChannelTokenUsage::STORAGE, token);
    }
  }
  KJ_UNREACHABLE;
}

kj::Rc<IoChannelFactory::ActorClassChannel> StoredExternalHandler::Deserializer::
    readActorClassChannel(IoChannelFactory& factory) {
  KJ_SWITCH_ONEOF(readChannelImpl()) {
    KJ_CASE_ONEOF(channel, kj::Rc<IoChannelFactory::TokenizableChannel>) {
      return KJ_REQUIRE_NONNULL(kj::tryDowncast<IoChannelFactory::ActorClassChannel>(*channel),
          "serialized value doesn't match external type")
          .addRef();
    }
    KJ_CASE_ONEOF(token, kj::ArrayPtr<const byte>) {
      return factory.actorClassFromToken(IoChannelFactory::ChannelTokenUsage::STORAGE, token);
    }
  }
  KJ_UNREACHABLE;
}

kj::Rc<IoChannelFactory::RpcChannel> StoredExternalHandler::Deserializer::readRpcChannel(
    IoChannelFactory& factory) {
  KJ_SWITCH_ONEOF(readChannelImpl()) {
    KJ_CASE_ONEOF(channel, kj::Rc<IoChannelFactory::TokenizableChannel>) {
      return KJ_REQUIRE_NONNULL(kj::tryDowncast<IoChannelFactory::RpcChannel>(*channel),
          "serialized value doesn't match external type")
          .addRef();
    }
    KJ_CASE_ONEOF(token, kj::ArrayPtr<const byte>) {
      return factory.rpcChannelFromToken(IoChannelFactory::ChannelTokenUsage::STORAGE, token);
    }
  }
  KJ_UNREACHABLE;
}

StoredExternalHandler::Deserializer::State& StoredExternalHandler::Deserializer::getState() {
  KJ_IF_SOME(s, this->state) {
    return s;
  } else {
    auto& state = this->state.emplace();
    KJ_IF_SOME(pinned, this->pinnedExternals) {
      state.externals = kj::mv(pinned);
      this->pinnedExternals = kj::none;
      return state;
    }

    auto& handler = StoredExternalHandler::current();
    // When first initializing the state, acquire the externals table.
    KJ_IF_SOME(pending, handler.findPendingWriteForRead(key)) {
      // A recent write to this key is still pending. Use the associated in-memory channels.
      state.externals = kj::mv(pending);
    } else {
      // Read the tokens from the externals table in the database.
      state.externals = handler.sqliteKv.getExternals(key);
    }

    return state;
  }
}

kj::OneOf<kj::Rc<IoChannelFactory::TokenizableChannel>, kj::ArrayPtr<const byte>>
StoredExternalHandler::Deserializer::readChannelImpl() {
  auto& state = getState();
  uint idx = state.index++;

  KJ_SWITCH_ONEOF(state.externals) {
    KJ_CASE_ONEOF(channels, kj::Array<kj::Rc<IoChannelFactory::TokenizableChannel>>) {
      KJ_REQUIRE(idx < channels.size(), "serialized value doesn't match pending externals?");
      return channels[idx].addRef();
    }
    KJ_CASE_ONEOF(tokens, kj::Array<kj::Array<byte>>) {
      KJ_REQUIRE(idx < tokens.size(), "serialized value doesn't match stored externals?");
      return tokens[idx].asPtr().asConst();
    }
  }
  KJ_UNREACHABLE;
}

void StoredExternalHandler::Deserializer::assertDone() {
  KJ_IF_SOME(s, state) {
    KJ_SWITCH_ONEOF(s.externals) {
      KJ_CASE_ONEOF(channels, kj::Array<kj::Rc<IoChannelFactory::TokenizableChannel>>) {
        KJ_REQUIRE(s.index == channels.size());
      }
      KJ_CASE_ONEOF(tokens, kj::Array<kj::Array<byte>>) {
        KJ_REQUIRE(s.index == tokens.size());
      }
    }
  }
}

}  // namespace workerd
