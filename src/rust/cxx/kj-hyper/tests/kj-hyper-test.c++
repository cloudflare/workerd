// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// kj-hyper against kj's HTTP contracts: a kj::HttpService served by kj-hyper, and kj-hyper's
// client behind kj::newHttpClient(kj::HttpService&), checked on the wire and through kj's
// interfaces. The event loop is the tokio-backed kj::setupAsyncIo() every kj_test binary links.

#include "kj-hyper-test/lib.rs.h"

#include <kj-hyper/kj-hyper.h>

#include <kj/async-io.h>
#include <kj/compat/http.h>
#include <kj/debug.h>
#include <kj/test.h>

#if !_WIN32
#include <sys/socket.h>
#endif

#include <cstdlib>

namespace kj_hyper_test {
namespace {

class TestService final: public kj::HttpService {
 public:
  TestService(kj::HttpHeaderTable& table, kj::HttpHeaderId xCustom)
      : table(table),
        xCustom(xCustom) {}

  bool sawContentLength = false;
  // Fulfilled when a hanging request is cancelled.
  kj::PromiseFulfillerPair<void> cancelled = kj::newPromiseAndFulfiller<void>();
  // /tail responds, then waits on `tailRelease`; `tailEnded` reports whether it got past it.
  kj::PromiseFulfillerPair<void> tailRelease = kj::newPromiseAndFulfiller<void>();
  kj::PromiseFulfillerPair<bool> tailEnded = kj::newPromiseAndFulfiller<bool>();
  // /abort-mid-body writes, aborts its body on `abortBody`, drops it, and fails on `failCall`.
  kj::PromiseFulfillerPair<void> abortBody = kj::newPromiseAndFulfiller<void>();
  kj::PromiseFulfillerPair<void> failCall = kj::newPromiseAndFulfiller<void>();
  // Fulfilled when the WebSocket of /ws-aborted reports `whenAborted()`.
  kj::PromiseFulfillerPair<void> aborted = kj::newPromiseAndFulfiller<void>();
  // Requests to /gate wait on this; `inFlight` counts them.
  kj::PromiseFulfillerPair<void> gateOpen = kj::newPromiseAndFulfiller<void>();
  kj::ForkedPromise<void> gate = gateOpen.promise.fork();
  kj::uint inFlight = 0;
  // /headers-later waits on this before it reads the request's headers.
  kj::PromiseFulfillerPair<void> headersLater = kj::newPromiseAndFulfiller<void>();
  // Fulfilled when /headers-later starts waiting on `headersLater`.
  kj::PromiseFulfillerPair<void> headersLaterArrived = kj::newPromiseAndFulfiller<void>();
  kj::uint requestCount = 0;
  bool receiveFailed = false;
  kj::Maybe<kj::String> overwriteError;

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      Response& response) override {
    kj::HttpHeaders responseHeaders(table);
    ++requestCount;
    if (headers.isWebSocket()) {
      if (url == "/ws-deflate") {
        // As workerd does in MANUAL_COMPRESSION mode: accept what the client offered.
        KJ_IF_SOME(offer, headers.get(kj::HttpHeaderId::SEC_WEBSOCKET_EXTENSIONS)) {
          responseHeaders.set(kj::HttpHeaderId::SEC_WEBSOCKET_EXTENSIONS, kj::str(offer));
        }
      }
      if (url == "/ws-refuse") {
        response.send(403, "Nope", responseHeaders, static_cast<uint64_t>(0));
        co_return;
      }
      auto ws = response.acceptWebSocket(responseHeaders);
      if (url == "/ws-extensions") {
        // Reports the offer it received, verbatim.
        co_await ws->send(
            headers.get(kj::HttpHeaderId::SEC_WEBSOCKET_EXTENSIONS).orDefault("none"));
        co_await ws->close(1000, "");
        co_return;
      }
      if (url == "/ws-small") {
        try {
          co_await ws->receive(16);
        } catch (...) {
          receiveFailed = true;
        }
        co_return;
      }
      if (url == "/ws-abort") {
        co_await ws->receive();
        ws->abort();
        co_return;
      }
      if (url == "/ws-aborted") {
        co_await ws->whenAborted();
        aborted.fulfiller->fulfill();
        co_return;
      }
      if (url == "/ws-app-close") {
        // Answers the peer's Close with a different one of its own; a protocol violation ends it.
        try {
          auto message = co_await ws->receive();
          KJ_EXPECT(message.is<kj::WebSocket::Close>());
          co_await ws->close(4000, "app");
        } catch (...) {}
        co_return;
      }
      for (;;) {
        auto message = co_await ws->receive();
        KJ_SWITCH_ONEOF(message) {
          KJ_CASE_ONEOF(text, kj::String) {
            co_await ws->send(text);
          }
          KJ_CASE_ONEOF(data, kj::Array<kj::byte>) {
            co_await ws->send(data);
          }
          KJ_CASE_ONEOF(close, kj::WebSocket::Close) {
            co_await ws->close(close.code, close.reason);
            co_return;
          }
        }
      }
    } else if (url == "/echo") {
      auto text = co_await requestBody.readAllText();
      responseHeaders.setPtr(xCustom, "v");
      auto out = response.send(403, "Unauthorized", responseHeaders, text.size());
      co_await out->write(text.asBytes());
    } else if (url == "/head-length") {
      // A response to HEAD that describes the representation a GET would get.
      responseHeaders.setPtr(kj::HttpHeaderId::CONTENT_LENGTH, "123");
      response.send(200, "OK", responseHeaders, static_cast<uint64_t>(0));
    } else if (url == "/overwrite") {
      auto out = response.send(200, "OK", responseHeaders, static_cast<uint64_t>(5));
      try {
        co_await out->write("0123456789"_kj.asBytes());
      } catch (...) {
        overwriteError = kj::str(kj::getCaughtExceptionAsKj().getDescription());
      }
      co_await out->write("hello"_kj.asBytes());
    } else if (url == "/hello") {
      auto out = response.send(200, "OK", responseHeaders, static_cast<uint64_t>(5));
      co_await out->write("hello"_kj.asBytes());
    } else if (url == "/no-content") {
      response.send(204, "No Content", responseHeaders, static_cast<uint64_t>(0));
    } else if (url == "/stream") {
      // Echoes the request body, with the response length unknown.
      auto out = response.send(200, "OK", responseHeaders, kj::none);
      co_await requestBody.pumpTo(*out);
    } else if (url == "/method") {
      // Reports the method as the service received it, and the body it came with.
      auto text = co_await requestBody.readAllText();
      auto report = kj::str(
          method, method.known() == kj::HttpMethod::Known::OTHER ? " other " : " known ", text);
      auto out = response.send(200, "OK", responseHeaders, report.size());
      co_await out->write(report.asBytes());
    } else if (url == "/framing") {
      // Reports how the request body was framed and how long it was.
      auto text = co_await requestBody.readAllText();
      auto report = kj::str(
          "content-length=", headers.get(kj::HttpHeaderId::CONTENT_LENGTH).orDefault("none"),
          " transfer-encoding=", headers.get(kj::HttpHeaderId::TRANSFER_ENCODING).orDefault("none"),
          " size=", text.size());
      auto out = response.send(200, "OK", responseHeaders, report.size());
      co_await out->write(report.asBytes());
    } else if (url == "/count") {
      auto body = co_await requestBody.readAllBytes();
      auto report = kj::str(body.size());
      auto out = response.send(200, "OK", responseHeaders, report.size());
      co_await out->write(report.asBytes());
    } else if (url == "/large") {
      // 8 MiB in 64 KiB writes, each waiting on the reader.
      auto out = response.send(200, "OK", responseHeaders, static_cast<uint64_t>(8 << 20));
      auto chunk = kj::heapArray<kj::byte>(64 << 10);
      chunk.asPtr().fill('x');
      for (auto i: kj::range(0, 128)) {
        (void)i;
        co_await out->write(chunk);
      }
    } else if (url == "/headers") {
      // Echoes every request header it did not recognize, in order.
      headers.forEach([&](kj::StringPtr name, kj::StringPtr value) {
        if (name.startsWith("X-") || name.startsWith("x-")) {
          responseHeaders.add(kj::str(name), kj::str(value));
        }
      });
      response.send(200, "OK", responseHeaders, static_cast<uint64_t>(0));
    } else if (url == "/headers-later") {
      // Lists every request header as kj has it, once the call has gone async.
      headersLaterArrived.fulfiller->fulfill();
      co_await headersLater.promise;
      kj::Vector<kj::String> lines;
      headers.forEach([&](kj::StringPtr name, kj::StringPtr value) {
        lines.add(kj::str(name, ": ", value, "\n"));
      });
      auto listing = kj::strArray(lines, "");
      auto out = response.send(200, "OK", responseHeaders, listing.size());
      co_await out->write(listing.asBytes());
    } else if (url == "/spellings") {
      // Repeated, empty and oddly spelled headers, Set-Cookie (in the table) among them.
      responseHeaders.addPtrPtr("Set-Cookie", "a=1");
      responseHeaders.addPtrPtr("x-lower", "1");
      responseHeaders.addPtrPtr("Set-Cookie", "b=2");
      responseHeaders.addPtrPtr("X-UPPER", "2");
      responseHeaders.addPtrPtr("X-Empty", "");
      responseHeaders.addPtrPtr("X-Dup", "1");
      responseHeaders.addPtrPtr("x-dup", "2");
      response.send(200, "OK", responseHeaders, static_cast<uint64_t>(0));
    } else if (url == "/order" || url == "/order-chunked") {
      // Headers of every kind, set in another order than the one kj writes them in.
      responseHeaders.addPtrPtr("X-Unindexed-B", "1");
      responseHeaders.setPtr(xCustom, "v");
      responseHeaders.setPtr(kj::HttpHeaderId::CONTENT_TYPE, "text/plain");
      responseHeaders.addPtrPtr("x-unindexed-a", "2");
      // Connection-level headers are the server's to write, not the application's.
      responseHeaders.setPtr(kj::HttpHeaderId::CONNECTION, "keep-alive");
      responseHeaders.setPtr(kj::HttpHeaderId::CONTENT_LENGTH, "999");
      kj::Maybe<uint64_t> size;
      if (url == "/order") size = 5;
      auto out = response.send(200, "OK", responseHeaders, size);
      co_await out->write("hello"_kj.asBytes());
    } else if (url == "/not-found") {
      auto out = response.send(404, "Not Found", responseHeaders, static_cast<uint64_t>(7));
      co_await out->write("missing"_kj.asBytes());
    } else if (url == "/not-modified") {
      response.send(304, "Not Modified", responseHeaders, static_cast<uint64_t>(0));
    } else if (url == "/gate") {
      ++inFlight;
      co_await gate.addBranch();
      --inFlight;
      response.send(200, "OK", responseHeaders, static_cast<uint64_t>(0));
    } else if (url == "/hang") {
      KJ_DEFER(cancelled.fulfiller->fulfill());
      co_await kj::Promise<void>(kj::NEVER_DONE);
    } else if (url == "/tail") {
      bool finished = false;
      KJ_DEFER(tailEnded.fulfiller->fulfill(kj::cp(finished)));
      response.send(200, "OK", responseHeaders, static_cast<uint64_t>(0));
      co_await tailRelease.promise;
      finished = true;
    } else if (url == "/unimplemented") {
      KJ_UNIMPLEMENTED("not here");
    } else if (url == "/disconnected") {
      kj::throwException(KJ_EXCEPTION(DISCONNECTED, "gone"));
    } else if (url == "/fail-mid-body") {
      auto out = response.send(200, "OK", responseHeaders, static_cast<uint64_t>(10));
      co_await out->write("hello"_kj.asBytes());
      KJ_FAIL_REQUIRE("failed mid-body");
    } else if (url == "/abort-mid-body") {
      // As a pump whose source fails: the body is aborted and dropped before the call fails.
      auto out = response.send(200, "OK", responseHeaders, kj::none);
      co_await out->write("hello"_kj.asBytes());
      co_await abortBody.promise;
      out->abortWrite(KJ_EXCEPTION(FAILED, "the body's source failed"));
      out = nullptr;
      co_await failCall.promise;
      KJ_FAIL_REQUIRE("failed mid-body");
    } else if (url == "/no-response") {
      co_return;
    } else if (url == "/accept-plain") {
      response.acceptWebSocket(responseHeaders);
    } else if (url == "/throw") {
      KJ_FAIL_REQUIRE("the service failed");
    } else {
      sawContentLength = headers.get(kj::HttpHeaderId::CONTENT_LENGTH) != kj::none;
      response.send(200, "OK", responseHeaders, static_cast<uint64_t>(0));
    }
  }

