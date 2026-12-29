// Copyright (c) 2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "hyperdrive.h"

#include "sockets.h"

#include <workerd/api/global-scope.h>
#include <workerd/io/worker-interface.h>
#include <workerd/util/entropy.h>
#include <workerd/util/weak-refs.h>

#include <kj/compat/http.h>
#include <kj/encoding.h>
#include <kj/string.h>

namespace workerd::api {
Hyperdrive::Hyperdrive(
    uint clientIndex, kj::String database, kj::String user, kj::String password, kj::String scheme)
    : clientIndex(clientIndex),
      database(kj::mv(database)),
      user(kj::mv(user)),
      password(kj::mv(password)),
      scheme(kj::mv(scheme)) {
  kj::FixedArray<kj::byte, 16> randomBytes;
  getEntropy(randomBytes.asPtr());
  randomHost = kj::str(kj::encodeHex(randomBytes), ".hyperdrive.local");
}

jsg::Ref<Socket> Hyperdrive::connect(jsg::Lock& js) {
  auto settlement = kj::rc<ConnectSettlement>();
  auto connPromise = connectToDb(settlement.addRef());

  auto paf = kj::newPromiseAndFulfiller<kj::Maybe<kj::Exception>>();
  using Fulfiller = kj::PromiseFulfiller<kj::Maybe<kj::Exception>>;
  auto holder = kj::heap<WeakOwner<kj::Own<Fulfiller>>>(kj::mv(paf.fulfiller));
  auto conn = kj::newPromisedStream(
      connPromise
          .then([weakHolder = holder->addWeak()](kj::Own<kj::AsyncIoStream> stream) {
    KJ_REQUIRE_NONNULL(weakHolder.tryGet(), "connect fulfiller destroyed").get()->fulfill(kj::none);
    return kj::mv(stream);
  }, [weakHolder = holder->addWeak()](kj::Exception e) {
    KJ_LOG(WARNING, "failed to connect to local database", e);
    KJ_REQUIRE_NONNULL(weakHolder.tryGet(), "connect fulfiller destroyed")
        .get()
        ->fulfill(e.clone());
    return kj::mv(e);
  }).attach(kj::mv(holder)));

  // TODO(someday): Support TLS? It's not at all necessary since we're connecting locally, but
  // some users may want it anyway.
  auto nullTlsStarter = kj::heap<kj::TlsStarterCallback>();
  auto sock =
      setupSocket(js, kj::mv(conn), kj::str(getHost(), ":", getPort()), kj::none /* localAddress */,
          kj::none /* tls */, kj::none, kj::mv(nullTlsStarter), SecureTransportKind::OFF,
          SocketProtocol::TCP, kj::str(this->randomHost), false, kj::none /* maybeOpenedPrPair */);
  sock->setConnectSettlement(kj::mv(settlement));
  sock->handleProxyStatus(js, kj::mv(paf.promise));
  return sock;
}

kj::StringPtr Hyperdrive::getDatabase() {
  return this->database;
}

kj::StringPtr Hyperdrive::getUser() {
  return this->user;
}
kj::StringPtr Hyperdrive::getPassword() {
  return this->password;
}

kj::StringPtr Hyperdrive::getScheme() {
  return this->scheme;
}

void Hyperdrive::registerConnectOverride() {
  if (registeredConnectOverride) {
    return;
  }
  auto& globalScope = IoContext::current().getCurrentLock().getGlobalScope();
  auto port = getPort();

  // Assign a synthetic IPv4 from 240.0.0.0/16 (within the reserved, non-routable 240.0.0.0/4 block)
  // so it can never collide with a real host the Worker might legitimately connect to. The low 16
  // bits identify this binding; start at a random suffix and walk until we find one not already
  // claimed by another Hyperdrive binding.
  kj::FixedArray<kj::byte, 2> suffixBytes;
  getEntropy(suffixBytes.asPtr());
  uint16_t start = (static_cast<uint16_t>(suffixBytes[0]) << 8) | suffixBytes[1];
  uint16_t suffix = start;
  for (;;) {
    auto candidate = kj::str("240.0.", suffix >> 8, ".", suffix & 0xff);
    if (globalScope.getConnectOverride(kj::str(candidate, ":", port)) == kj::none) {
      randomIp = kj::mv(candidate);
      break;
    }
    JSG_REQUIRE(++suffix != start, Error, "no free Hyperdrive address available");
  }

  // Hyperdrive serves a local plaintext connection and keeps ignoring the socket options, as it
  // did before connect overrides received them. Refusing options it can't honor, such as
  // `secureTransport`, could break database drivers that already pass them.
  globalScope.setConnectOverride(kj::str(randomHost, ":", port),
      [self = JSG_THIS](
          jsg::Lock& js, jsg::Optional<SocketOptions>) mutable { return self->connect(js); });
  globalScope.setConnectOverride(kj::str(randomIp, ":", port),
      [self = JSG_THIS](
          jsg::Lock& js, jsg::Optional<SocketOptions>) mutable { return self->connect(js); });
  globalScope.setDnsOverride(kj::str(randomHost), kj::str(randomIp));
  registeredConnectOverride = true;
}

kj::StringPtr Hyperdrive::getHost() {
  // Reading the host/IP lazily registers the overrides that route it through Hyperdrive.
  registerConnectOverride();
  return randomHost;
}

kj::StringPtr Hyperdrive::getIP() {
  registerConnectOverride();
  return randomIp;
}

// We currently only support Postgres and MySQL
uint16_t Hyperdrive::getPort() {
  if (scheme == "mysql") {
    return 3306;
  }

  // We default to postgres if the scheme is not mysql
  return 5432;
}

kj::String Hyperdrive::getConnectionString() {
  // MySQL: `?ssl-mode=disabled`
  // PostgreSQL: `?sslmode=disable`
  auto sslParameter = scheme == "mysql" ? "?ssl-mode=disabled" : "?sslmode=disable";
  return kj::str(getScheme(), "://", getUser(), ":", getPassword(), "@", getHost(), ":", getPort(),
      "/", getDatabase(), sslParameter);
}

kj::Promise<kj::Own<kj::AsyncIoStream>> Hyperdrive::connectToDb(
    kj::Rc<ConnectSettlement> settlement) {
  bool handedOff = false;
  KJ_DEFER({
    if (!handedOff) {
      settlement->markSettled();
    }
  });
  auto& context = IoContext::current();
  auto service = context.getSubrequestChannel(
      this->clientIndex, true, kj::none, kj::ConstString("hyperdrive_connect"_kjc));

  kj::HttpHeaderTable headerTable;
  kj::HttpHeaders headers(headerTable);

  auto client = asHttpClientForConnect(kj::mv(service), settlement.addRef());
  handedOff = true;
  auto connectReq =
      client->connect(kj::str(getHost(), ":", getPort()), headers, kj::HttpConnectSettings{});

  auto status = co_await connectReq.status;

  if (status.statusCode >= 200 && status.statusCode < 300) {
    co_return kj::mv(connectReq.connection).attach(kj::mv(client));
  }

  KJ_IF_SOME(e, status.errorBody) {
    try {
      auto errorBody = co_await e->readAllText();
      kj::throwException(
          KJ_EXCEPTION(FAILED, kj::str("unexpected error connecting to database: ", errorBody)));
    } catch (const kj::Exception& e) {
      kj::throwException(KJ_EXCEPTION(FAILED,
          kj::str("unexpected error connecting to database "
                  "and couldn't read error details: ",
              e)));
    }
  } else {
    kj::throwException(KJ_EXCEPTION(
        FAILED, kj::str("unexpected error connecting to database: ", status.statusText)));
  }
}
kj::Maybe<kj::Own<jsg::Wrappable>> Hyperdrive::snapshotClone() const {
  return ownAsWrappable(kj::refcounted<Hyperdrive>(SnapshotCloneTag{}, *this));
}

bool isHyperdriveWrapperModule(kj::StringPtr moduleName) {
  return moduleName == "cloudflare-internal:hyperdrive-postgres-api"_kj ||
      moduleName == "cloudflare-internal:hyperdrive-mysql-api"_kj;
}

}  // namespace workerd::api