  kj::Promise<void> connect(kj::StringPtr host,
      const kj::HttpHeaders& headers,
      kj::AsyncIoStream& connection,
      ConnectResponse& response,
      kj::HttpConnectSettings settings) override {
    if (host == "throw.example:1") {
      KJ_FAIL_REQUIRE("the tunnel failed");
    }
    if (host == "reject.example:1") {
      auto body =
          response.reject(403, "Forbidden", kj::HttpHeaders(table), static_cast<uint64_t>(4));
      co_await body->write("nope"_kj.asBytes());
      co_return;
    }
    kj::HttpHeaders accepted(table);
    if (host == "framed.example:1") accepted.setPtr(kj::HttpHeaderId::CONTENT_LENGTH, "0");
    response.accept(200, "OK", accepted);
    kj::byte buffer[256]{};
    for (;;) {
      auto n = co_await connection.tryRead(buffer, 1, sizeof(buffer));
      if (n == 0) co_return;
      co_await connection.write(kj::arrayPtr(buffer, n));
    }
  }

 private:
  kj::HttpHeaderTable& table;
  kj::HttpHeaderId xCustom;
};

// kj-hyper's client as the kj::HttpService kj::newHttpClient() adapts.
class RustClientService final: public kj::HttpService {
 public:
  explicit RustClientService(::rust::Box<TestClient> client): client(kj::mv(client)) {}

  kj::Promise<void> request(kj::HttpMethod method,
      kj::StringPtr url,
      const kj::HttpHeaders& headers,
      kj::AsyncInputStream& requestBody,
      Response& response) override {
    return client->request(
        kj::rust::httpMethodToRust(method), slice(url), headers, requestBody, response);
  }

  kj::Promise<void> connect(kj::StringPtr host,
      const kj::HttpHeaders& headers,
      kj::AsyncIoStream& connection,
      ConnectResponse& response,
      kj::HttpConnectSettings settings) override {
    return client->connect(slice(host), headers, connection, response);
  }

  kj::Own<kj::AsyncIoStream> takePeer() {
    return client->take_peer();
  }

 private:
  static ::rust::Slice<const uint8_t> slice(kj::StringPtr text) {
    return {text.asBytes().begin(), text.size()};
  }

  ::rust::Box<TestClient> client;
};

struct Fixture {
  kj::AsyncIoContext io = kj::setupAsyncIo();
  kj::WaitScope& ws = io.waitScope;
  kj::Timer& timer = io.provider->getTimer();
  kj::HttpHeaderTable::Builder builder;
  kj::HttpHeaderId xCustom = builder.add("X-Custom-Header");
  // Indexed, so that kj keeps a repeated Set-Cookie apart rather than joining it.
  kj::HttpHeaderId setCookie = builder.add("Set-Cookie");
  kj::Own<kj::HttpHeaderTable> table = builder.build();
  TestService service{*table, xCustom};
  ::rust::Box<TestServer> server = start_server(&service, table.get(), true);

  kj::Own<kj::NetworkAddress> address() {
    return io.provider->getNetwork().parseAddress("127.0.0.1", server->port()).wait(ws);
  }

  kj::Own<kj::AsyncIoStream> connect() {
    return address()->connect().wait(ws);
  }

  // kj-hyper's client of the server's port, behind kj's HttpClient interface.
  kj::Own<kj::HttpClient> client() {
    auto service = kj::heap<RustClientService>(new_client(table.get(), server->port(), true));
    return kj::newHttpClient(*service).attach(kj::mv(service));
  }

  // kj-hyper's client of one pipe, and the pipe's other end for the test to answer on.
  struct PipeClient {
    kj::Own<kj::HttpClient> client;
    kj::Own<kj::AsyncIoStream> peer;
  };
  PipeClient pipeClient(bool peerIsProxy = false) {
    auto service = kj::heap<RustClientService>(new_pipe_client(table.get(), true, peerIsProxy));
    auto peer = service->takePeer();
    return {kj::newHttpClient(*service).attach(kj::mv(service)), kj::mv(peer)};
  }
};

kj::String readBytes(kj::WaitScope& ws, kj::AsyncInputStream& stream, size_t size) {
  auto buffer = kj::heapArray<char>(size);
  auto n = stream.tryRead(buffer.begin(), size, size).wait(ws);
  return kj::heapString(buffer.first(n));
}

bool isEof(kj::WaitScope& ws, kj::AsyncInputStream& stream) {
  char c;
  return stream.tryRead(&c, 1, 1).wait(ws) == 0;
}

kj::Promise<kj::String> readHead(kj::AsyncInputStream& stream) {
  kj::Vector<char> head;
  while (!head.asPtr().endsWith("\r\n\r\n"_kjc)) {
    char c;
    if (co_await stream.tryRead(&c, 1, 1) == 0) break;
    head.add(c);
  }
  co_return kj::heapString(head.asPtr());
}

// A WebSocket handshake on a raw connection; returns the response head.
kj::String upgrade(Fixture& f, kj::AsyncIoStream& conn, kj::StringPtr path) {
  conn.write(kj::str("GET ", path,
                 " HTTP/1.1\r\nHost: foo\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                 "Sec-WebSocket-Key: AAAAAAAAAAAAAAAAAAAAAA==\r\nSec-WebSocket-Version: 13\r\n\r\n")
                 .asBytes())
      .wait(f.ws);
  return readHead(conn).wait(f.ws);
}

kj::String bytes(std::initializer_list<kj::byte> b) {
  return kj::heapString(kj::arrayPtr(b.begin(), b.size()).asChars());
}

// Reads a chunked body to its terminating chunk and returns the payload.
kj::String readChunked(kj::WaitScope& ws, kj::AsyncInputStream& stream) {
  kj::Vector<char> payload;
  for (;;) {
    kj::Vector<char> line;
    while (!line.asPtr().endsWith("\r\n"_kjc)) {
      char c;
      KJ_REQUIRE(stream.tryRead(&c, 1, 1).wait(ws) == 1, "EOF inside a chunk size");
      line.add(c);
    }
    auto size = strtoul(kj::heapString(line.asPtr().first(line.size() - 2)).cStr(), nullptr, 16);
    auto chunk = readBytes(ws, stream, size + 2);
    KJ_REQUIRE(chunk.endsWith("\r\n"));
    if (size == 0) return kj::heapString(payload.asPtr());
    payload.addAll(chunk.first(size));
  }
}

// =======================================================================================
// Server and client round trips.

KJ_TEST("server writes the service's header spellings, reason phrase and body") {
  Fixture f;
  auto conn = f.connect();
  conn->write("POST /echo HTTP/1.1\r\nHost: foo\r\nContent-Length: 5\r\n\r\nhello"_kj.asBytes())
      .wait(f.ws);
  auto head = readHead(*conn).wait(f.ws);
  KJ_EXPECT(head.startsWith("HTTP/1.1 403 Unauthorized\r\n"), head);
  KJ_EXPECT(head.contains("\r\nX-Custom-Header: v\r\n"), head);
  KJ_EXPECT(head.contains("\r\nContent-Length: 5\r\n"), head);
  KJ_EXPECT(readBytes(f.ws, *conn, 5) == "hello");
}

KJ_TEST("client round trip, and an empty GET carries no Content-Length") {
  Fixture f;
  auto client = f.client();
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");

  auto empty = client->request(kj::HttpMethod::GET, "/length", headers, static_cast<uint64_t>(0));
  auto emptyResponse = empty.response.wait(f.ws);
  KJ_EXPECT(emptyResponse.statusCode == 200);
  emptyResponse.body->readAllText().wait(f.ws);
  KJ_EXPECT(!f.service.sawContentLength);

  auto request = client->request(kj::HttpMethod::POST, "/echo", headers, static_cast<uint64_t>(5));
  request.body->write("hello"_kj.asBytes()).wait(f.ws);
  request.body = nullptr;
  auto response = request.response.wait(f.ws);
  KJ_EXPECT(response.statusCode == 403);
  KJ_EXPECT(response.statusText == "Unauthorized");
  KJ_EXPECT(KJ_ASSERT_NONNULL(response.headers->get(f.xCustom)) == "v");
  KJ_EXPECT(response.body->readAllText().wait(f.ws) == "hello");
}

KJ_TEST("WebSocket echo over the client and server") {
  Fixture f;
  auto client = f.client();
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  auto response = client->openWebSocket("/ws", headers).wait(f.ws);
  KJ_ASSERT(response.statusCode == 101);
  auto& ws = *response.webSocketOrBody.get<kj::Own<kj::WebSocket>>();
  ws.send("hi"_kj).wait(f.ws);
  KJ_EXPECT(ws.receive().wait(f.ws).get<kj::String>() == "hi");
  ws.close(1000, "bye").wait(f.ws);
  auto close = ws.receive().wait(f.ws).get<kj::WebSocket::Close>();
  KJ_EXPECT(close.code == 1000);
  KJ_EXPECT(close.reason == "bye");
}

KJ_TEST("server negotiates permessage-deflate and compresses with context takeover") {
  Fixture f;
  auto conn = f.connect();
  conn->write("GET /ws-deflate HTTP/1.1\r\nHost: foo\r\nUpgrade: websocket\r\n"
              "Connection: Upgrade\r\nSec-WebSocket-Key: AAAAAAAAAAAAAAAAAAAAAA==\r\n"
              "Sec-WebSocket-Version: 13\r\n"
              "Sec-WebSocket-Extensions: permessage-deflate; client_max_window_bits\r\n\r\n"_kj
                  .asBytes())
      .wait(f.ws);
  auto head = readHead(*conn).wait(f.ws);
  KJ_EXPECT(head.startsWith("HTTP/1.1 101 Switching Protocols\r\n"), head);
  KJ_EXPECT(head.contains("\r\nConnection: Upgrade\r\n"), head);
  KJ_EXPECT(head.contains("\r\nUpgrade: websocket\r\n"), head);
  KJ_EXPECT(head.contains("\r\nSec-WebSocket-Accept: ICX+Yqv66kxgM0FcWaLWlFLwTAI=\r\n"), head);
  KJ_EXPECT(head.contains(
                "\r\nSec-WebSocket-Extensions: permessage-deflate; client_max_window_bits=15\r\n"),
      head);

  // RFC 7692 section 7.2.3.2: "Hello" twice; the second refers back to the first.
  static constexpr kj::byte HELLO_FIRST[] = {0xc1, 0x07, 0xf2, 0x48, 0xcd, 0xc9, 0xc9, 0x07, 0x00};
  static constexpr kj::byte HELLO_AGAIN[] = {0xc1, 0x05, 0xf2, 0x00, 0x11, 0x00, 0x00};
  for (const auto& frame: {kj::arrayPtr(HELLO_FIRST), kj::arrayPtr(HELLO_AGAIN)}) {
    conn->write(frame).wait(f.ws);
    KJ_EXPECT(readBytes(f.ws, *conn, frame.size()) == kj::heapString(frame.asChars()));
  }
}

KJ_TEST("client and server round-trip messages over permessage-deflate") {
  Fixture f;
  auto client = f.client();
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  headers.setPtr(kj::HttpHeaderId::SEC_WEBSOCKET_EXTENSIONS,
      "permessage-deflate; server_no_context_takeover; client_max_window_bits=9");
  auto response = client->openWebSocket("/ws-deflate", headers).wait(f.ws);
  KJ_ASSERT(response.statusCode == 101);
  KJ_EXPECT(KJ_ASSERT_NONNULL(response.headers->get(kj::HttpHeaderId::SEC_WEBSOCKET_EXTENSIONS)) ==
      "permessage-deflate; server_no_context_takeover; client_max_window_bits=9");
  auto& ws = *response.webSocketOrBody.get<kj::Own<kj::WebSocket>>();

  auto parts = kj::heapArray<kj::StringPtr>(10000);
  for (auto& part: parts) part = "compress me "_kj;
  auto text = kj::strArray(parts, "");
  auto binary = kj::heapArray<kj::byte>(50000);
  uint32_t state = 7;
  for (auto& b: binary) {
    state = state * 1664525 + 1013904223;
    b = state >> 24;
  }
  for (auto round: kj::range(0, 3)) {
    ws.send(text).wait(f.ws);
    KJ_EXPECT(ws.receive().wait(f.ws).get<kj::String>() == text, round);
    ws.send(binary).wait(f.ws);
    KJ_EXPECT(ws.receive().wait(f.ws).get<kj::Array<kj::byte>>() == binary, round);
  }
}

KJ_TEST("text messages pass through as bytes, unvalidated") {
  Fixture f;
  auto conn = f.connect();
  KJ_EXPECT(upgrade(f, *conn, "/ws").startsWith("HTTP/1.1 101 "));
  conn->write(bytes({0x81, 0x82, 0, 0, 0, 0, 0xff, 0xfe}).asBytes()).wait(f.ws);
  KJ_EXPECT(readBytes(f.ws, *conn, 4) == bytes({0x81, 0x02, 0xff, 0xfe}));
}

KJ_TEST("the application answers a Close; the WebSocket does not echo it") {
  Fixture f;
  auto conn = f.connect();
  KJ_EXPECT(upgrade(f, *conn, "/ws-app-close").startsWith("HTTP/1.1 101 "));
  conn->write(bytes({0x88, 0x82, 0, 0, 0, 0, 0x03, 0xe8}).asBytes()).wait(f.ws);
  KJ_EXPECT(readBytes(f.ws, *conn, 7) == bytes({0x88, 0x05, 0x0f, 0xa0, 'a', 'p', 'p'}));
}

KJ_TEST("an oversized frame is refused from its header with Close 1009") {
  Fixture f;
  auto conn = f.connect();
  KJ_EXPECT(upgrade(f, *conn, "/ws-app-close").startsWith("HTTP/1.1 101 "));
  // A 1 GiB binary frame's header, and none of its payload.
  conn->write(bytes({0x82, 0xff, 0, 0, 0, 0, 0x40, 0, 0, 0, 0, 0, 0, 0}).asBytes()).wait(f.ws);
  auto close = readBytes(f.ws, *conn, 4);
  KJ_EXPECT(close[0] == '\x88');
  KJ_EXPECT(close.slice(2) == bytes({0x03, 0xf1}));
}

KJ_TEST("a refused WebSocket carries its status text") {
  Fixture f;
  auto client = f.client();
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  auto response = client->openWebSocket("/ws-refuse", headers).wait(f.ws);
  KJ_EXPECT(response.statusCode == 403);
  KJ_EXPECT(response.statusText == "Nope");
}

// Answers one request head on `conn` with `response`, then waits for `done`.
kj::Promise<void> fakeServer(
    kj::AsyncIoStream& conn, kj::StringPtr response, kj::Promise<void> done = kj::NEVER_DONE) {
  co_await readHead(conn);
  co_await conn.write(response.asBytes());
  co_await done;
}

// Accepts one WebSocket handshake on `conn` (the accept key derived from the client's), writes
// `frames`, then waits forever.
kj::Promise<void> fakeWebSocketServer(kj::AsyncIoStream& conn, kj::StringPtr frames) {
  auto head = co_await readHead(conn);
  auto key =
      KJ_ASSERT_NONNULL(head.find("Sec-WebSocket-Key: "_kj)) + "Sec-WebSocket-Key: "_kj.size();
  auto keyEnd = KJ_ASSERT_NONNULL(head.slice(key).find("\r\n"_kj)) + key;
  auto accept = websocket_accept(
      ::rust::Slice<const uint8_t>(head.slice(key, keyEnd).asBytes().begin(), keyEnd - key));
  co_await conn.write(kj::str("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                              "Connection: Upgrade\r\nSec-WebSocket-Accept: ",
      kj::heapString(accept.data(), accept.size()), "\r\n\r\n", frames)
                          .asBytes());
  co_await kj::Promise<void>(kj::NEVER_DONE);
}

KJ_TEST("the client refuses a handshake with the wrong Sec-WebSocket-Accept") {
  Fixture f;
  auto [client, peer] = f.pipeClient();
  auto serving = fakeServer(*peer,
      "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
      "Connection: Upgrade\r\nSec-WebSocket-Accept: wrong\r\n\r\n")
                     .eagerlyEvaluate(nullptr);
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  // kj's default HttpClientErrorHandler answers a bad handshake with a 502, which the client
  // adapter reports as a regular response.
  auto response = client->openWebSocket("/ws", headers).wait(f.ws);
  KJ_EXPECT(response.statusCode == 502, response.statusCode);
  auto& body = *response.webSocketOrBody.get<kj::Own<kj::AsyncInputStream>>();
  KJ_EXPECT(body.readAllText().wait(f.ws).contains("incorrect Sec-WebSocket-Accept header"));
}

KJ_TEST("the client's WebSocket handshake carries no body framing headers") {
  Fixture f;
  auto [client, peer] = f.pipeClient();
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  // Framing the application set for a body the handshake does not have.
  headers.setPtr(kj::HttpHeaderId::CONTENT_LENGTH, "5");
  headers.setPtr(kj::HttpHeaderId::TRANSFER_ENCODING, "chunked");
  auto request = client->openWebSocket("/ws", headers).eagerlyEvaluate(nullptr);
  auto head = readHead(*peer).wait(f.ws);
  KJ_EXPECT(head.startsWith("GET /ws HTTP/1.1\r\n"), head);
  KJ_EXPECT(head.contains("\r\nUpgrade: websocket\r\n"), head);
  KJ_EXPECT(!head.contains("Content-Length"), head);
  KJ_EXPECT(!head.contains("Transfer-Encoding"), head);
}

KJ_TEST("HEAD and 204 responses carry no body, and the connection stays in sync") {
  Fixture f;
  auto conn = f.connect();
  conn->write("HEAD /hello HTTP/1.1\r\nHost: foo\r\n\r\n"
              "GET /no-content HTTP/1.1\r\nHost: foo\r\n\r\n"
              "GET /hello HTTP/1.1\r\nHost: foo\r\n\r\n"_kj.asBytes())
      .wait(f.ws);
  auto expected = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n"
                  "HTTP/1.1 204 No Content\r\n\r\n"
                  "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello"_kj;
  KJ_EXPECT(readBytes(f.ws, *conn, expected.size()) == expected);
}

KJ_TEST("CONNECT tunnels bytes both ways") {
  Fixture f;
  auto client = f.client();
  auto request = client->connect("tunnel.example:1", kj::HttpHeaders(*f.table), {});
  KJ_EXPECT(request.status.wait(f.ws).statusCode == 200);
  request.connection->write("ping"_kj.asBytes()).wait(f.ws);
  KJ_EXPECT(readBytes(f.ws, *request.connection, 4) == "ping");
}

KJ_TEST("a failing service is answered with a bare 500, and the connection closes") {
  Fixture f;
  auto conn = f.connect();
  conn->write("GET /throw HTTP/1.1\r\nHost: foo\r\n\r\n"_kj.asBytes()).wait(f.ws);
  // The exception's text never reaches the client.
  KJ_EXPECT(conn->readAllText().wait(f.ws) ==
      "HTTP/1.1 500 Internal Server Error\r\nConnection: close\r\nContent-Length: 21\r\n\r\n"
      "Internal Server Error");
}

KJ_TEST("drain lets a partially received request finish, then closes") {
  Fixture f;
  auto conn = f.connect();
  auto request = "GET /length HTTP/1.1\r\nHost: foo\r\n\r\n"_kj;
  auto ok = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n"_kj;
  conn->write(request.asBytes()).wait(f.ws);
  KJ_EXPECT(readBytes(f.ws, *conn, ok.size()) == ok);

  conn->write(request.asBytes().first(3)).wait(f.ws);
  f.timer.afterDelay(10 * kj::MILLISECONDS).wait(f.ws);
  f.server->drain();
  conn->write(request.asBytes().slice(3)).wait(f.ws);
  // The response says the connection closes, first of its headers, as kj writes it.
  KJ_EXPECT(readHead(*conn).wait(f.ws) ==
      "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
  KJ_EXPECT(isEof(f.ws, *conn));
}

// =======================================================================================
// Server details.

KJ_TEST("server: a request body of unknown length is streamed back with an unknown length") {
  Fixture f;
  auto conn = f.connect();
  conn->write("POST /stream HTTP/1.1\r\nHost: foo\r\nTransfer-Encoding: chunked\r\n\r\n"
              "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n"_kj.asBytes())
      .wait(f.ws);
  KJ_EXPECT(readHead(*conn).wait(f.ws) == "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n");
  KJ_EXPECT(readChunked(f.ws, *conn) == "hello world");
}

KJ_TEST("server: headers are written in kj's order and spelling, the framing first") {
  Fixture f;
  auto conn = f.connect();
  conn->write("GET /order HTTP/1.1\r\nHost: foo\r\n\r\n"
              "GET /order-chunked HTTP/1.1\r\nHost: foo\r\n\r\n"_kj.asBytes())
      .wait(f.ws);
  // The table's headers in the table's order and spelling, then the rest as added.
  auto rest = "Content-Type: text/plain\r\nX-Custom-Header: v\r\nX-Unindexed-B: 1\r\n"
              "x-unindexed-a: 2\r\n\r\n"_kj;
  auto sized = kj::str("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n", rest, "hello");
  KJ_EXPECT(readBytes(f.ws, *conn, sized.size()) == sized);
  KJ_EXPECT(readHead(*conn).wait(f.ws) ==
      kj::str("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n", rest));
  KJ_EXPECT(readChunked(f.ws, *conn) == "hello");
}

KJ_TEST("server: Content-Length and chunked request framing reach the service") {
  Fixture f;
  auto conn = f.connect();
  conn->write("POST /framing HTTP/1.1\r\nHost: foo\r\nContent-Length: 5\r\n\r\nhello"
              "POST /framing HTTP/1.1\r\nHost: foo\r\nTransfer-Encoding: chunked\r\n\r\n"
              "3\r\nabc\r\n0\r\n\r\n"_kj.asBytes())
      .wait(f.ws);
  auto first = "content-length=5 transfer-encoding=none size=5"_kj;
  auto second = "content-length=none transfer-encoding=chunked size=3"_kj;
  KJ_EXPECT(readHead(*conn).wait(f.ws) ==
      kj::str("HTTP/1.1 200 OK\r\nContent-Length: ", first.size(), "\r\n\r\n"));
  KJ_EXPECT(readBytes(f.ws, *conn, first.size()) == first);
  KJ_EXPECT(readHead(*conn).wait(f.ws) ==
      kj::str("HTTP/1.1 200 OK\r\nContent-Length: ", second.size(), "\r\n\r\n"));
  KJ_EXPECT(readBytes(f.ws, *conn, second.size()) == second);
}

KJ_TEST("server: multi-valued and non-UTF-8 headers pass through both directions") {
  Fixture f;
  auto conn = f.connect();
  conn->write("GET /headers HTTP/1.1\r\nHost: foo\r\nX-Multi: a\r\nX-Bytes: \xff\xfe\r\n"
              "X-Multi: b\r\n\r\n"_kj.asBytes())
      .wait(f.ws);
  auto head = readHead(*conn).wait(f.ws);
  KJ_EXPECT(head.startsWith("HTTP/1.1 200 OK\r\n"), head);
  KJ_EXPECT(head.contains(": a\r\n") && head.contains(": b\r\n"), head);
  KJ_EXPECT(head.contains(": \xff\xfe\r\n"), head);
}

KJ_TEST("server: request headers reach the service as kj adds them, and outlive the read") {
  Fixture f;
  auto conn = f.connect();
  conn->write("GET /headers-later HTTP/1.1\r\nHost: foo\r\nX-Custom-Header: a\r\n"
              "x-lower: 1\r\nSet-Cookie: c=1\r\nX-MiXeD: 2\r\nX-Empty:\r\n"
              "X-Custom-Header: b\r\nSet-Cookie: d=2\r\nx-mixed: 3\r\n\r\n"_kj.asBytes())
      .wait(f.ws);
  // The connection reads on while the service waits.
  conn->write("GET /hello HTTP/1.1\r\nHost: overwritten\r\nX-Custom-Header: overwritten\r\n"
              "\r\n"_kj.asBytes())
      .wait(f.ws);
  // Once the service is waiting, let the connection take in the bytes that have already arrived.
  f.service.headersLaterArrived.promise.wait(f.ws);
  f.ws.poll();
  f.service.headersLater.fulfiller->fulfill();
  // The table's headers first, a repeated one joined, except Set-Cookie, whose second value goes
  // with the rest, which keep the client's spelling and come in hyper's order: by name, each
  // name's values together.
  auto listing = "Host: foo\n"
                 "X-Custom-Header: a, b\n"
                 "Set-Cookie: c=1\n"
                 "x-lower: 1\n"
                 "Set-Cookie: d=2\n"
                 "X-MiXeD: 2\n"
                 "x-mixed: 3\n"
                 "X-Empty: \n"_kj;
  KJ_EXPECT(readHead(*conn).wait(f.ws) ==
      kj::str("HTTP/1.1 200 OK\r\nContent-Length: ", listing.size(), "\r\n\r\n"));
  KJ_EXPECT(readBytes(f.ws, *conn, listing.size()) == listing);
  KJ_EXPECT(readHead(*conn).wait(f.ws) == "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n");
  KJ_EXPECT(readBytes(f.ws, *conn, 5) == "hello");
}

KJ_TEST("server: response headers keep their spellings, repeats and empty values on the wire") {
  Fixture f;
  auto conn = f.connect();
  conn->write("GET /spellings HTTP/1.1\r\nHost: foo\r\n\r\n"_kj.asBytes()).wait(f.ws);
  // A name's values go out together; one spelled other than title case keeps its spelling, the
  // rest are title-cased.
  KJ_EXPECT(readHead(*conn).wait(f.ws) ==
      "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nSet-Cookie: a=1\r\nSet-Cookie: b=2\r\n"
      "x-lower: 1\r\nX-UPPER: 2\r\nX-Empty: \r\nX-Dup: 1\r\nx-dup: 2\r\n\r\n");
}

KJ_TEST("server: a request with very many headers is read and echoed in full") {
  Fixture f;
  auto conn = f.connect();
  constexpr kj::uint COUNT = 2000;
  kj::Vector<kj::String> lines;
  for (auto i: kj::zeroTo(COUNT)) {
    lines.add(kj::str("X-H-", i, ": ", i, "\r\n"));
  }
  auto block = kj::strArray(lines, "");
  conn->write(kj::str("GET /headers HTTP/1.1\r\nHost: foo\r\n", block, "\r\n").asBytes())
      .wait(f.ws);
  KJ_EXPECT(readHead(*conn).wait(f.ws) ==
      kj::str("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n", block, "\r\n"));
}

KJ_TEST("server: a large response is written only as fast as the client reads") {
  Fixture f;
  auto conn = f.connect();
  conn->write("GET /large HTTP/1.1\r\nHost: foo\r\n\r\n"_kj.asBytes()).wait(f.ws);
  KJ_EXPECT(readHead(*conn).wait(f.ws).startsWith("HTTP/1.1 200 OK\r\n"));
  size_t total = 0;
  auto buffer = kj::heapArray<kj::byte>(1 << 16);
  while (total < (8 << 20)) {
    total += conn->tryRead(buffer.begin(), 1, buffer.size()).wait(f.ws);
  }
  KJ_EXPECT(total == (8 << 20));
}

KJ_TEST("server: a large request body is read in full") {
  Fixture f;
  auto client = f.client();
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  auto request =
      client->request(kj::HttpMethod::POST, "/count", headers, static_cast<uint64_t>(8 << 20));
  auto chunk = kj::heapArray<kj::byte>(64 << 10);
  chunk.asPtr().fill('y');
  for (auto i: kj::range(0, 128)) {
    (void)i;
    request.body->write(chunk).wait(f.ws);
  }
  request.body = nullptr;
  auto response = request.response.wait(f.ws);
  KJ_EXPECT(response.body->readAllText().wait(f.ws) == kj::str(8 << 20));
}

KJ_TEST("server: many requests are in flight at once, on many connections") {
  Fixture f;
  auto client = f.client();
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  kj::Vector<kj::Promise<kj::HttpClient::Response>> responses;
  for (auto i: kj::range(0, 32)) {
    (void)i;
    responses.add(
        client->request(kj::HttpMethod::GET, "/gate", headers, static_cast<uint64_t>(0)).response);
  }
  auto all = kj::joinPromises(responses.releaseAsArray()).eagerlyEvaluate(nullptr);
  while (f.service.inFlight < 32) {
    f.timer.afterDelay(1 * kj::MILLISECONDS).wait(f.ws);
  }
  f.service.gateOpen.fulfiller->fulfill();
  for (auto& response: all.wait(f.ws)) KJ_EXPECT(response.statusCode == 200);
}

KJ_TEST("server: how a call that sends no response is answered") {
  {
    // Every exception type but DISCONNECTED gets the bare 500.
    Fixture f;
    auto conn = f.connect();
    conn->write("GET /unimplemented HTTP/1.1\r\nHost: foo\r\n\r\n"_kj.asBytes()).wait(f.ws);
    auto response = conn->readAllText().wait(f.ws);
    KJ_EXPECT(response.startsWith("HTTP/1.1 500 Internal Server Error\r\n"), response);
  }
  {
    Fixture f;
    auto conn = f.connect();
    conn->write("GET /disconnected HTTP/1.1\r\nHost: foo\r\n\r\n"_kj.asBytes()).wait(f.ws);
    KJ_EXPECT(conn->readAllText().wait(f.ws) == "");
  }
  {
    Fixture f;
    auto conn = f.connect();
    conn->write("GET /no-response HTTP/1.1\r\nHost: foo\r\n\r\n"_kj.asBytes()).wait(f.ws);
    KJ_EXPECT(conn->readAllText().wait(f.ws) ==
        "HTTP/1.1 500 Internal Server Error\r\nConnection: close\r\nContent-Length: 51\r\n"
        "Content-Type: text/plain\r\n\r\nERROR: The HttpService did not generate a response.");
  }
  {
    Fixture f;
    auto conn = f.connect();
    conn->write("GET /accept-plain HTTP/1.1\r\nHost: foo\r\n\r\n"_kj.asBytes()).wait(f.ws);
    auto response = conn->readAllText().wait(f.ws);
    KJ_EXPECT(response.startsWith("HTTP/1.1 500 Internal Server Error\r\n"), response);
  }
}

KJ_TEST("server: an exception mid-body cuts the response short") {
  Fixture f;
  auto conn = f.connect();
  conn->write("GET /fail-mid-body HTTP/1.1\r\nHost: foo\r\n\r\n"_kj.asBytes()).wait(f.ws);
  auto response = conn->readAllText().wait(f.ws);
  KJ_EXPECT(response == "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nhello", response);
}

KJ_TEST("server: a body aborted and dropped before its call fails is cut short") {
  Fixture f;
  auto conn = f.connect();
  conn->write("GET /abort-mid-body HTTP/1.1\r\nHost: foo\r\n\r\n"_kj.asBytes()).wait(f.ws);
  KJ_EXPECT(readHead(*conn).wait(f.ws) == "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n");
  KJ_EXPECT(readBytes(f.ws, *conn, 10) == "5\r\nhello\r\n");
  f.service.abortBody.fulfiller->fulfill();
  // hyper polls the body while the call has yet to fail. A body that took its drop for its end
  // would be framed as complete by now, and the connection kept open.
  f.timer.afterDelay(20 * kj::MILLISECONDS).wait(f.ws);
  f.service.failCall.fulfiller->fulfill();
  auto rest = conn->readAllText()
                  .exclusiveJoin(f.timer.afterDelay(5 * kj::SECONDS).then([]() {
    return kj::str("<the connection stayed open>");
  })).wait(f.ws);
  KJ_EXPECT(rest == "", rest);
}

KJ_TEST("server: a response to HEAD keeps the application's Content-Length") {
  Fixture f;
  auto conn = f.connect();
  conn->write("HEAD /head-length HTTP/1.1\r\nHost: foo\r\n\r\n"
              "GET /hello HTTP/1.1\r\nHost: foo\r\n\r\n"_kj.asBytes())
      .wait(f.ws);
  auto expected = "HTTP/1.1 200 OK\r\nContent-Length: 123\r\n\r\n"
                  "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello"_kj;
  KJ_EXPECT(readBytes(f.ws, *conn, expected.size()) == expected);
}

KJ_TEST("server: a write beyond the declared length fails, and nothing of it is sent") {
  Fixture f;
  auto conn = f.connect();
  conn->write("GET /overwrite HTTP/1.1\r\nHost: foo\r\n\r\n"_kj.asBytes()).wait(f.ws);
  auto expected = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello"_kj;
  KJ_EXPECT(readBytes(f.ws, *conn, expected.size()) == expected);
  KJ_EXPECT(KJ_ASSERT_NONNULL(f.service.overwriteError).contains("overwrote Content-Length"));
}

KJ_TEST("server: 304 carries no body, and the connection stays in sync") {
  Fixture f;
  auto conn = f.connect();
  conn->write("GET /not-modified HTTP/1.1\r\nHost: foo\r\n\r\n"
              "GET /hello HTTP/1.1\r\nHost: foo\r\n\r\n"_kj.asBytes())
      .wait(f.ws);
  auto expected = "HTTP/1.1 304 Not Modified\r\n\r\n"
                  "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello"_kj;
  KJ_EXPECT(readBytes(f.ws, *conn, expected.size()) == expected);
}

KJ_TEST("server: draining stops the listener") {
  Fixture f;
  f.server->drain();
  f.server->listening().wait(f.ws);
  // The port is closed: nothing accepts a new connection.
  KJ_EXPECT(kj::runCatchingExceptions([&]() { f.address()->connect().wait(f.ws); }) != kj::none);
}

KJ_TEST("server: a client that shuts down its side once its request is sent gets the response") {
  Fixture f;
  auto conn = f.connect();
  conn->write("GET /hello HTTP/1.1\r\nHost: foo\r\n\r\n"_kj.asBytes()).wait(f.ws);
  conn->shutdownWrite();
  auto response = conn->readAllText().wait(f.ws);
  KJ_EXPECT(response.startsWith("HTTP/1.1 200 OK\r\n") && response.endsWith("hello"), response);
}

KJ_TEST("server: drain with no activity closes idle connections promptly") {
  Fixture f;
  auto conn = f.connect();
  conn->write("GET /length HTTP/1.1\r\nHost: foo\r\n\r\n"_kj.asBytes()).wait(f.ws);
  KJ_EXPECT(readHead(*conn).wait(f.ws).startsWith("HTTP/1.1 200 OK\r\n"));
  f.server->drain();
  auto eof = conn->readAllText().then([](kj::String rest) { KJ_EXPECT(rest == ""); });
  eof.exclusiveJoin(f.timer.afterDelay(1 * kj::SECONDS).then([]() {
    KJ_FAIL_EXPECT("the idle connection was not closed within a second");
  })).wait(f.ws);
}

KJ_TEST("server: Sec-WebSocket-Extensions reaches the service verbatim") {
  Fixture f;
  auto conn = f.connect();
  conn->write("GET /ws-extensions HTTP/1.1\r\nHost: foo\r\nUpgrade: websocket\r\n"
              "Connection: Upgrade\r\nSec-WebSocket-Key: AAAAAAAAAAAAAAAAAAAAAA==\r\n"
              "Sec-WebSocket-Version: 13\r\n"
              "Sec-WebSocket-Extensions: permessage-deflate; client_max_window_bits, x-unknown\r\n"
              "\r\n"_kj.asBytes())
      .wait(f.ws);
  KJ_EXPECT(readHead(*conn).wait(f.ws).startsWith("HTTP/1.1 101 "));
  auto offer = "permessage-deflate; client_max_window_bits, x-unknown"_kj;
  KJ_EXPECT(readBytes(f.ws, *conn, 2 + offer.size()) ==
      kj::str(bytes({0x81, kj::byte(offer.size())}), offer));
}

KJ_TEST("server: an oversized message closes with 1009 and fails the service's receive") {
  Fixture f;
  auto conn = f.connect();
  KJ_EXPECT(upgrade(f, *conn, "/ws-small").startsWith("HTTP/1.1 101 "));
  auto frame = kj::heapArray<kj::byte>(6 + 32);
  frame.asPtr().fill('z');
  frame[0] = 0x82;
  frame[1] = 0x80 | 32;
  for (auto i: kj::range(2, 6)) frame[i] = 0;
  conn->write(frame).wait(f.ws);
  auto close = readBytes(f.ws, *conn, 4);
  KJ_EXPECT(close[0] == '\x88');
  KJ_EXPECT(close.slice(2) == bytes({0x03, 0xf1}));
  conn = nullptr;
  while (!f.service.receiveFailed) {
    f.timer.afterDelay(1 * kj::MILLISECONDS).wait(f.ws);
  }
}

KJ_TEST("server: an oversized continuation is refused from its header") {
  Fixture f;
  auto conn = f.connect();
  KJ_EXPECT(upgrade(f, *conn, "/ws-small").startsWith("HTTP/1.1 101 "));
  // An 8-byte first fragment, then a continuation header declaring 16 more (the limit is 16), and
  // none of its payload.
  conn->write(bytes({0x02, 0x88, 0, 0, 0, 0, 'z', 'z', 'z', 'z', 'z', 'z', 'z', 'z', 0x80, 0x90, 0,
                      0, 0, 0})
                  .asBytes())
      .wait(f.ws);
  auto close = readBytes(f.ws, *conn, 4);
  KJ_EXPECT(close[0] == '\x88');
  KJ_EXPECT(close.slice(2) == bytes({0x03, 0xf1}));
}

KJ_TEST("server: fragments reassemble, with a ping answered in between") {
  Fixture f;
  auto conn = f.connect();
  KJ_EXPECT(upgrade(f, *conn, "/ws").startsWith("HTTP/1.1 101 "));
  conn->write(bytes({0x01, 0x82, 0, 0, 0, 0, 'h', 'e', 0x89, 0x81, 0, 0, 0, 0, 'p', 0x80, 0x81, 0,
                      0, 0, 0, 'y'})
                  .asBytes())
      .wait(f.ws);
  KJ_EXPECT(readBytes(f.ws, *conn, 8) == bytes({0x8a, 0x01, 'p', 0x81, 0x03, 'h', 'e', 'y'}));
}

KJ_TEST("server: a bad WebSocket handshake gets kj's 400") {
  Fixture f;
  auto conn = f.connect();
  conn->write("GET /ws HTTP/1.1\r\nHost: foo\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
              "Sec-WebSocket-Version: 13\r\n\r\n"_kj.asBytes())
      .wait(f.ws);
  auto response = conn->readAllText().wait(f.ws);
  KJ_EXPECT(response.startsWith("HTTP/1.1 400 Bad Request\r\n"), response);
  KJ_EXPECT(response.endsWith("Missing Sec-WebSocket-Key"), response);
}

KJ_TEST("server: a handshake with an unsupported version or method is refused") {
  struct Case {
    kj::StringPtr head;
    kj::StringPtr status;
  };
  for (auto c:
      {Case{"GET /ws HTTP/1.1\r\nHost: foo\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            "Sec-WebSocket-Key: AAAAAAAAAAAAAAAAAAAAAA==\r\nSec-WebSocket-Version: 12\r\n\r\n",
         "HTTP/1.1 426 Upgrade Required\r\n"},
        Case{"POST /ws HTTP/1.1\r\nHost: foo\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
             "Sec-WebSocket-Key: AAAAAAAAAAAAAAAAAAAAAA==\r\nSec-WebSocket-Version: 13\r\n"
             "Content-Length: 0\r\n\r\n",
          "HTTP/1.1 400 Bad Request\r\n"}}) {
    Fixture f;
    auto conn = f.connect();
    conn->write(c.head.asBytes()).wait(f.ws);
    auto response = conn->readAllText().wait(f.ws);
    KJ_EXPECT(response.startsWith(c.status), response, c.status);
    KJ_EXPECT(response.contains("\r\nConnection: close\r\n"), response);
  }
}

KJ_TEST("server: CONNECT rejection carries its status and body") {
  Fixture f;
  auto client = f.client();
  auto request = client->connect("reject.example:1", kj::HttpHeaders(*f.table), {});
  auto status = request.status.wait(f.ws);
  KJ_EXPECT(status.statusCode == 403);
  KJ_EXPECT(status.statusText == "Forbidden");
  KJ_EXPECT(KJ_ASSERT_NONNULL(status.errorBody)->readAllText().wait(f.ws) == "nope");
}

KJ_TEST("server: a CONNECT that fails before answering is answered with a bare 500") {
  Fixture f;
  auto conn = f.connect();
  conn->write("CONNECT throw.example:1 HTTP/1.1\r\nHost: throw.example:1\r\n\r\n"_kj.asBytes())
      .wait(f.ws);
  auto response = conn->readAllText().wait(f.ws);
  KJ_EXPECT(
      response.startsWith("HTTP/1.1 500 Internal Server Error\r\nConnection: close\r\n"), response);
}

KJ_TEST("server: a CONNECT tunnel ends when the client shuts down its side") {
  Fixture f;
  auto client = f.client();
  auto request = client->connect("tunnel.example:1", kj::HttpHeaders(*f.table), {});
  KJ_EXPECT(request.status.wait(f.ws).statusCode == 200);
  request.connection->write("bye"_kj.asBytes()).wait(f.ws);
  request.connection->shutdownWrite();
  KJ_EXPECT(request.connection->readAllText().wait(f.ws) == "bye");
}

KJ_TEST("server: a CONNECT accepted with a Content-Length tunnels, without the header") {
  Fixture f;
  auto conn = f.connect();
  conn->write("CONNECT framed.example:1 HTTP/1.1\r\nHost: framed.example:1\r\n\r\nhi"_kj.asBytes())
      .wait(f.ws);
  conn->shutdownWrite();
  KJ_EXPECT(conn->readAllText().wait(f.ws) == "HTTP/1.1 200 OK\r\n\r\nhi");
}

KJ_TEST("server: a call keeps running after its response when the connection closes") {
  Fixture f;
  auto conn = f.connect();
  conn->write("GET /tail HTTP/1.1\r\nHost: foo\r\nConnection: close\r\n\r\n"_kj.asBytes())
      .wait(f.ws);
  KJ_EXPECT(conn->readAllText().wait(f.ws).startsWith("HTTP/1.1 200 OK\r\n"));
  conn = nullptr;
  f.timer.afterDelay(10 * kj::MILLISECONDS).wait(f.ws);
  KJ_EXPECT(!f.service.tailEnded.promise.poll(f.ws));
  f.service.tailRelease.fulfiller->fulfill();
  KJ_EXPECT(f.service.tailEnded.promise.wait(f.ws));
}

// whenWriteDisconnected() never resolves on Windows, under kj's own win32 streams as here, so a
// reset cancels no call and aborts no WebSocket there.
#if !_WIN32
// Closes `conn` with an RST (SO_LINGER=0).
void reset(kj::Own<kj::AsyncIoStream> conn) {
  struct linger lin = {.l_onoff = 1, .l_linger = 0};
  KJ_SYSCALL(
      setsockopt(KJ_ASSERT_NONNULL(conn->getFd()), SOL_SOCKET, SO_LINGER, &lin, sizeof(lin)));
}

KJ_TEST("server: a call is cancelled when its peer resets before the response") {
  Fixture f;
  auto conn = f.connect();
  conn->write("GET /hang HTTP/1.1\r\nHost: foo\r\n\r\n"_kj.asBytes()).wait(f.ws);
  f.timer.afterDelay(20 * kj::MILLISECONDS).wait(f.ws);
  KJ_EXPECT(!f.service.cancelled.promise.poll(f.ws));
  reset(kj::mv(conn));
  f.service.cancelled.promise.wait(f.ws);
}

KJ_TEST("server: a WebSocket is aborted when its peer resets, not when it shuts down its side") {
  Fixture f;
  auto conn = f.connect();
  KJ_EXPECT(upgrade(f, *conn, "/ws-aborted").startsWith("HTTP/1.1 101 "));
  conn->shutdownWrite();
  KJ_EXPECT(!f.service.aborted.promise.poll(f.ws));
  reset(kj::mv(conn));
  f.service.aborted.promise.wait(f.ws);
}

KJ_TEST("client: a WebSocket is aborted when its server resets, not when it shuts down its side") {
  Fixture f;
  auto listener = f.io.provider->getNetwork().parseAddress("127.0.0.1").wait(f.ws)->listen();
  auto service = kj::heap<RustClientService>(new_client(f.table.get(), listener->getPort(), true));
  auto client = kj::newHttpClient(*service);
  auto request = client->openWebSocket("/ws", kj::HttpHeaders(*f.table)).eagerlyEvaluate(nullptr);
  auto peer = listener->accept().wait(f.ws);
  // The server closes, so nothing reads the connection from here on.
  auto serving = fakeWebSocketServer(*peer, "\x88\x00"_kj).eagerlyEvaluate(nullptr);
  auto response = request.wait(f.ws);
  auto& ws = *response.webSocketOrBody.get<kj::Own<kj::WebSocket>>();
  KJ_EXPECT(ws.receive().wait(f.ws).is<kj::WebSocket::Close>());
  auto aborted = ws.whenAborted();
  peer->shutdownWrite();
  KJ_EXPECT(!aborted.poll(f.ws));
  serving = nullptr;
  reset(kj::mv(peer));
  aborted.wait(f.ws);
}
#endif

// =======================================================================================
// Client details.

KJ_TEST("client: concurrent requests each take a connection; later ones reuse them") {
  Fixture f;
  auto client = f.client();
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  auto first =
      client->request(kj::HttpMethod::GET, "/gate", headers, static_cast<uint64_t>(0)).response;
  auto second =
      client->request(kj::HttpMethod::GET, "/gate", headers, static_cast<uint64_t>(0)).response;
  while (f.service.inFlight < 2) {
    f.timer.afterDelay(1 * kj::MILLISECONDS).wait(f.ws);
  }
  KJ_EXPECT(f.server->accepted() == 2, f.server->accepted());
  f.service.gateOpen.fulfiller->fulfill();
  first.wait(f.ws).body->readAllText().wait(f.ws);
  second.wait(f.ws).body->readAllText().wait(f.ws);
  auto third =
      client->request(kj::HttpMethod::GET, "/hello", headers, static_cast<uint64_t>(0)).response;
  KJ_EXPECT(third.wait(f.ws).body->readAllText().wait(f.ws) == "hello");
  KJ_EXPECT(f.server->accepted() == 2, f.server->accepted());
}

KJ_TEST("client: HEAD sees the length, and no body") {
  Fixture f;
  auto client = f.client();
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  auto response = client->request(kj::HttpMethod::HEAD, "/hello", headers, static_cast<uint64_t>(0))
                      .response.wait(f.ws);
  KJ_EXPECT(response.statusCode == 200);
  KJ_EXPECT(KJ_ASSERT_NONNULL(response.headers->get(kj::HttpHeaderId::CONTENT_LENGTH)) == "5");
  KJ_EXPECT(response.body->readAllText().wait(f.ws) == "");
  // The connection is still usable.
  auto again = client->request(kj::HttpMethod::GET, "/hello", headers, static_cast<uint64_t>(0))
                   .response.wait(f.ws);
  KJ_EXPECT(again.body->readAllText().wait(f.ws) == "hello");
  KJ_EXPECT(f.server->accepted() == 1, f.server->accepted());
}

KJ_TEST("client: request framing follows the declared body size") {
  Fixture f;
  auto client = f.client();
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  auto send = [&](kj::HttpMethod method, kj::Maybe<uint64_t> size, kj::StringPtr body) {
    auto request = client->request(method, "/framing", headers, size);
    if (body.size() > 0) request.body->write(body.asBytes()).wait(f.ws);
    request.body = nullptr;
    return request.response.wait(f.ws).body->readAllText().wait(f.ws);
  };
  KJ_EXPECT(send(kj::HttpMethod::POST, static_cast<uint64_t>(5), "hello") ==
      "content-length=5 transfer-encoding=none size=5");
  KJ_EXPECT(send(kj::HttpMethod::POST, kj::none, "hello") ==
      "content-length=none transfer-encoding=chunked size=5");
  // A GET of unknown length is sent with no body framing at all.
  KJ_EXPECT(send(kj::HttpMethod::GET, kj::none, "") ==
      "content-length=none transfer-encoding=none size=0");
}

KJ_TEST("client: headers are written in kj's order and spelling, the framing first") {
  Fixture f;
  kj::HttpHeaders headers(*f.table);
  headers.addPtrPtr("x-unindexed", "1");
  headers.setPtr(f.xCustom, "v");
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  // Connection-level headers are the client's to write, not the application's.
  headers.setPtr(kj::HttpHeaderId::CONNECTION, "close");
  auto rest = "Host: foo\r\nX-Custom-Header: v\r\nx-unindexed: 1\r\n\r\n"_kj;
  {
    auto [client, peer] = f.pipeClient();
    auto request = client->request(kj::HttpMethod::POST, "/p", headers, static_cast<uint64_t>(5));
    KJ_EXPECT(
        readHead(*peer).wait(f.ws) == kj::str("POST /p HTTP/1.1\r\nContent-Length: 5\r\n", rest));
  }
  {
    auto [client, peer] = f.pipeClient();
    auto request = client->request(kj::HttpMethod::POST, "/p", headers, kj::none);
    KJ_EXPECT(readHead(*peer).wait(f.ws) ==
        kj::str("POST /p HTTP/1.1\r\nTransfer-Encoding: chunked\r\n", rest));
  }
}

KJ_TEST("client: a proxy is sent the whole URL") {
  Fixture f;
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  for (auto url: {"http://example.com/path?q=1"_kj, "https://example.com:8443/"_kj}) {
    auto [client, peer] = f.pipeClient(true);
    auto request = client->request(kj::HttpMethod::GET, url, headers, static_cast<uint64_t>(0));
    KJ_EXPECT(readHead(*peer).wait(f.ws) == kj::str("GET ", url, " HTTP/1.1\r\nHost: foo\r\n\r\n"));
  }
  {
    // A path is not something to ask a proxy for.
    auto [client, peer] = f.pipeClient(true);
    auto request = client->request(kj::HttpMethod::GET, "/path", headers, static_cast<uint64_t>(0));
    KJ_EXPECT_THROW_MESSAGE("absolute URLs", request.response.wait(f.ws));
  }
}

KJ_TEST("client: multi-valued and non-UTF-8 headers pass through both directions") {
  Fixture f;
  auto [client, peer] = f.pipeClient();
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  headers.addPtrPtr("X-Multi", "a");
  headers.addPtrPtr("X-Bytes", "\xff\xfe");
  headers.addPtrPtr("X-Multi", "b");
  auto response =
      client->request(kj::HttpMethod::GET, "/", headers, static_cast<uint64_t>(0)).response;
  auto head = readHead(*peer).wait(f.ws);
  KJ_EXPECT(head.contains("X-Multi: a\r\n"), head);
  KJ_EXPECT(head.contains("X-Multi: b\r\n"), head);
  KJ_EXPECT(head.contains("X-Bytes: \xff\xfe\r\n"), head);
  peer->write("HTTP/1.1 200 OK\r\nX-Multi: a\r\nX-Bytes: \xff\xfe\r\nX-Multi: b\r\n"
              "Content-Length: 0\r\n\r\n"_kj.asBytes())
      .wait(f.ws);
  auto result = response.wait(f.ws);
  kj::Vector<kj::String> seen;
  result.headers->forEach([&](kj::StringPtr name, kj::StringPtr value) {
    if (name != "Content-Length") seen.add(kj::str(name, ": ", value));
  });
  auto joined = kj::strArray(seen, "|");
  KJ_EXPECT(joined.contains(": a") && joined.contains(": b"), joined);
  KJ_EXPECT(joined.contains(": \xff\xfe"), joined);
}

KJ_TEST("client: header spellings, repeats and empty values on the wire, both directions") {
  Fixture f;
  auto [client, peer] = f.pipeClient();
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  headers.addPtrPtr("x-lower", "1");
  headers.addPtrPtr("X-Empty", "");
  headers.addPtrPtr("X-Dup", "1");
  headers.addPtrPtr("x-dup", "2");
  auto response =
      client->request(kj::HttpMethod::GET, "/", headers, static_cast<uint64_t>(0)).response;
  // hyper's client writes an empty value without the space.
  KJ_EXPECT(readHead(*peer).wait(f.ws) ==
      "GET / HTTP/1.1\r\nHost: foo\r\nx-lower: 1\r\nX-Empty:\r\nX-Dup: 1\r\nx-dup: 2\r\n\r\n");
  peer->write("HTTP/1.1 200 OK\r\nset-cookie: a=1\r\nX-Reply:\r\nSet-Cookie: b=2\r\n"
              "Content-Length: 0\r\n\r\n"_kj.asBytes())
      .wait(f.ws);
  auto result = response.wait(f.ws);
  KJ_EXPECT(result.headers->get(f.setCookie).orDefault(nullptr) == "a=1");
  kj::Vector<kj::String> seen;
  result.headers->forEach(
      [&](kj::StringPtr name, kj::StringPtr value) { seen.add(kj::str(name, ": ", value)); });
  auto joined = kj::strArray(seen, "|");
  KJ_EXPECT(joined == "Content-Length: 0|Set-Cookie: a=1|Set-Cookie: b=2|X-Reply: ", joined);
}

KJ_TEST("client: a write beyond the declared length fails") {
  Fixture f;
  auto client = f.client();
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  auto request = client->request(kj::HttpMethod::POST, "/count", headers, static_cast<uint64_t>(5));
  // The client refuses the excess and fails the request; the write, made through kj's client
  // adapter's pipe, fails with the pipe's own description.
  KJ_EXPECT(kj::runCatchingExceptions(
                [&]() { request.body->write("0123456789"_kj.asBytes()).wait(f.ws); }) != kj::none);
}

KJ_TEST("client: large bodies both directions, and a 404 passes through") {
  Fixture f;
  auto client = f.client();
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  auto large = client->request(kj::HttpMethod::GET, "/large", headers, static_cast<uint64_t>(0))
                   .response.wait(f.ws);
  KJ_EXPECT(large.body->readAllBytes().wait(f.ws).size() == (8 << 20));
  auto missing =
      client->request(kj::HttpMethod::GET, "/not-found", headers, static_cast<uint64_t>(0))
          .response.wait(f.ws);
  KJ_EXPECT(missing.statusCode == 404);
  KJ_EXPECT(missing.statusText == "Not Found");
  KJ_EXPECT(missing.body->readAllText().wait(f.ws) == "missing");
}

KJ_TEST("client: a connection is reused once a response body has been read") {
  Fixture f;
  auto client = f.client();
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  for (auto i: kj::range(0, 5)) {
    (void)i;
    auto response =
        client->request(kj::HttpMethod::GET, "/hello", headers, static_cast<uint64_t>(0))
            .response.wait(f.ws);
    KJ_EXPECT(response.body->readAllText().wait(f.ws) == "hello");
  }
  KJ_EXPECT(f.server->accepted() == 1, f.server->accepted());
}

KJ_TEST("client: a refused connection fails with DISCONNECTED") {
  Fixture f;
  auto port =
      f.io.provider->getNetwork().parseAddress("127.0.0.1", 0).wait(f.ws)->listen()->getPort();
  auto service = kj::heap<RustClientService>(new_client(f.table.get(), port, true));
  auto client = kj::newHttpClient(*service);
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  auto result = client->request(kj::HttpMethod::GET, "/", headers, static_cast<uint64_t>(0))
                    .response
                    .then([](auto&&) -> kj::Maybe<kj::Exception> { return kj::none; },
                        [](kj::Exception&& e) -> kj::Maybe<kj::Exception> {
    return kj::mv(e);
  }).wait(f.ws);
  auto& e = KJ_ASSERT_NONNULL(result);
  KJ_EXPECT(e.getType() == kj::Exception::Type::DISCONNECTED, e);
}

KJ_TEST("client: dropping an in-flight request drops its connection") {
  Fixture f;
  auto [client, peer] = f.pipeClient();
  // A server that reads the request and never answers.
  auto serving = readHead(*peer).eagerlyEvaluate(nullptr);
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  {
    auto response =
        client->request(kj::HttpMethod::GET, "/hang", headers, static_cast<uint64_t>(0)).response;
    serving.wait(f.ws);
  }
  // The request is gone, and with it the connection: its peer reads EOF.
  KJ_EXPECT(isEof(f.ws, *peer));
}

KJ_TEST("client: a server's abort fails the WebSocket's receive") {
  Fixture f;
  auto client = f.client();
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  auto response = client->openWebSocket("/ws-abort", headers).wait(f.ws);
  KJ_ASSERT(response.statusCode == 101);
  auto& ws = *response.webSocketOrBody.get<kj::Own<kj::WebSocket>>();
  ws.send("abort now"_kj).wait(f.ws);
  KJ_EXPECT_THROW(DISCONNECTED, ws.receive().wait(f.ws));
}

KJ_TEST("client: fragments from a server reassemble, and its ping is answered") {
  Fixture f;
  auto [client, peer] = f.pipeClient();
  auto serving =
      fakeWebSocketServer(*peer, "\x01\x02he\x89\x01p\x80\x01y").eagerlyEvaluate(nullptr);
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  auto response = client->openWebSocket("/ws", headers).wait(f.ws);
  KJ_ASSERT(response.statusCode == 101);
  auto& ws = *response.webSocketOrBody.get<kj::Own<kj::WebSocket>>();
  KJ_EXPECT(ws.receive().wait(f.ws).get<kj::String>() == "hey");
  auto pong = readBytes(f.ws, *peer, 7);
  KJ_EXPECT(pong[0] == '\x8a');
  KJ_EXPECT(pong[1] == '\x81');
  KJ_EXPECT((pong[6] ^ pong[2]) == 'p');
}

KJ_TEST("client: a non-101 answer to an upgrade is a regular response with its body") {
  Fixture f;
  auto [client, peer] = f.pipeClient();
  auto serving = fakeServer(*peer, "HTTP/1.1 404 Not Found\r\nContent-Length: 4\r\n\r\nnope")
                     .eagerlyEvaluate(nullptr);
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  auto response = client->openWebSocket("/ws", headers).wait(f.ws);
  KJ_EXPECT(response.statusCode == 404);
  KJ_EXPECT(response.statusText == "Not Found");
  auto& body = *response.webSocketOrBody.get<kj::Own<kj::AsyncInputStream>>();
  KJ_EXPECT(body.readAllText().wait(f.ws) == "nope");
}

KJ_TEST("client: a response cut short fails the body read") {
  Fixture f;
  auto [client, peer] = f.pipeClient();
  auto closeServer = kj::newPromiseAndFulfiller<void>();
  auto serving = fakeServer(
      *peer, "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nhello", kj::mv(closeServer.promise))
                     .eagerlyEvaluate(nullptr);
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  auto response = client->request(kj::HttpMethod::GET, "/", headers, static_cast<uint64_t>(0))
                      .response.wait(f.ws);
  KJ_EXPECT(response.statusCode == 200);
  closeServer.fulfiller->fulfill();
  serving.wait(f.ws);
  peer = nullptr;
  KJ_EXPECT_THROW(DISCONNECTED, response.body->readAllText().wait(f.ws));
}

// =======================================================================================
// Methods kj doesn't know by name (kj::HttpMethod::Known::OTHER).

KJ_TEST("server: a method kj doesn't know by name reaches the service") {
  Fixture f;
  auto conn = f.connect();
  conn->write("BLOCK /method HTTP/1.1\r\nHost: foo\r\nContent-Length: 5\r\n\r\nhello"_kjb)
      .wait(f.ws);
  // Framed as any other request: the body by its Content-Length, and a response with a body.
  KJ_EXPECT(readHead(*conn).wait(f.ws) == "HTTP/1.1 200 OK\r\nContent-Length: 17\r\n\r\n");
  KJ_EXPECT(readBytes(f.ws, *conn, 17) == "BLOCK other hello");
}

KJ_TEST("server: a method name kj refuses gets kj's 501") {
  // Longer than any name kj takes.
  auto method = kj::str(kj::repeat('X', kj::HttpMethod::MAX_NAME_SIZE + 1));
  Fixture f;
  auto conn = f.connect();
  conn->write(kj::str(method, " /method HTTP/1.1\r\nHost: foo\r\n\r\n").asBytes()).wait(f.ws);
  auto response = conn->readAllText().wait(f.ws);
  KJ_EXPECT(response.startsWith("HTTP/1.1 501 Not Implemented\r\n"), response);
  KJ_EXPECT(response.endsWith("ERROR: Unrecognized request method."), response);
  KJ_EXPECT(f.service.requestCount == 0);
}

KJ_TEST("server: a WebSocket handshake with a method kj doesn't know by name gets a 400") {
  Fixture f;
  auto conn = f.connect();
  conn->write("BLOCK /ws HTTP/1.1\r\nHost: foo\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
              "Sec-WebSocket-Key: AAAAAAAAAAAAAAAAAAAAAA==\r\nSec-WebSocket-Version: 13\r\n"
              "Content-Length: 0\r\n\r\n"_kjb)
      .wait(f.ws);
  auto response = conn->readAllText().wait(f.ws);
  KJ_EXPECT(response.startsWith("HTTP/1.1 400 Bad Request\r\n"), response);
  KJ_EXPECT(response.endsWith("WebSocket must be initiated with a GET request."), response);
}

KJ_TEST("client: a method kj doesn't know by name is sent by its name") {
  Fixture f;
  auto [client, peer] = f.pipeClient();
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  auto request = client->request(KJ_ASSERT_NONNULL(kj::HttpMethod::tryParse("BLOCK"_kj)), "/p",
      headers, static_cast<uint64_t>(5));
  KJ_EXPECT(
      readHead(*peer).wait(f.ws) == "BLOCK /p HTTP/1.1\r\nContent-Length: 5\r\nHost: foo\r\n\r\n");
}

KJ_TEST("client and server carry a method kj doesn't know by name to the service") {
  Fixture f;
  auto client = f.client();
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  auto request = client->request(KJ_ASSERT_NONNULL(kj::HttpMethod::tryParse("BLOCK"_kj)), "/method",
      headers, static_cast<uint64_t>(5));
  request.body->write("hello"_kjb).wait(f.ws);
  request.body = nullptr;
  auto response = request.response.wait(f.ws);
  KJ_EXPECT(response.statusCode == 200);
  KJ_EXPECT(response.body->readAllText().wait(f.ws) == "BLOCK other hello");
}

// =======================================================================================
// TLS

class FixedEntropy final: public kj::EntropySource {
 public:
  void generate(kj::ArrayPtr<kj::byte> buffer) override {
    buffer.fill(4);
  }
};

KJ_TEST("TLS: HTTP keep-alive, a WebSocket and a CONNECT tunnel ride inside TLS") {
  Fixture f;
  FixedEntropy entropy;
  kj::HttpHeaders headers(*f.table);
  headers.setPtr(kj::HttpHeaderId::HOST, "example.com");

  // kj's single-stream client over a TLS connection kj-hyper serves: the server's TLS is
  // kj-hyper's; the client's end is handshaken by the pipe and handed over as a kj stream.
  auto newTlsClient = [&]() {
    auto pipe = f.server->serve_tls_pipe();
    pipe->handshake().wait(f.ws);
    auto stream = pipe->take_stream();
    auto client = kj::newHttpClient(*f.table, *stream, {.entropySource = entropy});
    return client.attach(kj::mv(stream));
  };

  {
    auto client = newTlsClient();
    for (const auto& path: {"/hello"_kj, "/no-content"_kj}) {
      auto response = client->request(kj::HttpMethod::GET, path, headers, static_cast<uint64_t>(0))
                          .response.wait(f.ws);
      KJ_EXPECT(response.body->readAllText().wait(f.ws) == (path == "/hello" ? "hello" : ""));
    }
  }
  {
    auto client = newTlsClient();
    auto response = client->openWebSocket("/ws", headers).wait(f.ws);
    KJ_ASSERT(response.statusCode == 101);
    auto& socket = *response.webSocketOrBody.get<kj::Own<kj::WebSocket>>();
    socket.send("over tls"_kj).wait(f.ws);
    KJ_EXPECT(socket.receive().wait(f.ws).get<kj::String>() == "over tls");
  }
  {
    auto client = newTlsClient();
    auto request = client->connect("tunnel.example:1", headers, {});
    KJ_EXPECT(request.status.wait(f.ws).statusCode == 200);
    request.connection->write("ping"_kjb).wait(f.ws);
    kj::byte buffer[4]{};
    request.connection->read(buffer, sizeof(buffer)).wait(f.ws);
    KJ_EXPECT(kj::arrayPtr(buffer) == "ping"_kjb);
  }
}

KJ_TEST("pump_tunnel lets an already-queued write settle when read resets") {
  auto io = kj::setupAsyncIo();
  auto pipe = kj::newTwoWayPipe();

  struct ResettingTunnel final: public kj::AsyncIoStream {
    kj::PromiseFulfillerPair<size_t> read = kj::newPromiseAndFulfiller<size_t>();

    kj::Promise<size_t> tryRead(void*, size_t, size_t) override {
      return kj::mv(read.promise);
    }
    kj::Promise<void> write(kj::ArrayPtr<const kj::byte>) override {
      // Queue write completion behind the read failure armed depth-first below, reproducing the
      // race where a peer RST arrives before BlockedPumpTo::write runs canceler.release().
      auto done = kj::evalLater([]() {}).eagerlyEvaluate(nullptr);
      read.fulfiller->reject(KJ_EXCEPTION(DISCONNECTED, "Connection reset by peer (os error 104)"));
      return done;
    }
    kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>>) override {
      KJ_UNIMPLEMENTED("unused");
    }
    kj::Promise<void> whenWriteDisconnected() override {
      return kj::NEVER_DONE;
    }
    void shutdownWrite() override {}
  };

  auto tunnel = workerd::rust::kj_hyper::pump_tunnel(*pipe.ends[0], kj::heap<ResettingTunnel>())
                    .eagerlyEvaluate(nullptr);
  kj::byte buf[1]{};
  auto readPromise = pipe.ends[1]->tryRead(buf, 1, sizeof(buf)).eagerlyEvaluate(nullptr);
  auto writePromise = pipe.ends[1]->write("x"_kjb).eagerlyEvaluate(nullptr);

  // The completed write must settle instead of failing with "operation canceled".
  writePromise.wait(io.waitScope);

  auto readErr = kj::runCatchingExceptions([&]() { readPromise.wait(io.waitScope); });
  KJ_EXPECT(KJ_ASSERT_NONNULL(readErr).getDescription().contains("Connection reset by peer"));

  auto tunnelErr = kj::runCatchingExceptions([&]() { tunnel.wait(io.waitScope); });
  KJ_EXPECT(KJ_ASSERT_NONNULL(tunnelErr).getDescription().contains("Connection reset by peer"));
}

}  // namespace
}  // namespace kj_hyper_test
