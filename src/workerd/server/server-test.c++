// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Prefer server-test.rs (`server-test-rust`) for new server tests: these cases move there one group
// at a time.

#include <workerd/jsg/jsg-test.h>
#include <workerd/jsg/setup.h>
#include <workerd/server/factory/single-tenant-policy.h>
#include <workerd/server/factory/worker-factory.h>
#include <workerd/server/server/bridge.rs.h>
#include <workerd/server/workerd.capnp.h>
#include <workerd/util/autogate.h>
#include <workerd/util/capnp-mock.h>
#include <workerd/util/thread-scopes.h>

#include <kj-rs-io/async-io.h>

#include <capnp/compat/http-over-capnp.h>
#include <capnp/rpc-twoparty.h>
#include <capnp/serialize.h>
#include <kj/async-queue.h>
#include <kj/compat/brotli.h>
#include <kj/compat/gzip.h>
#include <kj/encoding.h>
#include <kj/test.h>
#include <kj/timer.h>

#include <cstdlib>
#include <filesystem>
#include <regex>

#if __linux__
#include <unistd.h>
#endif

using namespace kj_rs;

namespace workerd::server {
namespace {

// TODO(cleanup): Move these macro definitions to KJ?:

#ifndef KJ_FAIL_EXPECT_AT
#define KJ_FAIL_EXPECT_AT(location, ...) KJ_LOG_AT(ERROR, location, ##__VA_ARGS__);
#endif

#ifndef KJ_EXPECT_AT
#define KJ_EXPECT_AT(cond, location, ...)                                                          \
  if (auto _kjCondition = ::kj::_::MAGIC_ASSERT << cond) {                                         \
  } else {                                                                                         \
    KJ_FAIL_EXPECT_AT(location, "failed: expected " #cond, _kjCondition, ##__VA_ARGS__)            \
  }
#endif

jsg::V8System v8System({"--expose-gc"_kj});

// This can only be created once per process, so we have to put it at the top level.

const bool verboseLog = ([]() {
  // TODO(beta): Improve uncaught exception reporting so that we don't have to do this.
  kj::_::Debug::setLogLevel(kj::LogSeverity::INFO);
  return true;
})();

kj::Own<config::Config::Reader> parseConfig(kj::StringPtr text, kj::SourceLocation loc) {
  capnp::MallocMessageBuilder builder;
  auto root = builder.initRoot<config::Config>();
  KJ_IF_SOME(exception, kj::runCatchingExceptions([&]() { TEXT_CODEC.decode(text, root); })) {
    KJ_FAIL_REQUIRE_AT(loc, exception);
  }

  util::Autogate::initAutogate(root.asReader().getAutogates());

  return capnp::clone(root.asReader());
}

// Accept an indented block of text and remove the indentation. From each line of text, this will
// remove a number of spaces up to the indentation of the first line.
//
// This is intended to allow multi-line raw text to be specified conveniently using C++11
// `R"(blah)"` literal syntax, without the need to mess up indentation relative to the
// surrounding code.
kj::String operator""_blockquote(const char* str, size_t n) {
  kj::StringPtr text(str, n);

  // Ignore a leading newline so that `R"(` can be placed on the line before the initial indent.
  if (text.startsWith("\n")) {
    text = text.slice(1);
  }

  // Count indent size.
  size_t indent = 0;
  while (text.startsWith(" ")) {
    text = text.slice(1);
    ++indent;
  }

  // Process lines.
  kj::Vector<char> result;
  while (text != nullptr) {
    // Add data from this line.
    auto nl = text.findFirst('\n').orDefault(text.size() - 1) + 1;
    result.addAll(text.first(nl));
    text = text.slice(nl);

    // Skip indent of next line, up to the expected indent size.
    size_t seenIndent = 0;
    while (seenIndent < indent && text.startsWith(" ")) {
      text = text.slice(1);
      ++seenIndent;
    }
  }

  result.add('\0');
  return kj::String(result.releaseAsArray());
}

class TestStream {
 public:
  TestStream(kj::WaitScope& ws, kj::Own<kj::AsyncIoStream> stream)
      : ws(ws),
        stream(kj::mv(stream)) {}

  void send(kj::StringPtr data, kj::SourceLocation loc = {}) {
    stream->write(data.asBytes()).wait(ws);
  }
  void recv(kj::StringPtr expected, kj::SourceLocation loc = {}) {
    auto actual = readAllAvailable();
    if (actual == nullptr) {
      KJ_FAIL_EXPECT_AT(loc, "message never received");
    } else {
      KJ_EXPECT_AT(actual == expected, loc);
    }
  }

  // Like recv(), but for data that is still in flight: waits for exactly as many bytes as
  // `expected` has (ignoring `\r`s) before comparing, instead of only taking what has already
  // arrived.
  void recvWaiting(kj::StringPtr expected, kj::SourceLocation loc = {}) {
    kj::Vector<char> buffer(expected.size() + 1);
    KJ_IF_SOME(p, premature) {
      buffer.add(p);
      premature = kj::none;
    }
    while (buffer.size() < expected.size()) {
      char c;
      if (stream->tryRead(&c, 1, 1).wait(ws) == 0) {
        break;
      }
      if (c != '\r') {
        buffer.add(c);
      }
    }
    buffer.add('\0');
    auto actual = kj::String(buffer.releaseAsArray());
    KJ_EXPECT_AT(actual == expected, loc);
  }
  void recvRegex(kj::StringPtr matcher, kj::SourceLocation loc = {}) {
    auto actual = readAllAvailable();
    if (actual == nullptr) {
      KJ_FAIL_EXPECT_AT(loc, "message never received");
    } else {
      std::regex target(matcher.cStr());
      KJ_EXPECT(std::regex_match(actual.cStr(), target), actual, matcher, loc);
    }
  }

  void recvWebSocket(kj::StringPtr expected, kj::SourceLocation loc = {}) {
    auto actual = readWebSocketMessage();
    KJ_EXPECT_AT(actual == expected, loc);
  }

  void recvWebSocketClose(int expectedCode) {
    auto actual = readWebSocketMessage();
    KJ_EXPECT(actual.size() >= 2);
    int gotCode = (static_cast<uint8_t>(actual[0]) << 8) + static_cast<uint8_t>(actual[1]);
    KJ_EXPECT(gotCode == expectedCode);
  }

  void sendHttpGet(kj::StringPtr path, kj::SourceLocation loc = {}) {
    send(kj::str("GET ", path,
             " HTTP/1.1\n"
             "Host: foo\n"
             "\n"),
        loc);
  }

  void recvHttp200(kj::StringPtr expectedResponse, kj::SourceLocation loc = {}) {
    recv(kj::str("HTTP/1.1 200 OK\n"
                 "Content-Length: ",
             expectedResponse.size(),
             "\n"
             "Content-Type: text/plain;charset=UTF-8\n"
             "\n",
             expectedResponse),
        loc);
  }

  void httpGet200(kj::StringPtr path, kj::StringPtr expectedResponse, kj::SourceLocation loc = {}) {
    sendHttpGet(path, loc);
    recvHttp200(expectedResponse, loc);
  }

  // Return true if the stream is at EOF.
  bool isEof() {
    if (premature != kj::none) {
      // We still have unread data so we're definitely not at EOF.
      return false;
    }

    char c;
    auto promise = stream->tryRead(&c, 1, 1);
    if (!promise.poll(ws)) {
      // Read didn't complete immediately. We have no data available, but we're not at EOF.
      return false;
    }

    size_t n = promise.wait(ws);
    if (n == 0) {
      return true;
    } else {
      // Oops, the stream had data available and we accidentally read a byte of it. Store that off
      // to the side.
      KJ_ASSERT(n == 1);
      premature = c;
      return false;
    }
  }

  void upgradeToWebSocket(kj::StringPtr path = "/"_kj, kj::SourceLocation loc = {}) {
    send(kj::str("GET ", path,
             " HTTP/1.1\n"
             "Host: foo\n"
             "Upgrade: websocket\n"
             "Sec-WebSocket-Key: AAAAAAAAAAAAAAAAAAAAAA==\n"
             "Sec-WebSocket-Version: 13\n"
             "\n"),
        loc);

    recv(R"(
      HTTP/1.1 101 Switching Protocols
      Connection: Upgrade
      Upgrade: websocket
      Sec-WebSocket-Accept: ICX+Yqv66kxgM0FcWaLWlFLwTAI=

    )"_blockquote,
        loc);
  }

  kj::AsyncIoStream& getStream() {
    return *stream;
  }

 private:
  kj::WaitScope& ws;
  kj::Own<kj::AsyncIoStream> stream;

  // isEof() may prematurely read a character. Keep it off to the side for the next actual read.
  kj::Maybe<char> premature;

  kj::String readAllAvailable() {
    kj::Vector<char> buffer(256);
    KJ_IF_SOME(p, premature) {
      buffer.add(p);
    }

    // Continuously try to read until there's nothing to read (or we've gone way past the size
    // expected).
    for (;;) {
      size_t pos = buffer.size();
      buffer.resize(kj::max(buffer.size() + 256, buffer.capacity()));

      auto promise = stream->tryRead(buffer.begin() + pos, 1, buffer.size() - pos);
      if (!promise.poll(ws)) {
        // A tryRead() of 1 byte didn't resolve, there must be no data to read.
        buffer.resize(pos);
        break;
      }
      size_t n = promise.wait(ws);
      if (n == 0) {
        buffer.resize(pos);
        break;
      }

      // Strip out `\r`s for convenience. We do this in-place...
      for (size_t i: kj::range(pos, pos + n)) {
        if (buffer[i] != '\r') {
          buffer[pos++] = buffer[i];
        }
      }
      buffer.resize(pos);
    };

    buffer.add('\0');
    return kj::String(buffer.releaseAsArray());
  }

  kj::String readWebSocketMessage(size_t maxMessageSize = 1 << 24) {
    // Reads a single, non-fragmented WebSocket message. Returns just the payload.
    kj::Vector<uint8_t> header(256);
    kj::Vector<uint8_t> mask(4);

    KJ_IF_SOME(p, premature) {
      header.add(p);
      premature = kj::Maybe<char>();
    }

    tryRead(header, 2 - header.size(), "reading first two bytes of header");
    bool masked = header[1] & 0x80;
    size_t sevenBitPayloadLength = header[1] & 0x7f;
    size_t realPayloadLength = sevenBitPayloadLength;

    if (sevenBitPayloadLength == 126) {
      tryRead(header, 2, "reading 16-bit payload length");
      realPayloadLength = (static_cast<size_t>(header[2]) << 8) + static_cast<size_t>(header[3]);
    } else if (sevenBitPayloadLength == 127) {
      tryRead(header, 8, "reading 64-bit payload length");
      realPayloadLength = (static_cast<size_t>(header[2]) << 56) +
          (static_cast<size_t>(header[3]) << 48) + (static_cast<size_t>(header[4]) << 40) +
          (static_cast<size_t>(header[5]) << 32) + (static_cast<size_t>(header[6]) << 24) +
          (static_cast<size_t>(header[7]) << 16) + (static_cast<size_t>(header[8]) << 8) +
          (static_cast<size_t>(header[9]));

      KJ_REQUIRE(realPayloadLength <= maxMessageSize,
          kj::str("Payload size too big (", realPayloadLength, " > ", maxMessageSize, ")"));
    }

    if (masked) {
      tryRead(mask, 4, "reading mask key");
      // Currently we assume the mask is always 0, so its application is a no-op, hence we don't
      // bother.
    }
    kj::Vector<char> payload(realPayloadLength + 1);

    tryRead(payload, realPayloadLength, "reading payload");
    payload.add('\0');
    return kj::String(payload.releaseAsArray());
  }

  template <typename T>
  void tryRead(kj::Vector<T>& buffer, size_t bytesToRead, kj::StringPtr what) {
    static_assert(sizeof(T) == 1, "not byte-sized");

    size_t pos = buffer.size();
    size_t bytesRead = 0;
    buffer.resize(buffer.size() + bytesToRead);
    while (bytesRead < bytesToRead) {
      auto promise = stream->tryRead(buffer.begin() + pos, 1, buffer.size() - pos);
      KJ_REQUIRE(promise.poll(ws), kj::str("No data available while ", what));
      // A tryRead() of 1 byte didn't resolve, there must be no data to read.

      size_t n = promise.wait(ws);
      KJ_REQUIRE(n > 0, kj::str("Not enough data while ", what));
      bytesRead += n;
    }
  }
};

// A fresh directory under the test's temp space, removed with the object: a TestServer's
// filesystem, or a directory several TestServers share.
struct TempDir {
  TempDir()
      : path(kj::str(getenv("TEST_TMPDIR") == nullptr
                ? kj::str(std::filesystem::temp_directory_path().string().c_str())
                : kj::str(getenv("TEST_TMPDIR")),
            "/server-test-",
            (kj::systemPreciseMonotonicClock().now() - kj::origin<kj::TimePoint>()) /
                kj::NANOSECONDS)),
        dir(disk().getRoot().openSubdir(disk().getCurrentPath().evalNative(path),
            kj::WriteMode::CREATE | kj::WriteMode::CREATE_PARENT)) {}
  ~TempDir() {
    // Closed first: Windows refuses to remove a directory while a handle to it is open.
    dir = nullptr;
    std::filesystem::remove_all(path.cStr());
  }
  KJ_DISALLOW_COPY_AND_MOVE(TempDir);

  const kj::Directory* operator->() const {
    return dir.get();
  }

  // A link at `link` to the directory `target`. kj's Windows disk filesystem creates no symlinks,
  // and std::filesystem does on every platform.
  void symlink(kj::PathPtr link, kj::StringPtr target, kj::WriteMode mode) const {
    auto linkPath = std::filesystem::path(path.cStr()) / link.toString().cStr();
    if (kj::has(mode, kj::WriteMode::CREATE_PARENT)) {
      std::filesystem::create_directories(linkPath.parent_path());
    }
    std::filesystem::create_directory_symlink(target.cStr(), linkPath);
  }

  // The disk, as it was before any test changed the working directory.
  static kj::Filesystem& disk() {
    static auto fs = kj::newDiskFilesystem();
    return *fs;
  }

  kj::String path;
  kj::Own<const kj::Directory> dir;
};

TempDir newSharedDirectory() {
  return {};
}

// The server as the tests drive it, over the Rust server (server/in_process.rs): the worker
// factory is built here, on what the test supplies, and handed to it.
class Server: public kj::PtrTarget {
 public:
  Server(kj::Filesystem& fs,
      kj::Timer& timer,
      const kj::MonotonicClock& monotonicClock,
      kj::Network& network,
      kj::EntropySource& entropySource,
      Worker::LoggingOptions loggingOptions,
      kj::Function<void(kj::String)> reportConfigError,
      kj::Function<void(kj::String)> reportConfigWarning)
      : fs(fs),
        timer(timer),
        monotonicClock(monotonicClock),
        network(network),
        entropySource(entropySource),
        reportConfigError(kj::mv(reportConfigError)),
        reportConfigWarning(kj::mv(reportConfigWarning)) {
    options->loggingOptions = kj::mv(loggingOptions);
  }

  void allowExperimental() {
    options->experimental = true;
  }
  void disableTailWorkers() {
    options->tailWorkers = false;
  }
  void setTestCompatibilityDateOverride(kj::String date) {
    options->testCompatibilityDateOverride = kj::mv(date);
  }
  void forceNewModuleRegistry() {
    options->forceNewModuleRegistry = true;
  }
  void enableDebugPort(kj::String addr) {
    debugPort = kj::str("loopback:", addr);
  }
  // Marks `service` in the config as defined by cluster deployment `deployment`, as
  // `workerd serve` composes deployments into the config.
  void addDeploymentService(kj::StringPtr deployment, kj::StringPtr service) {
    deploymentServices.add(kj::str(deployment), kj::str(service));
  }
  // Marks absent `service` as defined by skipped deployment `deployment`.
  void addSkippedDeploymentService(kj::StringPtr deployment, kj::StringPtr service) {
    skippedDeploymentServices.add(kj::str(deployment), kj::str(service));
  }

  kj::Promise<void> run(jsg::V8System& v8System,
      config::Config::Reader config,
      kj::Promise<void> drainWhen = kj::NEVER_DONE) {
    auto& server = start(v8System, config);
    // `get()` returns the server started above: `start()` isn't called again while `drain` is
    // pending, and TestServer drops `drain` before `close()`.
    auto drain = drainWhen
                     .then([weakThis = addWeakToThis()]() {
      KJ_REQUIRE_NONNULL(weakThis.tryGet(), "test server destroyed before drain").get().drain();
    }).eagerlyEvaluate(nullptr);
    return server.run(debugPort.asPtr().as<RustUncheckedUtf8>())
        .attach(kj::mv(drain), reports(server));
  }

  // Sends the server the drain signal, as SIGTERM does.
  void drain() {
    get().drain();
  }

  kj::Promise<bool> test(jsg::V8System& v8System,
      config::Config::Reader config,
      kj::StringPtr servicePattern,
      kj::StringPtr entrypointPattern) {
    auto& server = start(v8System, config);
    return server
        .test(servicePattern.as<RustUncheckedUtf8>(), entrypointPattern.as<RustUncheckedUtf8>())
        .attach(reports(server));
  }

  // `workerd bench`, whose report's groups go to `report`.
  kj::Promise<bool> bench(jsg::V8System& v8System,
      config::Config::Reader config,
      bench::BenchParams::Reader params,
      bench::BenchReport::Builder report,
      kj::StringPtr servicePattern,
      kj::StringPtr entrypointPattern) {
    auto& server = start(v8System, config);
    capnp::MallocMessageBuilder paramsMessage;
    paramsMessage.setRoot(params);
    auto paramsWords = capnp::messageToFlatArray(paramsMessage);
    auto outcome = co_await server
                       .bench(servicePattern.as<RustUncheckedUtf8>(),
                           entrypointPattern.as<RustUncheckedUtf8>(),
                           kj::arrayPtr(reinterpret_cast<const uint64_t*>(paramsWords.begin()),
                               paramsWords.size())
                               .as<Rust>())
                       .attach(reports(server));
    // A report can be larger than capnp's default traversal limit.
    capnp::FlatArrayMessageReader reportMessage(asWords(outcome.report.as<Kj>()),
        capnp::ReaderOptions{.traversalLimitInWords = kj::maxValue});
    report.setGroups(reportMessage.getRoot<bench::BenchReport>().getGroups());
    co_return outcome.passed;
  }

  // The two ends of a connection to `addr`: the server's listener or the test take what the
  // other makes.
  kj::Own<kj::AsyncIoStream> connect(kj::StringPtr addr) {
    return get().connect(addr.as<RustUncheckedUtf8>());
  }
  kj::Promise<kj::Own<kj::AsyncIoStream>> accept(kj::StringPtr addr) {
    return get().accept(addr.as<RustUncheckedUtf8>());
  }

  // Takes the server apart. A service that still holds the factory afterwards is logged as an
  // error, which fails the test.
  kj::Promise<void> close() {
    KJ_IF_SOME(s, server) {
      auto closing = close_in_process_server(kj::mv(s));
      server = kj::none;
      return closing;
    }
    return kj::READY_NOW;
  }

 private:
  kj::Filesystem& fs;
  kj::Timer& timer;
  const kj::MonotonicClock& monotonicClock;
  kj::Network& network;
  kj::EntropySource& entropySource;
  kj::Own<WorkerFactory::Options> options = kj::heap<WorkerFactory::Options>();
  kj::String debugPort;
  kj::Function<void(kj::String)> reportConfigError;
  kj::Function<void(kj::String)> reportConfigWarning;
  kj::Vector<std::pair<kj::String, kj::String>> deploymentServices;
  kj::Vector<std::pair<kj::String, kj::String>> skippedDeploymentServices;
  kj::Maybe<::rust::Box<InProcessServer>> server;

  InProcessServer& get() {
    return *KJ_REQUIRE_NONNULL(server, "the server was not started");
  }

  InProcessServer& start(jsg::V8System& v8System, config::Config::Reader config) {
    capnp::MallocMessageBuilder message;
    message.setRoot(config);
    auto words = capnp::messageToFlatArray(message);
    auto factory = kj::heap<WorkerFactory>(v8System, timer, monotonicClock, network, entropySource,
        fs, kj::mv(options),
        encoded_config_new(
            kj::arrayPtr(reinterpret_cast<const uint64_t*>(words.begin()), words.size())
                .as<RustCopy>()));
    auto& started = *server.emplace(new_in_process_server(kj::mv(factory)));
    started.mock_internet();
    for (auto& [deployment, service]: deploymentServices) {
      started.add_deployment_service(
          deployment.asPtr().as<RustUncheckedUtf8>(), service.asPtr().as<RustUncheckedUtf8>());
    }
    for (auto& [deployment, service]: skippedDeploymentServices) {
      started.add_skipped_deployment_service(
          deployment.asPtr().as<RustUncheckedUtf8>(), service.asPtr().as<RustUncheckedUtf8>());
    }
    return started;
  }

  // Hands the config errors and warnings to the test as the server reports them.
  kj::Promise<void> reports(InProcessServer& server) {
    for (;;) {
      auto report = co_await server.next_report();
      (report.error ? reportConfigError : reportConfigWarning)(kj::str(report.message));
    }
  }
};

class TestServer final: private kj::EntropySource {
 public:
  struct SentDatagram {
    kj::Array<kj::byte> content;
    kj::String destination;
  };

  TestServer(kj::StringPtr configText,
      Worker::ConsoleMode consoleMode = Worker::ConsoleMode::INSPECTOR_ONLY,
      kj::SourceLocation loc = {})
      : config(rewriteAddresses(*parseConfig(configText, loc))),
        pwd(kj::Path({"current", "dir"})),
        cwd(root->openSubdir(pwd, kj::WriteMode::CREATE | kj::WriteMode::CREATE_PARENT)),
        timer(kj::origin<kj::TimePoint>()),
        server(TempDir::disk(),
            timer,
            timer,
            mockNetwork,
            *this,
            Worker::LoggingOptions(consoleMode),
            [this](kj::String error) {
              if (expectedErrors.startsWith(error) && expectedErrors[error.size()] == '\n') {
                expectedErrors = expectedErrors.slice(error.size() + 1);
              } else {
                KJ_FAIL_EXPECT(error, expectedErrors);
              }
            },
            [this](kj::String warning) {
              if (expectedWarnings.startsWith(warning) &&
                  expectedWarnings[warning.size()] == '\n') {
                expectedWarnings = expectedWarnings.slice(warning.size() + 1);
              } else {
                KJ_FAIL_EXPECT(warning, expectedWarnings);
              }
            }),
        mockNetwork(*this) {
    // The server's disk services resolve their paths against the process's working directory.
    std::filesystem::current_path(kj::str(root.path, "/current/dir").cStr());
  }

  ~TestServer() noexcept(false) {
    if (!unwindDetector.isUnwinding()) {
      // Make sure any errors are reported.
      KJ_IF_SOME(t, runTask) {
        t.poll(ws);
      }
    }
    runTask = kj::none;
    unwindDetector.catchExceptionsIfUnwinding([&]() { server.close().wait(ws); });
    std::filesystem::current_path(std::filesystem::path(root.path.cStr()).parent_path());
  }

  // Declare the warnings the config is expected to produce, one per line. Unlike errors, warnings
  // don't stop the server, so call this before `start()` or `expectErrors()`, which check that
  // every declared warning was actually reported.
  void expectWarnings(kj::StringPtr expected) {
    expectedWarnings = kj::mv(expected);
  }

  // Tracing needs distinct span IDs even when the entropy is deterministic.
  void useUniqueEntropy() {
    nextEntropy = 1;
  }

  // Start the server. Call before connect().
  void start(kj::Promise<void> drainWhen = kj::NEVER_DONE) {
    KJ_REQUIRE(runTask == kj::none);
    auto task =
        server.run(v8System, *config, kj::mv(drainWhen)).eagerlyEvaluate([](kj::Exception&& e) {
      KJ_FAIL_EXPECT(e);
    });
    KJ_EXPECT(!task.poll(ws));
    KJ_EXPECT(expectedWarnings == nullptr, "some expected warnings weren't seen");
    runTask = kj::mv(task);
  }

  // Call instead of `start()` when deployment errors are expected to leave the server serving.
  // The parameter is the expected list of error messages, one per line.
  void startWithErrors(kj::StringPtr expected) {
    expectedErrors = expected;
    start();
    KJ_EXPECT(expectedErrors == nullptr, "some expected errors weren't seen");
  }

  // Call instead of `start()` when the config is expected to produce errors. The parameter is
  // the expected list of errors messages, one per line.
  void expectErrors(kj::StringPtr expected) {
    expectedErrors = expected;
    server.run(v8System, *config).poll(ws);
    KJ_EXPECT(expectedErrors == nullptr, "some expected errors weren't seen");
    KJ_EXPECT(expectedWarnings == nullptr, "some expected warnings weren't seen");
  }

  // Connect to the server on the given address. The string just has to match what is in the
  // config; the actual connection is in-memory with no network involved.
  TestStream connect(kj::StringPtr addr) {
    return TestStream(ws, server.connect(addr));
  }

  // Sets the modification time of a file under `root`: the disk service reports the file's own,
  // which is the real time it was written at.
  void setModified(kj::StringPtr path, kj::Date date) {
    using namespace std::chrono;
    // The file clock's epoch is unspecified, but whole seconds from the Unix epoch.
    auto epoch = round<seconds>(
        file_clock::now().time_since_epoch() - system_clock::now().time_since_epoch());
    auto sinceUnixEpoch = nanoseconds((date - kj::UNIX_EPOCH) / kj::NANOSECONDS);
    // Summed in the file clock's own unit: in nanoseconds, Windows' 1601 epoch overflows.
    std::filesystem::last_write_time(kj::str(root.path, '/', path).cStr(),
        file_clock::time_point(duration_cast<file_clock::duration>(sinceUnixEpoch) +
            duration_cast<file_clock::duration>(epoch)));
  }

  void sendUdp(kj::StringPtr addr, kj::StringPtr peer, kj::ArrayPtr<const kj::byte> content);

  SentDatagram receiveUdp(kj::StringPtr addr);

  // A TCP listener on a free loopback port, for a peer the server reaches through the kernel
  // rather than a `loopback:` name.
  kj::Own<kj::ConnectionReceiver> listenTcp() {
    return kernelNetwork.parseAddress("127.0.0.1").wait(ws)->listen();
  }

  // Try to connect to the address and return whether or not this connection attempt hangs,
  // i.e. a listener exists but connections are not being accepted. A connection is queued until
  // the listener takes it, so "hangs" is: a request on it gets no answer.
  bool connectHangs(kj::StringPtr addr) {
    auto conn = connect(addr);
    conn.sendHttpGet("/");
    char c;
    return !conn.getStream().tryRead(&c, 1, 1).poll(ws);
  }

  // Expect an incoming connection on the given address and from a network with the given
  // allowed / denied peer list. (The lists document what the config leads the test to expect:
  // the test stands in for every host, so the server's peer filter is not consulted.)
  TestStream receiveSubrequest(kj::StringPtr addr,
      kj::ArrayPtr<const kj::StringPtr> allowedPeers = nullptr,
      kj::ArrayPtr<const kj::StringPtr> deniedPeers = nullptr,
      kj::SourceLocation loc = {}) {
    auto promise = server.accept(addr);
    KJ_ASSERT_AT(promise.poll(ws), loc, "never received expected subrequest", addr);

    return TestStream(ws, promise.wait(ws));
  }

  TestStream receiveInternetSubrequest(kj::StringPtr addr, kj::SourceLocation loc = {}) {
    return receiveSubrequest(addr, {"public"_kj}, {}, loc);
  }

  // Advance the timer through `seconds` seconds of virtual time.
  void wait(size_t seconds) {
    auto delayPromise = timer.afterDelay(seconds * kj::SECONDS).eagerlyEvaluate(nullptr);
    while (!delayPromise.poll(ws)) {
      // Only virtual time advances here: the loop has run every event that was ready, so jump
      // to the next timer event. I/O through the kernel that is still in flight is not waited
      // for.
      timer.advanceTo(KJ_ASSERT_NONNULL(timer.nextEvent()));
    }
    delayPromise.wait(ws);
  }

  kj::WaitScope& getWaitScope() {
    return ws;
  }

  // The loop the Rust server's tokio I/O runs on. Its timer is not the server's: that is `timer`.
  kj_rs_tokio::TokioAsyncIoContext io = kj_rs_tokio::setupTokioAsyncIo();
  kj::WaitScope& ws = io.getWaitScope();

 private:
  // The network the test reaches the server through the kernel on: the UDP sockets it speaks
  // from, and the TCP listeners of peers the server dials by address (listenTcp()).
  kj_rs_io::TokioAsyncIoProvider kernelProvider{io.getTimer()};
  kj::Network& kernelNetwork = kernelProvider.getNetwork();
  // The port of each UDP socket of the config, by its address there.
  kj::HashMap<kj::String, uint> udpPorts;
  struct UdpPeer {
    kj::String name;
    kj::Own<kj::DatagramPort> port;
    kj::Own<kj::DatagramReceiver> receiver;
  };
  kj::Vector<UdpPeer> udpPeers;

 public:
  kj::Own<config::Config::Reader> config;
  // The test's filesystem: a real directory, since the server's disk services read the disk.
  TempDir root;
  kj::Path pwd;
  kj::Own<const kj::Directory> cwd;
  kj::TimerImpl timer;
  Server server;

  kj::Maybe<kj::Promise<void>> runTask;
  kj::StringPtr expectedErrors;
  kj::StringPtr expectedWarnings;

 private:
  kj::UnwindDetector unwindDetector;

  // The config with its addresses as the in-process server takes them: the names the test uses
  // are loopback names, and a UDP socket gets a loopback port that was free a moment ago.
  kj::Own<config::Config::Reader> rewriteAddresses(config::Config::Reader original) {
    capnp::MallocMessageBuilder builder;
    builder.setRoot(original);
    auto conf = builder.getRoot<config::Config>();
    for (auto sock: conf.getSockets()) {
      if (sock.isUdp()) {
        auto port = bindUdp()->getPort();
        udpPorts.insert(kj::str(sock.getAddress()), port);
        sock.setAddress(kj::str("127.0.0.1:", port));
      } else {
        sock.setAddress(kj::str("loopback:", sock.getAddress()));
      }
    }
    for (auto service: conf.getServices()) {
      if (service.isExternal()) {
        auto external = service.getExternal();
        external.setAddress(kj::str("loopback:", external.getAddress()));
      } else if (service.isWorker()) {
        auto engine = service.getWorker().getContainerEngine();
        if (engine.isLocalDocker()) {
          auto docker = engine.getLocalDocker();
          docker.setSocketPath(kj::str("loopback:", docker.getSocketPath()));
        }
      }
    }
    return capnp::clone(conf.asReader());
  }

  kj::Own<kj::DatagramPort> bindUdp() {
    return kernelNetwork.parseAddress("127.0.0.1").wait(ws)->bindDatagramPort();
  }

  // ---------------------------------------------------------------------------
  // implements Network
  //
  // The network the factory's own clients dial through (the debug port): every address
  // is a name the server or the test listens on.

  class MockAddress final: public kj::NetworkAddress {
   public:
    MockAddress(TestServer& test, kj::String address): test(test), address(kj::mv(address)) {}

    kj::Promise<kj::Own<kj::AsyncIoStream>> connect() override {
      return test.server.connect(address);
    }
    kj::Own<kj::ConnectionReceiver> listen() override {
      KJ_UNIMPLEMENTED("unused");
    }
    kj::Own<kj::NetworkAddress> clone() override {
      return kj::heap<MockAddress>(test, kj::str(address));
    }
    kj::String toString() override {
      return kj::str(address);
    }

   private:
    TestServer& test;
    kj::String address;
  };

  class MockNetwork final: public kj::Network {
   public:
    explicit MockNetwork(TestServer& test): test(test) {}

    kj::Promise<kj::Own<kj::NetworkAddress>> parseAddress(
        kj::StringPtr addr, uint portHint = 0) override {
      return kj::Own<kj::NetworkAddress>(kj::heap<MockAddress>(test, kj::str(addr)));
    }
    kj::Own<kj::NetworkAddress> getSockaddr(const void* sockaddr, uint len) override {
      KJ_UNIMPLEMENTED("unused");
    }
    kj::Own<kj::Network> restrictPeers(
        kj::ArrayPtr<const kj::StringPtr> allow, kj::ArrayPtr<const kj::StringPtr> deny) override {
      return kj::heap<MockNetwork>(test);
    }

   private:
    TestServer& test;
  };

  MockNetwork mockNetwork;

  // ---------------------------------------------------------------------------
  // implements EntropySource

  kj::Maybe<uint64_t> nextEntropy;

  void generate(kj::ArrayPtr<kj::byte> buffer) override {
    KJ_IF_SOME(sequence, nextEntropy) {
      uint64_t value = sequence++;
      for (auto& byte: buffer) {
        byte = value & 0xff;
        value >>= 8;
      }
      return;
    }
    kj::byte random = 4;  // chosen by fair die roll by Randall Munroe in 2007.
                          // guaranteed to be random.
    buffer.fill(random);
  }
};

void TestServer::sendUdp(
    kj::StringPtr addr, kj::StringPtr peer, kj::ArrayPtr<const kj::byte> content) {
  size_t i = 0;
  while (i < udpPeers.size() && udpPeers[i].name != peer) ++i;
  if (i == udpPeers.size()) {
    auto port = bindUdp();
    auto receiver = port->makeReceiver();
    udpPeers.add(UdpPeer{kj::str(peer), kj::mv(port), kj::mv(receiver)});
  }
  std::swap(udpPeers[i], udpPeers.back());
  auto destination =
      kernelNetwork.parseAddress("127.0.0.1", KJ_REQUIRE_NONNULL(udpPorts.find(addr), addr))
          .wait(ws);
  udpPeers.back().port->send(content, *destination).wait(ws);
}

// The next datagram the server sent to the peer the test last spoke as (the last of `udpPeers`).
// The kernel delivers a loopback datagram some time after it is sent, so this is the one place
// the harness waits in real time: a second at most, which only a failing test waits out.
TestServer::SentDatagram TestServer::receiveUdp(kj::StringPtr addr) {
  KJ_REQUIRE(!udpPeers.empty(), "No UDP datagram available");
  auto& peer = udpPeers.back();
  auto promise = peer.receiver->receive();
  auto deadline = kj::systemPreciseMonotonicClock().now() + 1 * kj::SECONDS;
  while (!promise.poll(ws)) {
    KJ_REQUIRE(kj::systemPreciseMonotonicClock().now() <= deadline, "No UDP datagram available");
  }
  promise.wait(ws);
  return SentDatagram{kj::heapArray(peer.receiver->getContent().value), kj::str(peer.name)};
}

// =======================================================================================
// Test Workers

kj::String singleWorker(kj::StringPtr def) {
  return kj::str(R"((
    services = [
      ( name = "hello",
        worker = )"_kj,
      def, R"(
      )
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);
}

KJ_TEST("Server: TCP listener survives connect() handler exceptions") {
  TestServer test(R"((
    services = [(
      name = "worker",
      worker = (
        compatibilityDate = "2024-01-01",
        modules = [(
          name = "worker.js",
          esModule =
            `export default {
            `  async connect(socket) {
            `    const writer = socket.writable.getWriter();
            `    await writer.write(new TextEncoder().encode("before-throw"));
            `    throw new Error("connect handler threw");
            `  }
            `}
        )]
      )
    )],
    sockets = [(
      name = "tcp",
      address = "tcp-address",
      tcp = (),
      service = "worker"
    )]
  ))"_kj);

  test.start();

  // The second connection is only served if the server survived the first exception.
  for (auto i = 0; i < 2; i++) {
    KJ_EXPECT_LOG(INFO, "Error: connect handler threw");
    KJ_EXPECT_LOG(ERROR, "TCP connect() handler threw");
    auto conn = test.connect("tcp-address");
    conn.recv("before-throw");
    KJ_EXPECT(conn.isEof());
  }
}

KJ_TEST("Server: UDP listener survives connect() handler exceptions") {
  TestServer test(R"((
    services = [(
      name = "worker",
      worker = (
        compatibilityDate = "2024-01-01",
        compatibilityFlags = ["udp_ingress"],
        modules = [(
          name = "worker.js",
          esModule =
            `export default {
            `  async connect(socket) {
            `    const { value } = await socket.readable.getReader().read();
            `    await socket.writable.getWriter().write(value);
            `    throw new Error("connect handler threw");
            `  }
            `}
        )]
      )
    )],
    sockets = [(
      name = "udp",
      address = "udp-address",
      udp = (),
      service = "worker"
    )]
  ))"_kj);

  test.start();

  // The second flow is only served if the server survived the first exception.
  for (auto i = 0; i < 2; i++) {
    KJ_EXPECT_LOG(INFO, "Error: connect handler threw");
    test.sendUdp("udp-address", "peer:1234", "hello"_kjb);
    auto response = test.receiveUdp("udp-address");
    KJ_EXPECT(response.content.asPtr() == "hello"_kjb);
    KJ_EXPECT(response.destination == "peer:1234");
    test.getWaitScope().poll();
  }
}

// How a test worker gets its streams implementation: the default, which the TS_WEB_STREAMS
// autogate decides, or the TypeScript streams, through the typescript_implemented_streams flag,
// without or with spec_compliant_streams.
enum class StreamsSelection { DEFAULT, TYPESCRIPT_FLAG, TYPESCRIPT_SPEC_COMPLIANT };

void testClientDisconnectCancelsResponseBody(StreamsSelection streams) {
  kj::StringPtr compatibilityFlags = "[]"_kj;
  if (streams == StreamsSelection::TYPESCRIPT_FLAG) {
    compatibilityFlags = R"(["typescript_implemented_streams"])"_kj;
  } else if (streams == StreamsSelection::TYPESCRIPT_SPEC_COMPLIANT) {
    compatibilityFlags = R"(["typescript_implemented_streams", "spec_compliant_streams"])"_kj;
  }
  TestServer test(singleWorker(kj::str(R"((
    compatibilityDate = "2024-10-01",
    compatibilityFlags = )"_kj,
      compatibilityFlags, R"(,
    modules = [
      ( name = "worker",
        esModule =
          `let state = "none";
          `export default {
          `  fetch(req) {
          `    if (new URL(req.url).pathname == "/state") {
          `      return new Response(state);
          `    }
          `    state = "streaming";
          `    return new Response(new ReadableStream({
          `      start(c) { c.enqueue(new TextEncoder().encode("first")); },
          `      // Keep the source waiting on I/O so the request is not considered hung.
          `      pull(c) { return new Promise(resolve => setTimeout(resolve, 1000000)); },
          `      cancel(reason) { state = "canceled:" + reason; },
          `    }));
          `  }
          `}
      )
    ]
  ))"_kj)));

  test.server.allowExperimental();
  test.start();

  {
    auto conn = test.connect("test-addr");
    conn.sendHttpGet("/stream");
    conn.recv(R"(
      HTTP/1.1 200 OK
      Transfer-Encoding: chunked

      5
      first
    )"_blockquote);
    // Dropping the connection here disconnects the client while the body is still open.
  }

  // The C++ streams, and the TypeScript streams without spec_compliant_streams, cancel the source
  // of a dropped pump with undefined; the TypeScript streams with the flag, with the AbortError
  // they give a destination that went away. workerd's streams suite records the divergence
  // (src/tests/streams/readable/AGENTS.md, divergence 38).
  auto conn = test.connect("test-addr");
  conn.httpGet200("/state",
      streams == StreamsSelection::TYPESCRIPT_SPEC_COMPLIANT
          ? "canceled:AbortError: The stream's destination was disconnected."_kj
          : "canceled:undefined"_kj);
}

KJ_TEST("Server: client disconnect cancels a JavaScript ReadableStream response body") {
  testClientDisconnectCancelsResponseBody(StreamsSelection::DEFAULT);
}

KJ_TEST("Server: client disconnect cancels a TypeScript-implemented ReadableStream response body") {
  testClientDisconnectCancelsResponseBody(StreamsSelection::TYPESCRIPT_FLAG);
}

KJ_TEST("Server: client disconnect cancels a spec-compliant TypeScript ReadableStream body") {
  testClientDisconnectCancelsResponseBody(StreamsSelection::TYPESCRIPT_SPEC_COMPLIANT);
}

KJ_TEST("Server: serve Service Worker using the new module registry") {
  TestServer test(singleWorker(R"((
    compatibilityDate = "2022-08-17",
    compatibilityFlags = ["new_module_registry"],
    serviceWorkerScript =
        `addEventListener("fetch", event => {
        `  event.respondWith(new Response("NMR: " + event.request.url));
        `})
  ))"_kj));

  test.server.allowExperimental();
  test.start();

  auto conn = test.connect("test-addr");
  conn.httpGet200("/service-worker", "NMR: http://foo/service-worker");
}

KJ_TEST("Server: module registry enabled by date starts without experimental mode") {
  TestServer test(singleWorker(R"((
    modules = [
      ( name = "worker",
        esModule =
          `import message from "./message.js";
          `export default {
          `  fetch() { return new Response(message + ":" + import.meta.main); }
          `}
      ),
      ( name = "message.js", esModule = "export default 'date-default';" )
    ]
  ))"_kj));

  test.server.setTestCompatibilityDateOverride(kj::str("2026-11-17"));
  test.start();

  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "date-default:true");
}

KJ_TEST("Server: a factory can force the new module registry over the worker's flags") {
  auto config = [](kj::StringPtr flags) {
    return singleWorker(kj::str(R"((
    compatibilityDate = "2022-08-17",
    compatibilityFlags = [)",
        flags, R"(],
    modules = [
      ( name = "worker",
        esModule =
          `export default {
          `  fetch() { return new Response("main:" + import.meta.main); }
          `}
      )
    ]
  ))"));
  };

  // The original registry has no `import.meta.main`.
  {
    TestServer test(config(""));
    test.start();
    auto conn = test.connect("test-addr");
    conn.httpGet200("/", "main:undefined");
  }
  // Forced, the new registry is used by default and over the flag that disables it.
  for (const auto& flags: {""_kj, "\"legacy_module_registry\""_kj}) {
    TestServer test(config(flags));
    test.server.forceNewModuleRegistry();
    test.start();
    auto conn = test.connect("test-addr");
    conn.httpGet200("/", "main:true");
  }
}

// Note: Python workers ignore the new_module_registry flag entirely — they
// always use the original module registry. That decision is centralized in
// isNewModuleRegistryEnabled() (io/features.h) and unit-tested in
// compatibility-date-test.c++; it cannot be exercised end-to-end here because
// starting a python_workers-flagged worker requires the Pyodide bundle, which
// server-test cannot fetch.

KJ_TEST("Server: wrapped bindings work under the new module registry") {
  // Wrapped bindings resolve their module through jsg::Lock::resolveInternalModule, which
  // dispatches on which module registry the isolate is using. Both registries store their
  // own type in the same MODULE_REGISTRY context slot, and the slot is read back with an
  // unchecked reinterpret_cast whose V8 embedder type tag is derived from the slot rather
  // than the type -- so reaching the wrong registry's accessor from here would type-confuse
  // rather than fail. Exercise the binding end to end under new_module_registry so that
  // any regression to a registry-specific lookup shows up as a test failure.
  TestServer test(singleWorker(R"((
    compatibilityDate = "2024-10-01",
    compatibilityFlags = ["new_module_registry", "experimental"],
    modules = [
      ( name = "worker",
        esModule =
          `export default {
          `  fetch(req, env) { return new Response("wrapped: " + typeof env.wrapped); }
          `}
      )
    ],
    bindings = [
      ( name = "wrapped",
        wrapped = (
          moduleName = "cloudflare-internal:d1-api"
        )
      )
    ]
  ))"_kj));

  test.server.allowExperimental();
  test.start();

  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "wrapped: object");
}

KJ_TEST("Server: Worker memory limit exceeds the maximum") {
  TestServer test(singleWorker(R"((
    compatibilityDate = "2025-01-01",
    modules = [(name = "main.js", esModule = "export default { fetch() {} }")],
    limits = (memoryMb = 3585)
  ))"_kj));

  test.expectErrors(R"(
    service hello: Worker "hello" limits.memoryMb (3585) cannot exceed 3584 MiB.
  )"_blockquote);
}

KJ_TEST("Server: workerLoader memory limit exceeds the maximum") {
  TestServer test(singleWorker(R"((
    compatibilityDate = "2025-01-01",
    modules = [(name = "main.js", esModule = "export default { fetch() {} }")],
    bindings = [(name = "LOADER", workerLoader = (limits = (memoryMb = 3585)))]
  ))"_kj));

  test.server.allowExperimental();
  test.expectErrors(R"(
    service hello: workerLoader binding "LOADER" limits.memoryMb (3585) cannot exceed 3584 MiB.
  )"_blockquote);
}

KJ_TEST("Server: workerLoader bindings sharing an id must agree on the memory limit") {
  TestServer test(singleWorker(R"((
    compatibilityDate = "2025-01-01",
    modules = [(name = "main.js", esModule = "export default { fetch() {} }")],
    bindings = [
      (name = "FIRST", workerLoader = (id = "shared")),
      (name = "SECOND", workerLoader = (id = "shared", limits = (memoryMb = 128)))
    ]
  ))"_kj));

  test.server.allowExperimental();
  test.expectErrors(R"(
    service hello: workerLoader bindings sharing id "shared" must specify the same limits.memoryMb.
  )"_blockquote);
}

KJ_TEST("Server: duplicate module names are reported as config errors (new module registry)") {
  // Errors thrown while building the new module registry (which happens
  // before the Worker::Script is constructed) must be reported as config
  // errors rather than escaping and aborting server startup.
  TestServer test(singleWorker(R"((
    compatibilityDate = "2024-10-01",
    compatibilityFlags = ["new_module_registry"],
    modules = [
      ( name = "worker",
        esModule =
          `export default {}
      ),
      ( name = "dup",
        esModule =
          `export default 1
      ),
      ( name = "dup",
        esModule =
          `export default 2
      )
    ]
  ))"_kj));

  test.server.allowExperimental();
  // The second error is a consequence of the first: after reporting the
  // registry error, worker construction proceeds with an inert empty script,
  // which registers no handlers.
  test.expectErrors(R"(
    service hello: Module "file:///bundle/dup" already added to bundle
    service hello: No event handlers were registered. This script does nothing.
  )"_blockquote);
}

KJ_TEST("Server: extension modules with non-URL names are config errors (new module registry)") {
  // The new module registry identifies extension modules by URL. An extension
  // module whose name does not parse as an absolute URL must be reported as a
  // config error rather than being silently dropped (which would otherwise
  // surface as a confusing "Module not found" error at import time).
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2024-10-01",
          compatibilityFlags = ["new_module_registry"],
          modules = [
            ( name = "worker",
              esModule =
                `export default {}
            )
          ]
        )
      )
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ],
    extensions = [
      ( modules = [
          ( name = "not-a-url",
            esModule =
              `export default 1
          )
        ]
      )
    ]
  ))"_kj);

  test.server.allowExperimental();
  // The second error is a consequence of the first: after reporting the
  // registry error, worker construction proceeds with an inert empty script,
  // which registers no handlers.
  test.expectErrors(R"(
    service hello: Invalid extension module name "not-a-url": when the new_module_registry compatibility flag is enabled, extension module names must be fully-qualified URLs (e.g. "my-extension:module").
    service hello: No event handlers were registered. This script does nothing.
  )"_blockquote);
}

KJ_TEST("Server: python modules without python_workers flag (new module registry)") {
  // Python modules in a bundle without the python_workers compatibility flag
  // are a config error. Under the new module registry this is detected while
  // building the registry; it must be reported like any other config error
  // (with the same message the legacy registry path reports).
  TestServer test(singleWorker(R"((
    compatibilityDate = "2024-10-01",
    compatibilityFlags = ["new_module_registry"],
    modules = [
      ( name = "worker.py",
        pythonModule =
          `def x(): pass
      )
    ]
  ))"_kj));

  test.server.allowExperimental();
  // The second error is a consequence of the first: after reporting the
  // registry error, worker construction proceeds with an inert empty script,
  // which registers no handlers.
  test.expectErrors(R"(
    service hello: The python_workers compatibility flag is required to use Python.
    service hello: No event handlers were registered. This script does nothing.
  )"_blockquote);
}

KJ_TEST("Server: request headers read after the Worker goes async, and response spellings") {
  TestServer test(singleWorker(R"((
    compatibilityDate = "2022-08-17",
    modules = [
      ( name = "main.js",
        esModule =
          `export default {
          `  async fetch(request) {
          `    const body = await request.text();
          `    const seen = ["host", "x-dup", "x-empty", "x-lower"]
          `        .map(name => name + "=" + request.headers.get(name));
          `    const headers = new Headers();
          `    headers.append("x-a-empty", "");
          `    headers.append("x-b-lower", "1");
          `    headers.append("x-c-Mixed", "2");
          `    return new Response([body, ...seen].join(";"), {headers});
          `  }
          `}
      )
    ]
  ))"_kj));
  test.start();

  auto conn = test.connect("test-addr");
  conn.send(R"(
    POST / HTTP/1.1
    Host: foo
    X-Dup: 1
    x-lower: a
    X-Empty:
    x-dup: 2
    Content-Length: 5

  )"_blockquote);
  // The Worker waits for the body, and reads the headers once it has it.
  KJ_EXPECT(!conn.isEof());
  conn.send("hello");
  auto body = "hello;host=foo;x-dup=1, 2;x-empty=;x-lower=a"_kj;
  conn.recv(kj::str("HTTP/1.1 200 OK\n"
                    "Content-Length: ",
      body.size(),
      "\n"
      "Content-Type: text/plain;charset=UTF-8\n"
      "x-a-empty: \n"
      "x-b-lower: 1\n"
      "x-c-Mixed: 2\n"
      "\n",
      body));
}

KJ_TEST("Server: compatibility dates") {
  // The easiest flag to test is the presence of the global `navigator`.
  auto selfNavigatorCheckerWorker = [](kj::StringPtr compatProperties) {
    return singleWorker(kj::str(R"((
      )",
        compatProperties, R"(,
      modules = [
        ( name = "main.js",
          esModule =
              `export default {
              `  async fetch(request) {
              `    return new Response(!!self.navigator);
              `  }
              `}
        )
      ]
    ))"_kj));
  };

  {
    TestServer test(selfNavigatorCheckerWorker("compatibilityDate = \"2022-08-17\""));

    test.start();
    auto conn = test.connect("test-addr");
    conn.httpGet200("/", "true");
  }

  // In the past, the global wasn't there.
  {
    TestServer test(selfNavigatorCheckerWorker("compatibilityDate = \"2020-01-01\""));

    test.start();
    auto conn = test.connect("test-addr");
    conn.httpGet200("/", "false");
  }

  // Disable using a flag instead of a date.
  {
    TestServer test(selfNavigatorCheckerWorker(
        "compatibilityDate = \"2022-08-17\", compatibilityFlags = [\"no_global_navigator\"]"));

    test.start();
    auto conn = test.connect("test-addr");
    conn.httpGet200("/", "false");
  }
}

KJ_TEST("Server: WebCrypto bindings") {
  TestServer test(singleWorker(R"((
    compatibilityDate = "2022-08-17",
    modules = [
      ( name = "main.js",
        esModule =
          `function hex(buffer) {
          `  return [...new Uint8Array(buffer)]
          `      .map(x => x.toString(16).padStart(2, '0'))
          `      .join('');
          `}
          `
          `export default {
          `  async fetch(request, env) {
          `    let items = [];
          `
          `    let plaintext = new TextEncoder().encode("hello");
          `    let sig = await crypto.subtle.sign({"name": "HMAC", "hash": "SHA-256"},
          `                                       env.hmac, plaintext);
          `    items.push("hmac signature is " + hex(sig));
          `    let ver1 = await crypto.subtle.verify({"name": "HMAC", "hash": "SHA-256"},
          `                                          env.hmac, sig, plaintext);
          `    let ver2 = await crypto.subtle.verify({"name": "HMAC", "hash": "SHA-256"},
          `                                          env.hmac, sig, new Uint8Array([12, 34]));
          `    items.push("hmac verifications: " + ver1 + ", " + ver2);
          `    items.push("hmac extractable? " + env.hmac.extractable);
          `
          `    let hexSig = await crypto.subtle.sign({"name": "HMAC", "hash": "SHA-256"},
          `                                          env.hmacHex, plaintext);
          `    let b64Sig = await crypto.subtle.sign({"name": "HMAC", "hash": "SHA-256"},
          `                                          env.hmacBase64, plaintext);
          `    let jwkSig = await crypto.subtle.sign({"name": "HMAC", "hash": "SHA-256"},
          `                                          env.hmacJwk, plaintext);
          `    items.push("hmac signature (hex key) is " + hex(hexSig));
          `    items.push("hmac signature (base64 key) is " + hex(b64Sig));
          `    items.push("hmac signature (jwk key) is " + hex(jwkSig));
          `
          `    try {
          `      await crypto.subtle.verify({"name": "HMAC", "hash": "SHA-256"},
          `                                 env.hmacHex, sig, plaintext);
          `      items.push("verification with hmacHex was allowed");
          `    } catch (err) {
          `      items.push("verification with hmacHex was not allowed: " + err.message);
          `    }
          `
          `    let ecsig = await crypto.subtle.sign(
          `        {"name": "ECDSA", "namedCurve": "P-256", "hash": "SHA-256"},
          `        env.ecPriv, plaintext);
          `    let ecver = await crypto.subtle.verify(
          `        {"name": "ECDSA", "namedCurve": "P-256", "hash": "SHA-256"},
          `        env.ecPub, ecsig, plaintext);
          `    items.push("ec verification: " + ecver);
          `    items.push("ec extractable? " + env.ecPriv.extractable +
          `                             ", " + env.ecPub.extractable);
          `
          `    return new Response(items.join("\n"));
          `  }
          `}
      )
    ],
    bindings = [
      ( name = "hmac",
        cryptoKey = (
          raw = "testkey",
          algorithm = (
            json = `{"name": "HMAC", "hash": "SHA-256"}
          ),
          usages = [ sign, verify ]
        )
      ),
      ( name = "hmacHex",
        cryptoKey = (
          hex = "746573746b6579",
          algorithm = (
            json = `{"name": "HMAC", "hash": "SHA-256"}
          ),
          usages = [ sign ]
        )
      ),
      ( name = "hmacBase64",
        cryptoKey = (
          base64 = "dGVzdGtleQ==",
          algorithm = (
            json = `{"name": "HMAC", "hash": "SHA-256"}
          ),
          usages = [ sign ]
        )
      ),
      ( name = "hmacJwk",
        cryptoKey = (
          jwk = `{"alg":"HS256","k":"dGVzdGtleQ","kty":"oct"}
          ,
          algorithm = (
            json = `{"name": "HMAC", "hash": "SHA-256"}
          ),
          usages = [ sign ]
        )
      ),

      ( name = "ecPriv",
        cryptoKey = (
          pkcs8 =
            `-----BEGIN PRIVATE KEY-----
            `MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQgXB5SjGILYt4DxPho
            `VUX/lMnLzpJD5R6Jl0bLCuRj8V2hRANCAAQ6pM4KrujAsw2xz0qA6l4DF/waMYVP
            `QNOAakb+S9GwkOgrTbw6AYoawTaW68Vbwadfe2S02ya6yEKGyE3N56by
            `-----END PRIVATE KEY-----
          ,
          algorithm = (
            json = `{"name": "ECDSA", "namedCurve": "P-256"}
          ),
          usages = [ sign ]
        )
      ),

      ( name = "ecPub",
        cryptoKey = (
          spki =
            `-----BEGIN PUBLIC KEY-----
            `MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEOqTOCq7owLMNsc9KgOpeAxf8GjGF
            `T0DTgGpG/kvRsJDoK028OgGKGsE2luvFW8GnX3tktNsmushChshNzeem8g==
            `-----END PUBLIC KEY-----
          ,
          algorithm = (
            json = `{"name": "ECDSA", "namedCurve": "P-256"}
          ),
          usages = [ verify ],
          extractable = true
        )
      )
    ]
  ))"_kj));

  test.start();
  auto conn = test.connect("test-addr");
  conn.httpGet200("/",
      "hmac signature is 4a27693183b28d2616209d6ff5e77646af5fc06ea6affac37415995b07be2ddf\n"
      "hmac verifications: true, false\n"
      "hmac extractable? false\n"
      "hmac signature (hex key) is "
      "4a27693183b28d2616209d6ff5e77646af5fc06ea6affac37415995b07be2ddf\n"
      "hmac signature (base64 key) is "
      "4a27693183b28d2616209d6ff5e77646af5fc06ea6affac37415995b07be2ddf\n"
      "hmac signature (jwk key) is "
      "4a27693183b28d2616209d6ff5e77646af5fc06ea6affac37415995b07be2ddf\n"
      "verification with hmacHex was not allowed: "
      "Requested key usage \"verify\" does not match any usage listed in this CryptoKey.\n"
      "ec verification: true\n"
      "ec extractable? false, true");
}

KJ_TEST("Server: limit timeouts start at the call, not the last event loop poll") {
  kj::EventLoop loop;
  kj::WaitScope waitScope(loop);
  kj::TimerImpl timer(kj::origin<kj::TimePoint>());
  kj::TimerImpl clock(timer.now() + 500 * kj::MILLISECONDS);
  WorkerTimerChannel channel(timer, clock);
  auto timeout = channel.afterLimitTimeout(1 * kj::SECONDS);
  timer.advanceTo(timer.now() + 1 * kj::SECONDS);
  KJ_EXPECT(!timeout.poll(waitScope));
  timer.advanceTo(clock.now() + 1 * kj::SECONDS);
  KJ_EXPECT(timeout.poll(waitScope));
}

KJ_TEST("Server: EventSource schedules the exact retry delay and ignores malformed retry fields") {
  TestServer test(singleWorker(R"((
    compatibilityDate = "2025-01-01",
    bindings = [(name = "self", service = "hello")],
    modules = [(name = "main.js", esModule =
      `export default {
      `  async fetch(request, env) {
      `    if (request.headers.get('Accept') === 'text/event-stream') {
      `      const fields = decodeURIComponent(new URL(request.url).pathname.slice(1));
      `      return new Response(fields + '\ndata:x\n\n', {
      `        headers: { 'Content-Type': 'text/event-stream' },
      `      });
      `    }
      `    const source = new EventSource(request.url, { fetcher: env.self });
      `    await new Promise(resolve => { source.onerror = resolve; });
      `    await new Promise(resolve => { source.onopen = resolve; });
      `    source.close();
      `    return new Response('reconnected');
      `  }
      `}
    )]
  ))"_kj));
  test.start();
  auto check = [&](kj::StringPtr path, size_t seconds) {
    KJ_EXPECT_LOG(INFO, "The server disconnected.");
    auto conn = test.connect("test-addr");
    conn.sendHttpGet(path);
    test.ws.poll();
    auto delay = KJ_ASSERT_NONNULL(test.timer.nextEvent()) - test.timer.now();
    KJ_ASSERT(delay == seconds * kj::SECONDS, path);
    test.wait(seconds);
    conn.recvHttp200("reconnected");
  };
  check("/retry:03000", 3);
  check("/retry:3000%0Aretry:1000x", 3);
  check("/retry:1000%0Aretry:5000x", 1);
}

KJ_TEST("Server: Hyperdrive designator resolving to a Worker does not crash the process") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    try {
                `      const socket = env.hyperdrive.connect();
                `      await socket.opened;
                `      const writer = socket.writable.getWriter();
                `      await writer.write(new TextEncoder().encode("ping"));
                `      const { value } = await socket.readable.getReader().read();
                `      await socket.close();
                `      return new Response("echoed: " + new TextDecoder().decode(value));
                `    } catch (err) {
                `      return new Response("caught: " + err.message);
                `    }
                `  }
                `}
            )
          ],
          bindings = [
            ( name = "hyperdrive",
              hyperdrive = (
                designator = "db-worker",
                database = "test-db",
                user = "test-user",
                password = "test-password",
                scheme = "postgresql"
              )
            )
          ]
        )
      ),
      ( name = "db-worker",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    throw new Error("HTTP not expected");
                `  },
                `  async connect(socket, env, ctx) {
                `    await socket.opened;
                `    const { value } = await socket.readable.getReader().read();
                `    await socket.writable.getWriter().write(value);
                `  }
                `}
            )
          ]
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.server.allowExperimental();
  test.start();

  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "echoed: ping");
}

KJ_TEST("Server: connect() with Worker as outbound, no connect_pass_though") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          compatibilityFlags = ["nodejs_compat"],
          globalOutbound = "outbound-worker",
          modules = [
            ( name = "main.js",
              esModule =
                `import { connect } from 'cloudflare:sockets';
                `import assert from 'node:assert';
                `
                `export default {
                `  async fetch(request, env) {
                `    await assert.rejects(async () => { await connect("subhost:123").opened; }, {
                `       name: "Error",
                `       message: "proxy request failed, cannot connect to the specified address",
                `    });
                `
                `    return new Response("OK");
                `  }
                `}
            )
          ]
        )
      ),
      ( name = "outbound-worker",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    throw new Error("HTTP not expected");
                `  }
                `}
            )
          ]
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  KJ_EXPECT_LOG(ERROR, "Handler does not export a connect() function");
  test.server.allowExperimental();
  test.start();
  auto conn = test.connect("test-addr");
  conn.sendHttpGet("/");

  conn.recvHttp200("OK");
}

KJ_TEST("Server: connect() with Worker as outbound, with connect_pass_though") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          compatibilityFlags = ["nodejs_compat"],
          globalOutbound = "outbound-worker",
          modules = [
            ( name = "main.js",
              esModule =
                `import { connect } from 'cloudflare:sockets';
                `import assert from 'node:assert';
                `
                `export default {
                `  async fetch(request, env) {
                `    let sock = connect("subhost:123");
                `
                `    let writer = sock.writable.getWriter();
                `    await writer.write(new TextEncoder().encode("hello"));
                `    await writer.close();
                `
                `    let reader = sock.readable.getReader();
                `    let chunk = await reader.read();
                `    assert.strictEqual(chunk.done, false);
                `    assert.strictEqual(new TextDecoder().decode(chunk.value), "goodbye");
                `
                `    await sock.close();
                `    return new Response("OK");
                `  }
                `}
            )
          ]
        )
      ),
      ( name = "outbound-worker",
        worker = (
          compatibilityDate = "2022-08-17",
          compatibilityFlags = ["connect_pass_through"],
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    throw new Error("HTTP not expected");
                `  }
                `}
            )
          ]
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.server.allowExperimental();
  test.start();
  auto conn = test.connect("test-addr");
  conn.sendHttpGet("/");

  auto subreq = test.receiveInternetSubrequest("subhost:123");
  subreq.recv("hello");
  subreq.send("goodbye");

  conn.recvHttp200("OK");
}

KJ_TEST("Server: capability bindings") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    let items = [];
                `    items.push(await (await env.fetcher.fetch("http://foo")).text());
                `    items.push(await env.kv.get("bar"));
                `    items.push(await (await env.r2.get("baz")).text());
                `    await env.queue.send("hello");
                `    items.push("Hello from Queue\n");
                `    const connection = await env.hyperdrive.connect();
                `    const encoded = new TextEncoder().encode("hyperdrive-test");
                `    await connection.writable.getWriter().write(new Uint8Array(encoded));
                `    items.push(`Hello from Hyperdrive(${env.hyperdrive.user})\n`);
                `    return new Response(items.join(""));
                `  }
                `}
            )
          ],
          bindings = [
            ( name = "fetcher",
              service = "service-outbound"
            ),
            ( name = "kv",
              kvNamespace = "kv-outbound"
            ),
            ( name = "r2",
              r2Bucket = "r2-outbound"
            ),
            ( name = "queue",
              queue = "queue-outbound"
            ),
            ( name = "hyperdrive",
              hyperdrive = (
                designator = "hyperdrive-outbound",
                database = "test-db",
                user = "test-user",
                password = "test-password",
                scheme = "postgresql"
              )
            )
          ]
        )
      ),
      ( name = "service-outbound", external = "service-host" ),
      ( name = "kv-outbound", external = "kv-host" ),
      ( name = "r2-outbound", external = "r2-host" ),
      ( name = "queue-outbound", external = "queue-host" ),
      ( name = "hyperdrive-outbound", external = (
        address = "hyperdrive-host",
        tcp = ()
      ))
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.start();
  auto conn = test.connect("test-addr");
  conn.sendHttpGet("/");

  {
    auto subreq = test.receiveSubrequest("service-host");
    subreq.recv(R"(
      GET / HTTP/1.1
      Host: foo

    )"_blockquote);
    subreq.send(R"(
      HTTP/1.1 200 OK
      Content-Length: 16
      Content-Type: text/plain;charset=UTF-8

      Hello from HTTP
    )"_blockquote);
  }

  {
    auto subreq = test.receiveSubrequest("kv-host");
    subreq.recv(R"(
      GET /bar?urlencoded=true HTTP/1.1
      Host: fake-host
      CF-KV-FLPROD-405: https://fake-host/bar?urlencoded=true

    )"_blockquote);
    subreq.send(R"(
      HTTP/1.1 200 OK
      Content-Length: 14

      Hello from KV
    )"_blockquote);
  }

  {
    auto subreq = test.receiveSubrequest("r2-host");
    subreq.recv(R"(
      GET / HTTP/1.1
      Host: fake-host
      CF-R2-Request: {"version":1,"method":"get","object":"baz"}

    )"_blockquote);
    subreq.send(R"(
      HTTP/1.1 200 OK
      Content-Length: 16
      CF-R2-Metadata-Size: 2

      {}Hello from R2
    )"_blockquote);
  }

  {
    auto subreq = test.receiveSubrequest("queue-host");
    // We use a regex match to avoid dealing with the non-text characters in the POST body (which
    // may change as v8 serialization versions change over time).
    subreq.recvRegex(R"(
      POST /message HTTP/1.1
      Content-Length: 9
      Host: fake-host
      Content-Type: application/octet-stream

      .+hello)"_blockquote);
    subreq.send(R"(
      HTTP/1.1 200 OK
      Content-Type: application/json
      Content-Length: 27

      {"metadata":{"metrics":{}}}
    )"_blockquote);
  }

  {
    auto subreq = test.receiveSubrequest("hyperdrive-host");
    subreq.recv("hyperdrive-test");
  }
  conn.recvHttp200(R"(
    Hello from HTTP
    Hello from KV
    Hello from R2
    Hello from Queue
    Hello from Hyperdrive(test-user)
  )"_blockquote);
}

KJ_TEST("Server: Hyperdrive connect via synthetic IP") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `import { connect } from 'cloudflare:sockets';
                `export default {
                `  async fetch(request, env) {
                `    const ip = env.hyperdrive.ip;
                `    if (!/^240\.0\.\d{1,3}\.\d{1,3}$/.test(ip)) {
                `      throw new Error(`unexpected hyperdrive ip: ${ip}`);
                `    }
                `    const connection = connect(`${ip}:5432`);
                `    const encoded = new TextEncoder().encode("hyperdrive-ip-test");
                `    await connection.writable.getWriter().write(new Uint8Array(encoded));
                `    return new Response("OK");
                `  }
                `}
            )
          ],
          bindings = [
            ( name = "hyperdrive",
              hyperdrive = (
                designator = "hyperdrive-outbound",
                database = "test-db",
                user = "test-user",
                password = "test-password",
                scheme = "postgresql"
              )
            )
          ]
        )
      ),
      ( name = "hyperdrive-outbound", external = (
        address = "hyperdrive-host",
        tcp = ()
      ))
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.start();
  auto conn = test.connect("test-addr");
  conn.sendHttpGet("/");

  {
    auto subreq = test.receiveSubrequest("hyperdrive-host");
    subreq.recv("hyperdrive-ip-test");
  }
  conn.recvHttp200("OK");
}

KJ_TEST("Server: Hyperdrive host resolves via node:dns to synthetic IP") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          compatibilityFlags = ["nodejs_compat"],
          modules = [
            ( name = "main.js",
              esModule =
                `import { connect } from 'cloudflare:sockets';
                `import { promises as dns } from 'node:dns';
                `export default {
                `  async fetch(request, env) {
                `    // Reading host primes the connect/dns overrides.
                `    const host = env.hyperdrive.host;
                `    const { address, family } = await dns.lookup(host);
                `    if (family !== 4 || !/^240\.0\.\d{1,3}\.\d{1,3}$/.test(address)) {
                `      throw new Error(`unexpected lookup result: ${address}/${family}`);
                `    }
                `    const connection = connect(`${address}:5432`);
                `    const encoded = new TextEncoder().encode("hyperdrive-dns-test");
                `    await connection.writable.getWriter().write(new Uint8Array(encoded));
                `    return new Response("OK");
                `  }
                `}
            )
          ],
          bindings = [
            ( name = "hyperdrive",
              hyperdrive = (
                designator = "hyperdrive-outbound",
                database = "test-db",
                user = "test-user",
                password = "test-password",
                scheme = "postgresql"
              )
            )
          ]
        )
      ),
      ( name = "hyperdrive-outbound", external = (
        address = "hyperdrive-host",
        tcp = ()
      ))
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.start();
  auto conn = test.connect("test-addr");
  conn.sendHttpGet("/");

  {
    auto subreq = test.receiveSubrequest("hyperdrive-host");
    subreq.recv("hyperdrive-dns-test");
  }
  conn.recvHttp200("OK");
}

KJ_TEST("Server: Hyperdrive host resolves via node:dns resolve4 to synthetic IP") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          compatibilityFlags = ["nodejs_compat"],
          modules = [
            ( name = "main.js",
              esModule =
                `import { connect } from 'cloudflare:sockets';
                `import { promises as dns } from 'node:dns';
                `export default {
                `  async fetch(request, env) {
                `    // Reading host primes the connect/dns overrides.
                `    const host = env.hyperdrive.host;
                `    const [address] = await dns.resolve4(host);
                `    if (!/^240\.0\.\d{1,3}\.\d{1,3}$/.test(address)) {
                `      throw new Error(`unexpected resolve4 result: ${address}`);
                `    }
                `    const connection = connect(`${address}:5432`);
                `    const encoded = new TextEncoder().encode("hyperdrive-resolve4-test");
                `    await connection.writable.getWriter().write(new Uint8Array(encoded));
                `    return new Response("OK");
                `  }
                `}
            )
          ],
          bindings = [
            ( name = "hyperdrive",
              hyperdrive = (
                designator = "hyperdrive-outbound",
                database = "test-db",
                user = "test-user",
                password = "test-password",
                scheme = "postgresql"
              )
            )
          ]
        )
      ),
      ( name = "hyperdrive-outbound", external = (
        address = "hyperdrive-host",
        tcp = ()
      ))
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.start();
  auto conn = test.connect("test-addr");
  conn.sendHttpGet("/");

  {
    auto subreq = test.receiveSubrequest("hyperdrive-host");
    subreq.recv("hyperdrive-resolve4-test");
  }
  conn.recvHttp200("OK");
}

KJ_TEST("Server: Hyperdrive connect via IPv4-mapped IPv6") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `import { connect } from 'cloudflare:sockets';
                `export default {
                `  async fetch(request, env) {
                `    // The IPv4-mapped IPv6 spelling must route to the same override as the IPv4.
                `    const connection = connect(`[::ffff:${env.hyperdrive.ip}]:5432`);
                `    const encoded = new TextEncoder().encode("hyperdrive-mapped-test");
                `    await connection.writable.getWriter().write(new Uint8Array(encoded));
                `    return new Response("OK");
                `  }
                `}
            )
          ],
          bindings = [
            ( name = "hyperdrive",
              hyperdrive = (
                designator = "hyperdrive-outbound",
                database = "test-db",
                user = "test-user",
                password = "test-password",
                scheme = "postgresql"
              )
            )
          ]
        )
      ),
      ( name = "hyperdrive-outbound", external = (
        address = "hyperdrive-host",
        tcp = ()
      ))
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.start();
  auto conn = test.connect("test-addr");
  conn.sendHttpGet("/");

  {
    auto subreq = test.receiveSubrequest("hyperdrive-host");
    subreq.recv("hyperdrive-mapped-test");
  }
  conn.recvHttp200("OK");
}

KJ_TEST("Server: referencing non-extant default entrypoint is not an error") {
  // For historical reasons, it's not a config error to refer to to the default entrypoint of
  // a service that has no default export.
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export let alt = {
                `  async fetch(request, env) {
                `    return new Response("OK");
                `  }
                `}
            )
          ],
        )
      ),
    ],
    sockets = [
      ( name = "main", address = "test-addr", service = "hello" ),
    ]
  ))"_kj);
  test.start();

  // A request will still fail at runtime, but we shouldn't have seen startup/config errors.
  auto conn = test.connect("test-addr");
  conn.sendHttpGet("/");

  // Due to the Deep Magic (bugs) going back to the dawn of Module Workers, if an HTTP request is
  // delivered to the default entrypoint of a module worker that has no default export, then the
  // system will fall back to calling event handlers registered with addEventListener("fetch").
  //
  // There is a magic deeper still in which, due to mistakes introduced in the stillness and the
  // darkness before Module Workers dawned, if none of those event listeners call
  // `event.respondWith()` (perhaps because *there are no event listeners*), then the request falls
  // back to default handling, in which it simply passes through to fetch() and makes a subrequest.
  //
  // So... we expect... a subrequest...
  {
    auto subreq = test.receiveSubrequest("foo", {"public"});
    subreq.recv(R"(
      GET / HTTP/1.1
      Host: foo

    )"_blockquote);
    subreq.send(R"(
      HTTP/1.1 200 OK
      Content-Length: 3

      wat)"_blockquote);
  }

  conn.recv(R"(
    HTTP/1.1 200 OK
    Content-Length: 3

    wat)"_blockquote);
}

KJ_TEST("Server: referencing DO class as entrypoint is not an error") {
  // For historical reasons, it's not a config error to refer to an actor class as a stateless
  // entrypoint.
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `import { DurableObject } from "cloudflare:workers"
                `
                `export class SomeActor extends DurableObject {}
                `
                `export default {
                `  async fetch(request, env) {
                `    return new Response("OK");
                `  }
                `}
            )
          ],
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = (name = "hello", entrypoint = "SomeActor")
      ),
    ]
  ))"_kj);

  // We see a log warning at config time, but config otherwise completes successfully.
  {
    // TODO(soon): Restore this warning once miniflare no longer generates config that causes
    //   it to log spuriously.
    //
    // KJ_EXPECT_LOG(WARNING,
    //     "A ServiceDesignator in the config referenced the entrypoint \"SomeActor\", but this "
    //     "class does not extend 'WorkerEntrypoint'. Attempts to call this entrypoint will "
    //     "fail at runtime, but historically this was not a startup-time error. Future "
    //     "versions of workerd may make this a startup-time error.");
    test.start();
  }

  // However, a request will still fail at runtime.
  KJ_EXPECT_LOG(ERROR, "worker is not an actor but class name was requested");
  KJ_EXPECT_LOG(INFO, "Unable to get exported handler");
  KJ_EXPECT_LOG(ERROR, "Unable to get exported handler");

  auto conn = test.connect("test-addr");
  conn.sendHttpGet("/");
  conn.recv(R"(
    HTTP/1.1 500 Internal Server Error
    Connection: close
    Content-Length: 21

    Internal Server Error)"_blockquote);
}

KJ_TEST("Server: exporting a DO class as the default export is not an error") {
  // For historical reasons, it's not a config error to export a DO class as the default
  // entrypoint. It doesn't work at runtime, but it's not a config error.
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `import { DurableObject } from "cloudflare:workers"
                `
                `export default class extends DurableObject {
                `  async fetch(request) {
                `    return new Response("this should not be called");
                `  }
                `}
            )
          ],
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      ),
    ]
  ))"_kj);

  // We see a log error at config time, but config otherwise completes successfully.
  {
    KJ_EXPECT_LOG(ERROR,
        "Exported actor class as default entrypoint. This doesn't work, but historically "
        "did not produce a startup-time error.");
    test.start();
  }

  // Note that there is no way to actually configure the default export as a DO class since
  // `className` is non-optional in both `DurableObjectNamespace` and
  // `DurableObjectNamespaceDesignator`.
  //
  // We can, however, try to send a stateless request to the default entrypoint and see what
  // happens!
  //
  // Since the runtime does not believe there is any (stateless) entrypoint exported as the
  // default entrypoint, if you try to send a request to it, it behaves the same as if there were
  // no `export default` at all.
  //
  // The behavior of this is quite strange. See the comment in the earlier test:
  //
  //   KJ_TEST("Server: referencing non-extant default entrypoint is not an error")
  auto conn = test.connect("test-addr");
  conn.sendHttpGet("/");

  {
    auto subreq = test.receiveSubrequest("foo", {"public"});
    subreq.recv(R"(
      GET / HTTP/1.1
      Host: foo

    )"_blockquote);
    subreq.send(R"(
      HTTP/1.1 200 OK
      Content-Length: 3

      wat)"_blockquote);
  }

  conn.recv(R"(
    HTTP/1.1 200 OK
    Content-Length: 3

    wat)"_blockquote);
}

KJ_TEST("Server: configuring a DO namespace with no class export is not an error") {
  // For historical reasons, it's not a config error to configure a DO namespace when there is
  // no corresponding class export.
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    return env.ns.get(env.ns.newUniqueId()).fetch(request);
                `    //return new Response("OK");
                `  }
                `}
            )
          ],
          bindings = [(name = "ns", durableObjectNamespace = "MyActorClass")],
          durableObjectNamespaces = [
            ( className = "MyActorClass",
              uniqueKey = "mykey",
            )
          ],
          durableObjectStorage = (inMemory = void)
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      ),
    ]
  ))"_kj);

  // We see a log warning at config time, but config otherwise completes successfully.
  {
    KJ_EXPECT_LOG(WARNING,
        "A DurableObjectNamespace in the config referenced the class \"MyActorClass\", but "
        "no such Durable Object class is exported from the worker. Please make sure the "
        "class name matches, it is exported, and the class extends 'DurableObject'. "
        "Attempts to call to this Durable Object class will fail at runtime, but historically "
        "this was not a startup-time error. Future versions of workerd may make this a "
        "startup-time error.");
    test.start();
  }

  // However, a request will still fail at runtime.
  KJ_EXPECT_LOG(ERROR, "no such actor class");
  KJ_EXPECT_LOG(INFO, "internal error");
  KJ_EXPECT_LOG(INFO, "internal error");
  KJ_EXPECT_LOG(ERROR, "internal error");

  auto conn = test.connect("test-addr");
  conn.sendHttpGet("/");
  conn.recv(R"(
    HTTP/1.1 500 Internal Server Error
    Connection: close
    Content-Length: 21

    Internal Server Error)"_blockquote);
}

KJ_TEST("Server: named images and directory snapshots are not startup sources") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2026-08-01",
          modules = [
            ( name = "main.js",
              esModule =
                `import { DurableObject } from "cloudflare:workers";
                `export default {
                `  fetch(request, env) {
                `    return env.ns.get(env.ns.idFromName("test")).fetch(request);
                `  }
                `}
                `export class NamedImageContainer extends DurableObject {
                `  async fetch() {
                `    const before = Number(await (await this.env.dockerCheck.fetch(
                `        "http://docker/check")).text());
                `    this.ctx.container.start({
                `      directorySnapshots: [{
                `        snapshot: {id: "unused", size: 0, dir: "/data"},
                `      }],
                `    });
                `    try {
                `      await this.ctx.container.monitor();
                `      return new Response("no error");
                `    } catch (error) {
                `      const response = await this.env.dockerCheck.fetch("http://docker/check");
                `      const requests = Number(await response.text()) - before;
                `      return new Response(`${error.message}; Docker requests: ${requests}`);
                `    }
                `  }
                `}
            )
          ],
          bindings = [
            (name = "ns", durableObjectNamespace = "NamedImageContainer"),
            (name = "dockerCheck", service = "docker"),
          ],
          durableObjectNamespaces = [
            ( className = "NamedImageContainer",
              uniqueKey = "named-image-container",
              container = (
                images = [(name = "app", image = "registry.example.com/app:latest")],
              ),
            ),
          ],
          durableObjectStorage = (inMemory = void),
          containerEngine = (localDocker = (
            socketPath = "docker-addr",
            containerEgressInterceptorImage = "unused",
          )),
        )
      ),
      ( name = "docker",
        worker = (
          compatibilityDate = "2026-08-01",
          modules = [
            ( name = "main.js",
              esModule =
                `let requests = 0;
                `export default {
                `  fetch(request) {
                `    const path = new URL(request.url).pathname;
                `    if (path === "/check") {
                `      return new Response(String(requests));
                `    }
                `    // The process-wide stale-volume scan is not part of container startup.
                `    if (path !== "/volumes") ++requests;
                `    return new Response(null, {status: 404});
                `  }
                `}
            )
          ],
        )
      ),
    ],
    sockets = [
      ( name = "main", address = "test-addr", service = "hello" ),
      ( name = "docker", address = "docker-addr", service = "docker" ),
    ],
  ))"_kj);

  test.server.allowExperimental();
  test.start();
  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "Container failed to start; Docker requests: 0");
}

// A Docker Engine the test plays, for the container client's handling of what Docker answers:
// the test answers each request the client sends to `docker-addr`, and serves the networking
// sidecar's API on a real TCP port, since the client reaches the sidecar through the kernel.
class FakeDocker {
 public:
  explicit FakeDocker(TestServer& test): test(test), sidecarListener(test.listenTcp()) {}

  // An HTTP message's start line, head and body.
  struct Message {
    kj::String line;
    kj::String head;
    kj::String body;

    // The value of header `name`, if the head has it.
    kj::Maybe<kj::String> header(kj::StringPtr name) const {
      std::cmatch match;
      if (!std::regex_search(head.cStr(), match,
              std::regex(kj::str("\r\n", name, ": *([^\r]*)").cStr(), std::regex::icase))) {
        return kj::none;
      }
      return kj::str(match[1].str().c_str());
    }

    void expectBody(kj::StringPtr pattern, kj::SourceLocation loc = {}) const {
      KJ_EXPECT_AT(
          std::regex_match(body.cStr(), std::regex(pattern.cStr())), loc, line, body, pattern);
    }
  };

  struct Request: Message {
    TestStream stream;

    void respond(kj::StringPtr status, kj::StringPtr content = ""_kj) {
      stream.send(kj::str(
          "HTTP/1.1 ", status, "\r\nContent-Length: ", content.size(), "\r\n\r\n", content));
    }
  };

  // The next request to Docker, whose request line must match `expected`; `{name}` stands for
  // the container's name. The process-wide stale-volume scan a client may send first is
  // answered on the way.
  Request receive(kj::StringPtr expected, kj::SourceLocation loc = {}) {
    for (;;) {
      auto request = accept(test.server.accept("docker-addr"), "Docker request", loc);
      if (!answeredScan(request)) {
        check(request, expected, loc);
        return request;
      }
    }
  }

  // Waits for the client to close `request`'s connection, which it does once it has read the
  // answer. A test that advances virtual time right after answering the sidecar waits for this
  // first: the answer crosses the kernel, and a timer the client sets on reading it would
  // otherwise be set only after time has moved on.
  void expectClosed(Request& request, kj::SourceLocation loc = {}) {
    char c;
    KJ_EXPECT_AT(
        within(request.stream.getStream().tryRead(&c, 1, 1), "close", loc) == 0, loc, request.line);
  }

  // The next request to the sidecar's API.
  Request receiveSidecar(kj::StringPtr expected, kj::SourceLocation loc = {}) {
    auto request = accept(sidecarListener->accept(), "sidecar request", loc);
    check(request, expected, loc);
    return request;
  }

  // Fails if a request to Docker is waiting, saying `why` it should not be. A request through
  // the kernel may still be in flight, so for the sidecar this cannot fail when it should,
  // though it cannot fail when it should not.
  void expectNoRequest(kj::StringPtr why = "unexpected request"_kj, kj::SourceLocation loc = {}) {
    for (;;) {
      auto promise = test.server.accept("docker-addr");
      if (!promise.poll(test.ws)) return;
      auto request = read(TestStream(test.ws, promise.wait(test.ws)));
      if (!answeredScan(request)) {
        KJ_FAIL_EXPECT_AT(loc, why, request.line);
        return;
      }
    }
  }
  void expectNoSidecarRequest(kj::StringPtr why, kj::SourceLocation loc = {}) {
    auto promise = sidecarListener->accept();
    if (promise.poll(test.ws)) {
      KJ_FAIL_EXPECT_AT(loc, why, read(TestStream(test.ws, promise.wait(test.ws))).line);
    }
  }

  // The result of `promise`, which may wait on the kernel. The bound only matters to a failing
  // test.
  template <typename T>
  T within(kj::Promise<T> promise, kj::StringPtr what, kj::SourceLocation loc = {}) {
    return promise
        .exclusiveJoin(test.io.getTimer().afterDelay(10 * kj::SECONDS).then([what, loc]() -> T {
      KJ_FAIL_REQUIRE_AT(loc, "never came", what);
    })).wait(test.ws);
  }

  // Reads one HTTP message, its head and its body (by `Content-Length` or chunked), from
  // `stream`.
  Message readMessage(kj::AsyncIoStream& stream, kj::SourceLocation loc = {}) {
    auto text = readLine(stream, "\r\n\r\n", loc);
    auto line = kj::str(text.first(KJ_ASSERT_NONNULL(text.find("\r\n"_kj))));
    Message message{kj::mv(line), kj::mv(text), nullptr};
    KJ_IF_SOME(encoding, message.header("Transfer-Encoding")) {
      KJ_REQUIRE_AT(encoding == "chunked", loc, encoding);
      kj::Vector<kj::String> chunks;
      for (;;) {
        auto size = readLine(stream, "\r\n", loc);
        auto length = KJ_ASSERT_NONNULL(
            kj::str("0x", size.first(size.size() - 2)).tryParseAs<size_t>(), size);
        auto chunk = kj::heapString(length + 2);
        within(stream.read(chunk.asBytes()), "chunk", loc);
        if (length == 0) break;
        chunks.add(kj::str(chunk.first(length)));
      }
      message.body = kj::strArray(chunks, "");
      return message;
    }
    size_t length = 0;
    KJ_IF_SOME(value, message.header("Content-Length")) {
      length = KJ_ASSERT_NONNULL(value.tryParseAs<size_t>());
    }
    message.body = kj::heapString(length);
    if (length > 0) within(stream.read(message.body.asBytes()), "message body", loc);
    return message;
  }

  // Reads from `stream` up to and including `end`.
  kj::String readLine(kj::AsyncIoStream& stream, kj::StringPtr end, kj::SourceLocation loc) {
    kj::Vector<char> text;
    while (!text.asPtr().endsWith(end.asArray())) {
      char c;
      KJ_REQUIRE_AT(within(stream.tryRead(&c, 1, 1), "message", loc) == 1, loc,
          "message ended early", kj::str(text.asPtr()));
      text.add(c);
    }
    return kj::str(text.asPtr());
  }

  // The actor's question, when it starts, whether its container is running: not, unless
  // `status` gives Docker's state.
  void actorStarts(kj::StringPtr status = nullptr, kj::SourceLocation loc = {}) {
    auto request = receive("GET /containers/[^/ ]+/json HTTP/1.1", loc);
    auto path = request.line.slice("GET /containers/"_kj.size());
    name = kj::str(path.first(KJ_ASSERT_NONNULL(path.findFirst('/'))));
    if (status == nullptr) {
      request.respond("404 Not Found");
    } else {
      request.respond("200 OK", kj::str(R"({"State":{"Status":")", status, R"("}})"));
    }
  }

  // Answers a start() that succeeds: the egress listener, a fresh sidecar, the egress config,
  // and the container.
  void start(kj::SourceLocation loc = {}) {
    sidecarStarts(loc);
    sidecarConfigured(FULL_EGRESS_CONFIG, loc);
    egressConfigUpdated(loc);
    containerStarts(loc);
  }

  // The egress listener, then a fresh sidecar up to its inspection.
  void sidecarStarts(kj::SourceLocation loc = {}) {
    receive("GET /networks/bridge HTTP/1.1", loc).respond("200 OK", BRIDGE);
    receive("DELETE /containers/{name}-proxy\\?force=true HTTP/1.1", loc).respond("404 Not Found");
    receive("GET /networks/bridge HTTP/1.1", loc).respond("200 OK", BRIDGE);
    receive("GET /networks/bridge HTTP/1.1", loc).respond("200 OK", BRIDGE);
    auto create = receive("POST /containers/create\\?name={name}-proxy HTTP/1.1", loc);
    create.respond("201 Created", R"({"Id":"sidecar"})");
    sidecarCreate = kj::mv(create.body);
    receive("POST /containers/{name}-proxy/start HTTP/1.1", loc).respond("204 No Content");
    sidecarInspected(loc);
  }

  // The sidecar's inspection, which finds it running.
  void sidecarInspected(kj::SourceLocation loc = {}) {
    receive("GET /containers/{name}-proxy/json HTTP/1.1", loc)
        .respond("200 OK",
            kj::str(R"({"State":{"Status":"running"},"NetworkSettings":{"Ports":{"39001/tcp":)",
                R"([{"HostIp":"0.0.0.0","HostPort":")", sidecarListener->getPort(), R"("}]}}})"));
  }

  // The sidecar's egress config, `pattern` its body, then the sidecar's CA certificate.
  void sidecarConfigured(kj::StringPtr pattern = FULL_EGRESS_CONFIG, kj::SourceLocation loc = {}) {
    auto config = receiveSidecar("PUT /egress HTTP/1.1", loc);
    config.expectBody(pattern, loc);
    config.respond("200 OK");
    egressConfigs.add(kj::mv(config.body));
    receiveSidecar("GET /ca HTTP/1.1", loc).respond("200 OK", "CERT");
  }

  // The egress config every start() pushes.
  void egressConfigUpdated(kj::SourceLocation loc = {}) {
    auto config = receiveSidecar("PUT /egress HTTP/1.1", loc);
    config.expectBody(FULL_EGRESS_CONFIG, loc);
    config.respond("200 OK");
    egressConfigs.add(kj::mv(config.body));
  }

  // The container's creation and start.
  void containerStarts(kj::SourceLocation loc = {}) {
    auto create = receive("POST /containers/create\\?name={name} HTTP/1.1", loc);
    create.respond("201 Created", R"({"Id":"container"})");
    containerCreate = kj::mv(create.body);
    receive("POST /containers/{name}/start HTTP/1.1", loc).respond("204 No Content");
  }

  // A start() up to its question whether Docker has the image that an alias stands for.
  Request aliasInspected(kj::SourceLocation loc = {}) {
    sidecarStarts(loc);
    sidecarConfigured(FULL_EGRESS_CONFIG, loc);
    egressConfigUpdated(loc);
    return receive(kj::str("GET /images/", ALIASED_IMAGE, "/json HTTP/1.1"), loc);
  }

  // A container's removal: by a failed start(), destroy() or the client's shutdown.
  void containerRemoved(kj::StringPtr suffix = ""_kj, kj::SourceLocation loc = {}) {
    receive(kj::str("DELETE /containers/{name}", suffix, "\\?force=true HTTP/1.1"), loc)
        .respond("204 No Content");
    receive(kj::str("POST /containers/{name}", suffix, "/wait\\?condition=removed HTTP/1.1"), loc)
        .respond("200 OK", R"({"StatusCode":0})");
  }

  // The runtime's own wait for the container, which it sends once the container is started or
  // recovered. Hold it unanswered to keep the container running.
  Request monitored(kj::SourceLocation loc = {}) {
    return receive("POST /containers/{name}/wait HTTP/1.1", loc);
  }

  // The name Docker knows the container by, once the actor has started.
  kj::String name;
  // The bodies of the last creates of the sidecar and the container, and of each egress config.
  kj::String sidecarCreate;
  kj::String containerCreate;
  kj::Vector<kj::String> egressConfigs;

  // The image that "cloudflare/debian-trixie" stands for, pinned by digest and URI-encoded.
  static constexpr kj::StringPtr ALIASED_IMAGE =
      "docker\\.io%2Flibrary%2Fnode%3A[^/ ]+%40sha256%3A[0-9a-f]{64}"_kj;

  // The bridge network. On Linux the egress listener binds the gateway's address, so it is the
  // loopback address the test can reach.
  static constexpr kj::StringPtr BRIDGE =
      R"({"IPAM":{"Config":[{"Gateway":"127.0.0.1","Subnet":"172.17.0.0/16"}]}})"_kj;
  // What a start() tells the sidecar: the egress listener's port, the DNS allow-list and
  // whether the container may reach the internet.
  static constexpr kj::StringPtr FULL_EGRESS_CONFIG =
      R"(\{"port":[1-9][0-9]*,"dns":\{"allowHostnames":\[\]\},"internet":\{"enabled":false\}\})"_kj;
  // What a recovered sidecar is told: only the egress listener's port.
  static constexpr kj::StringPtr PORT_ONLY_EGRESS_CONFIG = R"(\{"port":[1-9][0-9]*\})"_kj;

 private:
  TestServer& test;
  kj::Own<kj::ConnectionReceiver> sidecarListener;

  Request accept(
      kj::Promise<kj::Own<kj::AsyncIoStream>> promise, kj::StringPtr what, kj::SourceLocation loc) {
    return read(TestStream(test.ws, within(kj::mv(promise), what, loc)), loc);
  }

  Request read(TestStream stream, kj::SourceLocation loc = {}) {
    auto message = readMessage(stream.getStream(), loc);
    return {kj::mv(message), kj::mv(stream)};
  }

  bool answeredScan(Request& request) {
    if (!request.line.startsWith("GET /volumes?")) return false;
    request.respond("404 Not Found");
    return true;
  }

  // Stops the test at the first request that is not the one expected: what follows would only
  // repeat the failure.
  void check(const Message& request, kj::StringPtr expected, kj::SourceLocation loc) {
    // A name is `workerd-` and a URI-encoded key, so it has no character a regex treats as
    // special.
    auto pattern = std::regex_replace(std::string(expected.cStr()), std::regex("\\{name\\}"),
        std::string(name == nullptr ? "[^/ ]+" : name.cStr()));
    KJ_REQUIRE_AT(
        std::regex_match(request.line.cStr(), std::regex(pattern)), loc, request.line, expected);
  }
};

// Durable Objects with containers on the Docker the test plays (FakeDocker). The request's path
// names the scenario `Scenarios` runs; the response is what the scenario returns, or the error
// it threw, marked if it is retryable.
const kj::StringPtr FAKE_DOCKER_CONFIG = R"CONFIG((
  services = [
    ( name = "hello",
      worker = (
        compatibilityDate = "2026-08-01",
        modules = [
          ( name = "main.js",
            esModule =
              `import { DurableObject } from "cloudflare:workers";
              `const settle = (promise) => promise.then((value) => `ok ${value}`, (error) =>
              `    `${error.name}${error.retryable ? " (retryable)" : ""}: ${error.message}`);
              `export default {
              `  async fetch(request, env) {
              `    return new Response(await settle(
              `        env.ns.get(env.ns.idFromName("test")).fetch(request).then((r) => r.text())));
              `  }
              `}
              `const snapshot = (id) => ({
              `  directorySnapshots: [{snapshot: {id, size: 0, dir: "/data"}}],
              `});
              `export class Scenarios extends DurableObject {
              `  async fetch(request) {
              `    const scenario = new URL(request.url).pathname.slice(1);
              `    return new Response(await settle(this[scenario](this.ctx.container)));
              `  }
              `  async running(container) {
              `    return container.running;
              `  }
              `  async abort(container) {
              `    this.ctx.abort(new Error("stopped"));
              `  }
              `  async retriedStart(container) {
              `    const results = [];
              `    for (const id of ["00000000-0000-4000-8000-00000000000a",
              `                      "00000000-0000-4000-8000-00000000000b"]) {
              `      container.start(snapshot(id));
              `      results.push(await settle(container.monitor()));
              `    }
              `    return results.join("; ");
              `  }
              `  async startAndMonitor(container) {
              `    container.start();
              `    return container.monitor();
              `  }
              `  async startAliasAndMonitor(container) {
              `    container.start({image: "cloudflare/debian-trixie"});
              `    return container.monitor();
              `  }
              `  async startAliasAndInspect(container) {
              `    container.start({image: "cloudflare/debian-trixie"});
              `    return (await container.inspect()).image;
              `  }
              `  async destroyWithReason(container) {
              `    await container.destroy(new Error("aborted"));
              `    return "destroyed";
              `  }
              `  async restartAfterDestroy(container) {
              `    container.start();
              `    const monitor = settle(container.monitor());
              `    await container.inspect();
              `    await container.destroy();
              `    const first = await monitor;
              `    container.start();
              `    return `${first}; ${await settle(container.monitor())}`;
              `  }
              `  async exec(container) {
              `    container.start();
              `    const process = await container.exec(["true"], {stdout: "ignore", stderr: "ignore"});
              `    // exitCode is asked for later, so that the process's stdin ends without it.
              `    await scheduler.wait(1000);
              `    return `pid ${process.pid}, exit ${await process.exitCode}`;
              `  }
              `  async fetchPort(container) {
              `    container.start();
              `    const response = await container.getTcpPort(8080).fetch("http://container/");
              `    return response.status;
              `  }
              `  async tunnel(container) {
              `    container.start();
              `    const socket = container.getTcpPort(8080).connect("container:8080");
              `    const writer = socket.writable.getWriter();
              `    await writer.write(new TextEncoder().encode("ping"));
              `    await writer.close();
              `    return new Response(socket.readable).text();
              `  }
              `  async tunnelWriteAfterClose(container) {
              `    container.start();
              `    // Half-open, so that the readable ending does not close the writable, and the writes
              `    // below reach the connection the container closed.
              `    const socket =
              `        container.getTcpPort(8080).connect("container:8080", {allowHalfOpen: true});
              `    const writer = socket.writable.getWriter();
              `    await writer.write(new TextEncoder().encode("ping"));
              `    const downstream = await new Response(socket.readable).text();
              `    const writeMore = async () => {
              `      // A closed socket takes a write or two before the kernel learns of it.
              `      for (let i = 0; i < 100; i++) {
              `        await writer.write(new TextEncoder().encode("more"));
              `      }
              `    };
              `    return `${downstream}, then ${await settle(writeMore())}`;
              `  }
              `  async tunnelLarge(container) {
              `    container.start();
              `    const socket = container.getTcpPort(8080).connect("container:8080");
              `    const sent = new Uint8Array(1 << 20).map((_, i) => i % 251);
              `    const received = new Response(socket.readable).arrayBuffer();
              `    const writer = socket.writable.getWriter();
              `    await writer.write(sent);
              `    await writer.close();
              `    const echoed = new Uint8Array(await received);
              `    const same = echoed.length === sent.length && echoed.every((b, i) => b === sent[i]);
              `    return `${same ? "echoed" : "mismatch"} ${echoed.length}`;
              `  }
              `  async tunnelCanceledDownstream(container) {
              `    container.start();
              `    const socket =
              `        container.getTcpPort(8080).connect("container:8080", {allowHalfOpen: true});
              `    const reader = socket.readable.getReader();
              `    const {value} = await reader.read();
              `    await reader.cancel();
              `    // Half-open, the tunnel lasts until the Worker ends its side as well.
              `    await socket.writable.close();
              `    return new TextDecoder().decode(value);
              `  }
              `  async tunnelThenAbort(container) {
              `    container.start();
              `    const socket = container.getTcpPort(8080).connect("container:8080");
              `    const writer = socket.writable.getWriter();
              `    await writer.write(new TextEncoder().encode("ping"));
              `    this.ctx.abort(new Error("stopped"));
              `  }
              `  async twoTunnels(container) {
              `    container.start();
              `    const port = container.getTcpPort(8080);
              `    const a = port.connect("container:8080");
              `    const b = port.connect("container:8080");
              `    const writeA = a.writable.getWriter();
              `    const writeB = b.writable.getWriter();
              `    await writeA.write(new TextEncoder().encode("a"));
              `    await writeB.write(new TextEncoder().encode("b"));
              `    await writeA.close();
              `    const fromA = await new Response(a.readable).text();
              `    // The first tunnel's end leaves the second open.
              `    await writeB.write(new TextEncoder().encode("b"));
              `    await writeB.close();
              `    const fromB = await new Response(b.readable).text();
              `    return `${fromA} ${fromB}`;
              `  }
              `}
          )
        ],
        bindings = [(name = "ns", durableObjectNamespace = "Scenarios")],
        durableObjectNamespaces = [
          ( className = "Scenarios",
            uniqueKey = "scenarios",
            container = (imageName = "app"),
          ),
        ],
        durableObjectStorage = (inMemory = void),
        containerEngine = (localDocker = (
          socketPath = "docker-addr",
          containerEgressInterceptorImage = "interceptor",
        )),
      )
    ),
  ],
  sockets = [
    ( name = "main", address = "test-addr", service = "hello" ),
  ],
))CONFIG"_kj;

// A server on FAKE_DOCKER_CONFIG, running `scenario`. The server closes without the client's
// shutdown cleanup having run, so the test need not answer it.
struct FakeDockerTest {
  explicit FakeDockerTest(kj::StringPtr scenario): test(FAKE_DOCKER_CONFIG), docker(test) {
    test.server.allowExperimental();
    test.start();
    run(scenario);
  }

  // Runs `scenario` on a new connection, which becomes `conn`.
  void run(kj::StringPtr scenario) {
    conn = test.connect("test-addr");
    KJ_ASSERT_NONNULL(conn).sendHttpGet(kj::str("/", scenario));
  }

  // The scenario's result, `expected`.
  void expectResult(kj::StringPtr expected, kj::SourceLocation loc = {}) {
    auto response = docker.readMessage(KJ_ASSERT_NONNULL(conn).getStream(), loc);
    KJ_EXPECT_AT(response.line == "HTTP/1.1 200 OK", loc, response.line);
    KJ_EXPECT_AT(response.body == expected, loc, response.body, expected);
  }

  TestServer test;
  FakeDocker docker;
  kj::Maybe<TestStream> conn;
};

KJ_TEST(
    "Server: a container's start asks Docker in order, and wires the container to its sidecar") {
  FakeDockerTest t("startAndMonitor");
  t.docker.actorStarts();
  t.docker.start();
  // The sidecar sends the container's connections to the egress listener, whose port it is told,
  // and the container shares the sidecar's network.
  auto port = kj::str(t.docker.egressConfigs[0].slice(8).first(
      KJ_ASSERT_NONNULL(t.docker.egressConfigs[0].findFirst(',')) - 8));
  KJ_EXPECT(t.docker.sidecarCreate.contains(kj::str(R"("--http-egress-port",")", port, R"(")")),
      t.docker.sidecarCreate, port);
  KJ_EXPECT(t.docker.containerCreate.contains(R"("Image":"app")"), t.docker.containerCreate);
  KJ_EXPECT(t.docker.containerCreate.contains(
                kj::str(R"("NetworkMode":"container:)", t.docker.name, R"(-proxy")")),
      t.docker.containerCreate);
  t.docker.monitored().respond("200 OK", R"({"StatusCode":3})");
  t.expectResult("ok Error: Container exited with unexpected exit code: 3");
  t.docker.expectNoRequest();
}

KJ_TEST("Server: a container Docker restarts is running, and gets its sidecar back") {
  FakeDockerTest t("running");
  t.docker.actorStarts("restarting");
  // A container that outlived the last server keeps its sidecar, which is pointed at this
  // server's egress listener.
  t.docker.sidecarInspected();
  t.docker.receive("GET /networks/bridge HTTP/1.1").respond("200 OK", FakeDocker::BRIDGE);
  t.docker.sidecarConfigured(FakeDocker::PORT_ONLY_EGRESS_CONFIG);
  t.expectResult("ok ok true");
  auto monitor = t.docker.monitored();
  t.docker.expectNoRequest();
}

KJ_TEST("Server: an image alias is pulled if Docker lacks its image, and reported as the alias") {
  FakeDockerTest t("startAliasAndInspect");
  t.docker.actorStarts();
  t.docker.aliasInspected().respond("404 Not Found");
  t.docker
      .receive(kj::str("POST /images/create\\?fromImage=", FakeDocker::ALIASED_IMAGE, " HTTP/1.1"))
      .respond("200 OK");
  t.docker.receive(kj::str("GET /images/", FakeDocker::ALIASED_IMAGE, "/json HTTP/1.1"))
      .respond("200 OK", "{}");
  t.docker.containerStarts();
  // Docker reports the image by the name the container was created with.
  std::cmatch image;
  KJ_ASSERT(std::regex_search(t.docker.containerCreate.cStr(), image,
                std::regex(R"re("Image":"(docker\.io/library/node:[^"]+)")re")),
      t.docker.containerCreate);
  auto monitor = t.docker.monitored();
  t.docker.receive("GET /containers/{name}/json HTTP/1.1")
      .respond("200 OK",
          kj::str(R"({"State":{"Status":"running"},"Config":{"Image":")", image[1].str().c_str(),
              R"("}})"));
  t.expectResult("ok ok cloudflare/debian-trixie");
  t.docker.expectNoRequest();
}

KJ_TEST("Server: an image alias whose image Docker has is not pulled") {
  FakeDockerTest t("startAliasAndMonitor");
  t.docker.actorStarts();
  t.docker.aliasInspected().respond("200 OK", "{}");
  t.docker.containerStarts();
  t.docker.monitored().respond("200 OK", R"({"StatusCode":0})");
  t.expectResult("ok ok undefined");
  t.docker.expectNoRequest();
}

KJ_TEST("Server: a container whose image alias can't be pulled fails to start") {
  FakeDockerTest t("startAliasAndMonitor");
  t.docker.actorStarts();
  t.docker.aliasInspected().respond("404 Not Found");
  t.docker
      .receive(kj::str("POST /images/create\\?fromImage=", FakeDocker::ALIASED_IMAGE, " HTTP/1.1"))
      .respond("500 Internal Server Error", "no such host");
  // No container was created, so its removal finds none.
  t.docker.receive("DELETE /containers/{name}\\?force=true HTTP/1.1").respond("404 Not Found");
  t.expectResult("ok Error: Container failed to start");
  t.docker.expectNoRequest();
}

KJ_TEST("Server: a container whose image alias Docker lacks after its pull fails to start") {
  FakeDockerTest t("startAliasAndMonitor");
  t.docker.actorStarts();
  t.docker.aliasInspected().respond("404 Not Found");
  t.docker
      .receive(kj::str("POST /images/create\\?fromImage=", FakeDocker::ALIASED_IMAGE, " HTTP/1.1"))
      .respond("200 OK", R"({"error":"no such host"})");
  // Docker can report a pull's failure in the body of a 200, so the client looks for the image.
  t.docker.receive(kj::str("GET /images/", FakeDocker::ALIASED_IMAGE, "/json HTTP/1.1"))
      .respond("404 Not Found");
  // No container was created, so its removal finds none.
  t.docker.receive("DELETE /containers/{name}\\?force=true HTTP/1.1").respond("404 Not Found");
  t.expectResult("ok Error: Container failed to start");
  t.docker.expectNoRequest();
}

KJ_TEST("Server: a container's create retries while Docker still has the name") {
  FakeDockerTest t("startAndMonitor");
  t.docker.actorStarts();
  t.docker.sidecarStarts();
  t.docker.sidecarConfigured();
  t.docker.egressConfigUpdated();
  t.docker.receive("POST /containers/create\\?name={name} HTTP/1.1").respond("409 Conflict");
  t.docker.containerRemoved();
  t.docker.expectNoRequest("the retry waits 100 ms for Docker to release the name");
  t.test.wait(1);
  t.docker.containerStarts();
  t.docker.monitored().respond("200 OK", R"({"StatusCode":0})");
  t.expectResult("ok ok undefined");
  t.docker.expectNoRequest();
}

KJ_TEST("Server: a container's create gives up after three retries") {
  FakeDockerTest t("startAndMonitor");
  t.docker.actorStarts();
  t.docker.sidecarStarts();
  t.docker.sidecarConfigured();
  t.docker.egressConfigUpdated();
  t.docker.receive("POST /containers/create\\?name={name} HTTP/1.1").respond("409 Conflict");
  for (auto i KJ_UNUSED: kj::zeroTo(3)) {
    t.docker.containerRemoved();
    t.test.wait(1);
    t.docker.receive("POST /containers/create\\?name={name} HTTP/1.1").respond("409 Conflict");
  }
  // The failed start removes the container.
  t.docker.containerRemoved();
  t.expectResult("ok Error: Container failed to start");
  t.docker.expectNoRequest();
}

KJ_TEST("Server: a container Docker reports as already started fails to start") {
  FakeDockerTest t("startAndMonitor");
  t.docker.actorStarts();
  t.docker.sidecarStarts();
  t.docker.sidecarConfigured();
  t.docker.egressConfigUpdated();
  t.docker.receive("POST /containers/create\\?name={name} HTTP/1.1")
      .respond("201 Created", R"({"Id":"container"})");
  t.docker.receive("POST /containers/{name}/start HTTP/1.1").respond("304 Not Modified");
  t.docker.containerRemoved();
  t.expectResult("ok Error: Container failed to start");
  t.docker.expectNoRequest();
}

KJ_TEST("Server: a new sidecar gets its egress config again until it takes it") {
  FakeDockerTest t("startAndMonitor");
  t.docker.actorStarts();
  t.docker.sidecarStarts();
  // The sidecar's HTTP server may not be up yet: the config is sent again 200 ms later.
  auto refused = t.docker.receiveSidecar("PUT /egress HTTP/1.1");
  refused.respond("503 Service Unavailable", "starting");
  t.docker.expectClosed(refused);
  t.docker.expectNoSidecarRequest("the config is sent again only after a pause");
  t.test.wait(1);
  t.docker.sidecarConfigured();
  t.docker.egressConfigUpdated();
  t.docker.containerStarts();
  t.docker.monitored().respond("200 OK", R"({"StatusCode":0})");
  t.expectResult("ok ok undefined");
}

KJ_TEST("Server: a new sidecar that never takes its egress config fails the start") {
  FakeDockerTest t("startAndMonitor");
  t.docker.actorStarts();
  t.docker.sidecarStarts();
  // Each attempt gets 2 s, and the next comes 200 ms after it; the tenth's failure is the
  // start's, which the runtime logs. The attempts' requests stay unanswered, as a sidecar that
  // hangs leaves them.
  KJ_EXPECT_LOG(ERROR, "operation timed out");
  kj::Vector<FakeDocker::Request> attempts;
  for (auto i KJ_UNUSED: kj::zeroTo(10)) {
    attempts.add(t.docker.receiveSidecar("PUT /egress HTTP/1.1"));
    t.test.wait(3);
  }
  t.docker.expectNoSidecarRequest("ten attempts are all a sidecar gets");
  // No container was created, so its removal finds none.
  t.docker.receive("DELETE /containers/{name}\\?force=true HTTP/1.1").respond("404 Not Found");
  t.expectResult("ok Error: Container failed to start");
  t.docker.expectNoRequest();
}

KJ_TEST("Server: a destroyed container's sidecar serves the next start") {
  FakeDockerTest t("restartAfterDestroy");
  t.docker.actorStarts();
  t.docker.start();
  auto monitor = t.docker.monitored();
  t.docker.receive("GET /containers/{name}/json HTTP/1.1")
      .respond("200 OK", R"({"State":{"Status":"running"},"Config":{"Image":"app"}})");
  t.docker.containerRemoved();
  monitor.respond("200 OK", R"({"StatusCode":137})");
  // The next start only tells the sidecar the egress config, then creates the container.
  t.docker.egressConfigUpdated();
  t.docker.containerStarts();
  t.docker.monitored().respond("200 OK", R"({"StatusCode":0})");
  t.expectResult("ok ok Error: Container exited with unexpected exit code: 137; ok undefined");
  t.docker.expectNoRequest();
}

KJ_TEST("Server: destroy() cancels an in-flight start() and preserves its reason") {
  FakeDockerTest t("startAndMonitor");
  auto monitorConn = kj::mv(t.conn);
  t.docker.actorStarts();
  auto bridge = t.docker.receive("GET /networks/bridge HTTP/1.1");
  t.run("destroyWithReason");
  char c;
  KJ_EXPECT(t.docker.within(bridge.stream.getStream().tryRead(&c, 1, 1), "cancellation") == 0);
  // Canceling start() triggers its cleanup removal, then destroy() runs its own removal.
  t.docker.receive("DELETE /containers/{name}\\?force=true HTTP/1.1").respond("404 Not Found");
  t.docker.receive("DELETE /containers/{name}\\?force=true HTTP/1.1").respond("404 Not Found");
  t.expectResult("ok ok destroyed");
  t.conn = kj::mv(monitorConn);
  t.expectResult("ok Error: aborted");
  t.docker.expectNoRequest();
}

KJ_TEST("Server: a stopped actor's container is removed, then its sidecar") {
  FakeDockerTest t("abort");
  t.docker.actorStarts();
  t.expectResult("Error: Error: stopped");
  t.docker.containerRemoved();
  t.docker.receive("DELETE /containers/{name}-proxy\\?force=true HTTP/1.1")
      .respond("404 Not Found");
  t.docker.expectNoRequest();
}

KJ_TEST("Server: the next actor of a container cancels the last one's cleanup") {
  FakeDockerTest t("abort");
  t.docker.actorStarts();
  t.expectResult("Error: Error: stopped");
  auto removal = t.docker.receive("DELETE /containers/{name}\\?force=true HTTP/1.1");
  // The next actor's client cancels the removal rather than waiting for it, and asks whether
  // the container is running.
  t.run("running");
  t.docker.actorStarts();
  char c;
  KJ_EXPECT(t.docker.within(removal.stream.getStream().tryRead(&c, 1, 1), "cancellation") == 0);
  t.expectResult("ok ok false");
  t.docker.expectNoRequest("the cancelled cleanup does not go on to the sidecar");
}

KJ_TEST("Server: a monitored container whose wait fails rejects with Docker's answer") {
  FakeDockerTest t("startAndMonitor");
  t.docker.actorStarts();
  t.docker.start();
  t.docker.monitored().respond("500 Internal Server Error", "boom");
  t.expectResult("ok Error: Monitoring container failed with: 500 boom");
  t.docker.expectNoRequest();
}

KJ_TEST(
    "Server: a process without stdin sees it end, and its state is polled until Docker has it") {
  FakeDockerTest t("exec");
  t.docker.actorStarts();
  t.docker.start();
  auto monitor = t.docker.monitored();
  t.docker.receive("POST /containers/{name}/exec HTTP/1.1")
      .respond("201 Created", R"({"Id":"exec"})");
  auto attach = t.docker.receive("POST /exec/exec/start HTTP/1.1");
  attach.stream.send("HTTP/1.1 101 UPGRADED\r\nConnection: Upgrade\r\nUpgrade: tcp\r\n\r\n");
  // Docker may report the exec before it has spawned the process: exec() asks again.
  t.docker.receive("GET /exec/exec/json HTTP/1.1").respond("200 OK", R"({"Running":true,"Pid":0})");
  t.docker.expectNoRequest("exec() asks again only after a pause");
  t.test.wait(1);
  t.docker.receive("GET /exec/exec/json HTTP/1.1")
      .respond("200 OK", R"({"Running":true,"Pid":42})");
  // Without a stdin option, the process's stdin ends at once, before the Worker asks for its
  // exit code (a second later).
  char c;
  KJ_EXPECT(t.docker.within(attach.stream.getStream().tryRead(&c, 1, 1), "stdin's end") == 0);
  attach.stream.getStream().shutdownWrite();
  t.docker.expectNoRequest("nothing asks for the exit code yet");
  // Then the exit code waits for Docker, whose state may lag behind the stream's end.
  t.test.wait(1);
  t.docker.receive("GET /exec/exec/json HTTP/1.1")
      .respond("200 OK", R"({"Running":true,"Pid":42})");
  t.docker.expectNoRequest("the exit code is asked for again only after a pause");
  t.test.wait(1);
  t.docker.receive("GET /exec/exec/json HTTP/1.1")
      .respond("200 OK", R"({"Running":false,"Pid":42,"ExitCode":7})");
  t.expectResult("ok ok pid 42, exit 7");
  t.docker.expectNoRequest();
}

KJ_TEST("Server: a port the container does not listen on is a retryable disconnection") {
  FakeDockerTest t("fetchPort");
  t.docker.actorStarts();
  t.docker.start();
  auto monitor = t.docker.monitored();
  auto connect = t.docker.receiveSidecar("CONNECT 127.0.0.1:8080 HTTP/1.1");
  KJ_EXPECT(KJ_ASSERT_NONNULL(connect.header("X-Dst-Addr")) == "127.0.0.1:8080");
  connect.respond("400 Bad Request");
  t.expectResult("ok Error (retryable): Container is not listening to port 8080");
}

KJ_TEST("Server: a port the sidecar cannot reach fails with the sidecar's answer") {
  FakeDockerTest t("fetchPort");
  t.docker.actorStarts();
  t.docker.start();
  auto monitor = t.docker.monitored();
  t.docker.receiveSidecar("CONNECT 127.0.0.1:8080 HTTP/1.1").respond("502 Bad Gateway", "nope");
  t.expectResult(
      "ok Error: Connecting to container port through proxy-everything failed: [502] Bad Gateway "
      "nope");
}

KJ_TEST("Server: a port's tunnel carries each direction to its end") {
  FakeDockerTest t("tunnel");
  t.docker.actorStarts();
  t.docker.start();
  auto monitor = t.docker.monitored();
  auto connect = t.docker.receiveSidecar("CONNECT 127.0.0.1:8080 HTTP/1.1");
  connect.stream.send("HTTP/1.1 200 OK\r\n\r\n");
  auto& tunnel = connect.stream.getStream();
  // The Worker's close() reaches the container as the upstream's end.
  KJ_EXPECT(t.docker.within(tunnel.readAllText(), "upstream") == "ping");
  connect.stream.send("pong");
  tunnel.shutdownWrite();
  t.expectResult("ok ok pong");
}

KJ_TEST("Server: a write to a port's tunnel fails once the container has closed it") {
  FakeDockerTest t("tunnelWriteAfterClose");
  t.docker.actorStarts();
  t.docker.start();
  auto monitor = t.docker.monitored();
  {
    auto connect = t.docker.receiveSidecar("CONNECT 127.0.0.1:8080 HTTP/1.1");
    connect.stream.send("HTTP/1.1 200 OK\r\n\r\n");
    auto& tunnel = connect.stream.getStream();
    char buffer[4]{};
    KJ_EXPECT(t.docker.within(tunnel.tryRead(buffer, 4, 4), "upstream") == 4);
    KJ_EXPECT(kj::str(kj::arrayPtr(buffer)) == "ping");
    connect.stream.send("bye");
  }
  // The first write and the downstream arrive whole; only the writes after the close fail.
  t.expectResult("ok ok bye, then Error (retryable): Network connection lost.");
}

// Accepts the CONNECT of a tunnel to port 8080, which the container answers.
TestStream acceptTunnel(FakeDockerTest& t, kj::SourceLocation loc = {}) {
  auto connect = t.docker.receiveSidecar("CONNECT 127.0.0.1:8080 HTTP/1.1", loc);
  connect.stream.send("HTTP/1.1 200 OK\r\n\r\n");
  return kj::mv(connect.stream);
}

// Expects the runtime to close `tunnel`: the container reads its end.
void expectTunnelClosed(FakeDockerTest& t, TestStream& tunnel, kj::SourceLocation loc = {}) {
  char c;
  KJ_EXPECT_AT(
      t.docker.within(tunnel.getStream().tryRead(&c, 1, 1), "tunnel's close", loc) == 0, loc);
}

KJ_TEST("Server: a tunnel carries a megabyte each way, intact") {
  FakeDockerTest t("tunnelLarge");
  t.docker.actorStarts();
  t.docker.start();
  auto monitor = t.docker.monitored();
  auto tunnel = acceptTunnel(t);
  auto upstream = t.docker.within(tunnel.getStream().readAllBytes(), "upstream");
  KJ_ASSERT(upstream.size() == 1 << 20, upstream.size());
  for (auto i: kj::indices(upstream)) {
    KJ_ASSERT(upstream[i] == i % 251, i, upstream[i]);
  }
  t.docker.within(tunnel.getStream().write(upstream), "downstream");
  tunnel.getStream().shutdownWrite();
  t.expectResult("ok ok echoed 1048576");
}

KJ_TEST("Server: a tunnel whose downstream the Worker cancels ends with no error logged") {
  FakeDockerTest t("tunnelCanceledDownstream");
  t.docker.actorStarts();
  t.docker.start();
  auto monitor = t.docker.monitored();
  auto tunnel = acceptTunnel(t);
  tunnel.send("first");
  t.expectResult("ok ok first");
  KJ_EXPECT(t.docker.within(tunnel.getStream().readAllText(), "upstream's end") == "");
  // What the container sends after the cancellation has nowhere to go. Once the container ends
  // its side too, the pump closes the tunnel, and logs nothing: a Worker that stops reading is no
  // failure of the runtime.
  tunnel.send("more");
  tunnel.getStream().shutdownWrite();
  expectTunnelClosed(t, tunnel);
}

KJ_TEST("Server: an open tunnel closes when its actor is aborted") {
  FakeDockerTest t("tunnelThenAbort");
  t.docker.actorStarts();
  t.docker.start();
  auto monitor = t.docker.monitored();
  auto tunnel = acceptTunnel(t);
  char buffer[4]{};
  KJ_EXPECT(t.docker.within(tunnel.getStream().tryRead(buffer, 4, 4), "upstream") == 4);
  t.expectResult("Error: Error: stopped");
  t.docker.containerRemoved();
  t.docker.receive("DELETE /containers/{name}-proxy\\?force=true HTTP/1.1")
      .respond("404 Not Found");
  // The actor's port goes with it, and so does the pump.
  expectTunnelClosed(t, tunnel);
}

KJ_TEST("Server: two tunnels to one port end independently") {
  FakeDockerTest t("twoTunnels");
  t.docker.actorStarts();
  t.docker.start();
  auto monitor = t.docker.monitored();
  auto first = acceptTunnel(t);
  auto second = acceptTunnel(t);
  // The CONNECTs may arrive in either order; each tunnel's first byte says which it is.
  char c;
  KJ_ASSERT(t.docker.within(first.getStream().tryRead(&c, 1, 1), "first tunnel") == 1);
  TestStream* a = &first;
  TestStream* b = &second;
  if (c != 'a') std::swap(a, b);
  KJ_ASSERT(t.docker.within(b->getStream().tryRead(&c, 1, 1), "second tunnel") == 1);
  KJ_EXPECT(t.docker.within(a->getStream().readAllText(), "a's end") == "");
  a->send("A");
  a->getStream().shutdownWrite();
  KJ_EXPECT(t.docker.within(b->getStream().readAllText(), "b's end") == "b");
  b->send("B");
  b->getStream().shutdownWrite();
  t.expectResult("ok ok A B");
}

KJ_TEST("Server: a failed container start keeps the turn while it removes its container") {
  FakeDockerTest t("retriedStart");
  t.docker.actorStarts();
  // Each start fails on its snapshot's missing volume, then removes its container. monitor()
  // waits for the removal, so the start after it sends nothing while the removal runs.
  for (auto id: {"a"_kj, "b"_kj}) {
    t.docker
        .receive(kj::str(
            "GET /volumes/workerd-snap-00000000-0000-4000-8000-00000000000", id, " HTTP/1.1"))
        .respond("404 Not Found");
    auto removal = t.docker.receive("DELETE /containers/{name}\\?force=true HTTP/1.1");
    t.docker.expectNoRequest("a Docker request came while a failed start removed its container");
    removal.respond("204 No Content");
    auto wait = t.docker.receive("POST /containers/{name}/wait\\?condition=removed HTTP/1.1");
    t.docker.expectNoRequest("a Docker request came while a failed start removed its container");
    wait.respond("200 OK", R"({"StatusCode":0})");
  }
  t.expectResult("ok ok Error: Container failed to start; Error: Container failed to start");
  t.docker.expectNoRequest();
}

KJ_TEST("Server: call queue handler on service binding") {
  TestServer test(R"((
    services = [
      ( name = "service1",
        worker = (
          compatibilityDate = "2022-08-17",
          compatibilityFlags = ["service_binding_extra_handlers"],
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    let result = await env.service2.queue("queueName1", [
                `        {id: "1", timestamp: 12345, body: "my message", attempts: 1},
                `        {id: "msg2", timestamp: 23456, body: 22, attempts: 2},
                `    ]);
                `    return new Response(`queue outcome: ${result.outcome}, ackAll: ${result.ackAll}`);
                `  }
                `}
            )
          ],
          bindings = [(name = "service2", service = "service2")]
        )
      ),
      ( name = "service2",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    throw new Error("unimplemented");
                `  },
                `  async queue(event) {
                `    if (event.queue == "queueName1" &&
                `        event.messages.length == 2 &&
                `        event.messages[0].id == "1" &&
                `        event.messages[0].timestamp.getTime() == 12345 &&
                `        event.messages[0].body == "my message" &&
                `        event.messages[0].attempts == 1 &&
                `        event.messages[1].id == "msg2" &&
                `        event.messages[1].timestamp.getTime() == 23456 &&
                `        event.messages[1].body == 22 &&
                `        event.messages[1].attempts == 2) {
                `      event.ackAll();
                `      return;
                `    }
                `    throw new Error("messages didn't match expectations: " + JSON.stringify(event.messages));
                `  }
                `}
            )
          ]
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "service1"
      )
    ]
  ))"_kj);

  test.server.allowExperimental();
  test.start();
  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "queue outcome: ok, ackAll: true");
}

KJ_TEST("Server: Durable Objects (in memory)") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    let id = env.ns.idFromName(request.url)
                `    let actor = env.ns.get(id)
                `    return await actor.fetch(request)
                `  }
                `}
                `export class MyActorClass {
                `  constructor(state, env) {
                `    this.storage = state.storage;
                `    this.id = state.id;
                `    if (this.id.constructor.name != "DurableObjectId") {
                `      throw new Error("durable ID should be type DurableObjectId, " +
                `                      `got: ${this.id.constructor.name}`);
                `    }
                `    if (typeof this.id.name !== "string" || this.id.name.length === 0) {
                `      throw new Error("ctx.id.name should be a non-empty string for " +
                `                      `named DOs, got: ${JSON.stringify(this.id.name)}`);
                `    }
                `  }
                `  async fetch(request) {
                `    let count = (await this.storage.get("foo")) || 0;
                `    this.storage.put("foo", count + 1);
                `    return new Response(this.id + ": " + request.url + " " + count);
                `  }
                `}
            )
          ],
          bindings = [(name = "ns", durableObjectNamespace = "MyActorClass")],
          durableObjectNamespaces = [
            ( className = "MyActorClass",
              uniqueKey = "mykey",
            )
          ],
          durableObjectStorage = (inMemory = void)
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.start();
  auto conn = test.connect("test-addr");
  conn.httpGet200(
      "/", "59002eb8cf872e541722977a258a12d6a93bbe8192b502e1c0cb250aa91af234: http://foo/ 0");
  conn.httpGet200(
      "/", "59002eb8cf872e541722977a258a12d6a93bbe8192b502e1c0cb250aa91af234: http://foo/ 1");
  conn.httpGet200(
      "/", "59002eb8cf872e541722977a258a12d6a93bbe8192b502e1c0cb250aa91af234: http://foo/ 2");
  conn.httpGet200(
      "/bar", "02b496f65dd35cbac90e3e72dc5a398ee93926ea4a3821e26677082d2e6f9b79: http://foo/bar 0");
  conn.httpGet200(
      "/bar", "02b496f65dd35cbac90e3e72dc5a398ee93926ea4a3821e26677082d2e6f9b79: http://foo/bar 1");
  conn.httpGet200(
      "/", "59002eb8cf872e541722977a258a12d6a93bbe8192b502e1c0cb250aa91af234: http://foo/ 3");
  conn.httpGet200(
      "/bar", "02b496f65dd35cbac90e3e72dc5a398ee93926ea4a3821e26677082d2e6f9b79: http://foo/bar 2");
}

KJ_TEST("Server: Durable Objects keep ctx.id.name undefined for unique IDs") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    let actor = env.ns.get(env.ns.newUniqueId())
                `    return await actor.fetch(request)
                `  }
                `}
                `export class MyActorClass {
                `  constructor(state, env) {
                `    this.name = state.id.name;
                `  }
                `  async fetch(request) {
                `    return new Response(String(this.name));
                `  }
                `}
            )
          ],
          bindings = [(name = "ns", durableObjectNamespace = "MyActorClass")],
          durableObjectNamespaces = [
            ( className = "MyActorClass",
              uniqueKey = "mykey",
            )
          ],
          durableObjectStorage = (inMemory = void)
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.start();
  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "undefined");
}

KJ_TEST("Server: Durable Objects retain ctx.id.name for short names") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `const name = "retained-name-123"
                `export default {
                `  async fetch(request, env) {
                `    let actor = env.ns.get(env.ns.idFromName(name))
                `    return await actor.fetch(request)
                `  }
                `}
                `export class MyActorClass {
                `  constructor(state, env) {
                `    this.name = state.id.name;
                `  }
                `  async fetch(request) {
                `    return new Response(String(this.name));
                `  }
                `}
            )
          ],
          bindings = [(name = "ns", durableObjectNamespace = "MyActorClass")],
          durableObjectNamespaces = [
            ( className = "MyActorClass",
              uniqueKey = "mykey",
            )
          ],
          durableObjectStorage = (inMemory = void)
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.start();
  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "retained-name-123");
}

KJ_TEST("Server: Durable Objects drop ctx.id.name for long names") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    let actor = env.ns.get(env.ns.idFromName("a".repeat(1025)))
                `    return await actor.fetch(request)
                `  }
                `}
                `export class MyActorClass {
                `  constructor(state, env) {
                `    this.name = state.id.name;
                `  }
                `  async fetch(request) {
                `    return new Response(String(this.name));
                `  }
                `}
            )
          ],
          bindings = [(name = "ns", durableObjectNamespace = "MyActorClass")],
          durableObjectNamespaces = [
            ( className = "MyActorClass",
              uniqueKey = "mykey",
            )
          ],
          durableObjectStorage = (inMemory = void)
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.start();
  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "undefined");
}

KJ_TEST("Server: Simultaneous requests to a DO that hasn't started don't cause split brain") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2025-04-01",
          modules = [
            ( name = "main.js",
              esModule =
                `import {DurableObject} from "cloudflare:workers"
                `export default {
                `  async fetch(request, env) {
                `    let id = env.ns.idFromName(request.url)
                `    let actor = env.ns.get(id)
                `    let promise1 = actor.increment()
                `    let promise2 = actor.increment()
                `    let promise3 = actor.increment()
                `    return new Response(`${await promise1} ${await promise2} ${await promise3}`)
                `  }
                `}
                `export class Counter extends DurableObject {
                `  counter = 0;
                `  async increment() {
                `    return this.counter++;
                `  }
                `}
            )
          ],
          bindings = [(name = "ns", durableObjectNamespace = "Counter")],
          durableObjectNamespaces = [
            ( className = "Counter",
              uniqueKey = "mykey",
            )
          ],
          durableObjectStorage = (inMemory = void)
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.start();
  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "0 1 2");
}

KJ_TEST("Server: Broken DO stays broken until stub replaced") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2025-04-01",
          modules = [
            ( name = "main.js",
              esModule =
                `import {DurableObject} from "cloudflare:workers"
                `export default {
                `  async fetch(request, env) {
                `    let id = env.ns.idFromName(request.url)
                `    let actor = env.ns.get(id)
                `    let i1 = await actor.increment()
                `    try { await actor.abort() } catch {}
                `    try {
                `      let i2 = await actor.increment();
                `      throw new Error(`expected error from broken stub, got ${i2}`);
                `    } catch (err) {
                `      if (!err.message.includes("test abort reason")) {
                `        throw err
                `      }
                `    }
                `    actor = env.ns.get(id)
                `    let i3 = await actor.increment()
                `    return new Response(`${i1} ${i3}`)
                `  }
                `}
                `export class Counter extends DurableObject {
                `  counter = 0;
                `  async increment() {
                `    return this.counter++;
                `  }
                `  async abort() {
                `    this.ctx.abort(new Error("test abort reason"));
                `  }
                `}
            )
          ],
          bindings = [(name = "ns", durableObjectNamespace = "Counter")],
          durableObjectNamespaces = [
            ( className = "Counter",
              uniqueKey = "mykey",
            )
          ],
          durableObjectStorage = (inMemory = void)
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.start();

  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "0 0");
}

KJ_TEST("Server: Durable Objects (on disk)") {
  kj::StringPtr config = R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    let id = env.ns.idFromName(request.url)
                `    let actor = env.ns.get(id)
                `    return await actor.fetch(request)
                `  }
                `}
                `export class MyActorClass {
                `  constructor(state, env) {
                `    this.storage = state.storage;
                `    this.id = state.id;
                `    if (this.id.constructor.name != "DurableObjectId") {
                `      throw new Error("durable ID should be type DurableObjectId, " +
                `                      `got: ${this.id.constructor.name}`);
                `    }
                `  }
                `  async fetch(request) {
                `    let count = (await this.storage.get("foo")) || 0;
                `    this.storage.put("foo", count + 1);
                `    return new Response(this.id + ": " + request.url + " " + count);
                `  }
                `}
            )
          ],
          bindings = [(name = "ns", durableObjectNamespace = "MyActorClass")],
          durableObjectNamespaces = [
            ( className = "MyActorClass",
              uniqueKey = "mykey",
            )
          ],
          durableObjectStorage = (localDisk = "my-disk")
        )
      ),
      ( name = "my-disk",
        disk = (
          path = "../../var/do-storage",
          writable = true,
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj;

  // Create a directory outside of the test scope which we can use across multiple TestServers.
  auto dir = newSharedDirectory();

  {
    TestServer test(config);

    // Link our directory into the test filesystem.
    test.root.symlink(kj::Path({"var"_kj, "do-storage"_kj}), dir.path,
        kj::WriteMode::CREATE | kj::WriteMode::CREATE_PARENT);

    test.start();
    auto conn = test.connect("test-addr");
    conn.httpGet200(
        "/", "59002eb8cf872e541722977a258a12d6a93bbe8192b502e1c0cb250aa91af234: http://foo/ 0");
    conn.httpGet200(
        "/", "59002eb8cf872e541722977a258a12d6a93bbe8192b502e1c0cb250aa91af234: http://foo/ 1");
    conn.httpGet200(
        "/", "59002eb8cf872e541722977a258a12d6a93bbe8192b502e1c0cb250aa91af234: http://foo/ 2");
    conn.httpGet200("/bar",
        "02b496f65dd35cbac90e3e72dc5a398ee93926ea4a3821e26677082d2e6f9b79: http://foo/bar 0");
    conn.httpGet200("/bar",
        "02b496f65dd35cbac90e3e72dc5a398ee93926ea4a3821e26677082d2e6f9b79: http://foo/bar 1");
    conn.httpGet200(
        "/", "59002eb8cf872e541722977a258a12d6a93bbe8192b502e1c0cb250aa91af234: http://foo/ 3");
    conn.httpGet200("/bar",
        "02b496f65dd35cbac90e3e72dc5a398ee93926ea4a3821e26677082d2e6f9b79: http://foo/bar 2");

    // The storage directory contains .sqlite, .sqlite-wal and .sqlite-shm files for both
    // objects, plus the per-namespace metadata.sqlite (alarm scheduler) and its WAL and SHM
    // files. (The `-shm` files exist because this is a real disk directory; SQLite leaves shared
    // memory to the VFS, and the KJ-wrapping VFS over an in-memory directory kept none.)
    KJ_EXPECT(dir->openSubdir(kj::Path({"mykey"}))->listNames().size() == 9);
    KJ_EXPECT(dir->exists(kj::Path(
        {"mykey", "02b496f65dd35cbac90e3e72dc5a398ee93926ea4a3821e26677082d2e6f9b79.sqlite"})));
    KJ_EXPECT(dir->exists(kj::Path(
        {"mykey", "02b496f65dd35cbac90e3e72dc5a398ee93926ea4a3821e26677082d2e6f9b79.sqlite-wal"})));
    KJ_EXPECT(dir->exists(kj::Path(
        {"mykey", "59002eb8cf872e541722977a258a12d6a93bbe8192b502e1c0cb250aa91af234.sqlite"})));
    KJ_EXPECT(dir->exists(kj::Path(
        {"mykey", "59002eb8cf872e541722977a258a12d6a93bbe8192b502e1c0cb250aa91af234.sqlite-wal"})));
    KJ_EXPECT(dir->exists(kj::Path({"mykey", "metadata.sqlite"})));
    KJ_EXPECT(dir->exists(kj::Path({"mykey", "metadata.sqlite-wal"})));
  }

  // Having torn everything down, the WAL files should be gone.
  KJ_EXPECT(dir->openSubdir(kj::Path({"mykey"}))->listNames().size() == 3);
  KJ_EXPECT(dir->exists(kj::Path(
      {"mykey", "02b496f65dd35cbac90e3e72dc5a398ee93926ea4a3821e26677082d2e6f9b79.sqlite"})));
  KJ_EXPECT(dir->exists(kj::Path(
      {"mykey", "59002eb8cf872e541722977a258a12d6a93bbe8192b502e1c0cb250aa91af234.sqlite"})));

  // Let's start a new server and verify it can load the files from disk.
  {
    TestServer test(config);

    // Link our directory into the test filesystem.
    test.root.symlink(kj::Path({"var"_kj, "do-storage"_kj}), dir.path,
        kj::WriteMode::CREATE | kj::WriteMode::CREATE_PARENT);

    test.start();
    auto conn = test.connect("test-addr");
    conn.httpGet200(
        "/", "59002eb8cf872e541722977a258a12d6a93bbe8192b502e1c0cb250aa91af234: http://foo/ 4");
    conn.httpGet200(
        "/", "59002eb8cf872e541722977a258a12d6a93bbe8192b502e1c0cb250aa91af234: http://foo/ 5");
    conn.httpGet200("/bar",
        "02b496f65dd35cbac90e3e72dc5a398ee93926ea4a3821e26677082d2e6f9b79: http://foo/bar 3");
  }
}

KJ_TEST("Server: Durable Object alarm persistence (on disk)") {
  kj::StringPtr config = R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2024-01-01",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    let id = env.ns.idFromName("alarm-actor")
                `    let actor = env.ns.get(id)
                `    return await actor.fetch(request)
                `  }
                `}
                `export class MyActorClass {
                `  constructor(state, env) {
                `    this.storage = state.storage;
                `  }
                `  async fetch(request) {
                `    let url = new URL(request.url);
                `    if (url.pathname === "/set") {
                `      let time = parseInt(url.searchParams.get("t"));
                `      await this.storage.setAlarm(time);
                `      return new Response("alarm set to " + time);
                `    } else if (url.pathname === "/get") {
                `      let alarm = await this.storage.getAlarm();
                `      return new Response("alarm=" + alarm);
                `    } else {
                `      return new Response("unknown path", {status: 404});
                `    }
                `  }
                `  async alarm() {}
                `}
            )
          ],
          bindings = [(name = "ns", durableObjectNamespace = "MyActorClass")],
          durableObjectNamespaces = [
            ( className = "MyActorClass",
              uniqueKey = "alarmkey",
            )
          ],
          durableObjectStorage = (localDisk = "my-disk")
        )
      ),
      ( name = "my-disk",
        disk = (
          path = "../../var/do-storage",
          writable = true,
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj;

  auto dir = newSharedDirectory();

  // A far-future alarm time (won't fire during the test).
  kj::StringPtr alarmTime = "4102444800000";

  {
    TestServer test(config);
    test.root.symlink(kj::Path({"var"_kj, "do-storage"_kj}), dir.path,
        kj::WriteMode::CREATE | kj::WriteMode::CREATE_PARENT);

    test.start();
    auto conn = test.connect("test-addr");

    conn.httpGet200(kj::str("/set?t=", alarmTime), kj::str("alarm set to ", alarmTime));
    conn.httpGet200("/get", kj::str("alarm=", alarmTime));
  }

  // Verify metadata.sqlite exists on disk in the namespace directory.
  KJ_EXPECT(dir->exists(kj::Path({"alarmkey", "metadata.sqlite"})));

  // Start a new server and verify the alarm is still there.
  {
    TestServer test(config);
    test.root.symlink(kj::Path({"var"_kj, "do-storage"_kj}), dir.path,
        kj::WriteMode::CREATE | kj::WriteMode::CREATE_PARENT);

    test.start();
    auto conn = test.connect("test-addr");

    conn.httpGet200("/get", kj::str("alarm=", alarmTime));
  }
}

KJ_TEST("Server: alarm timeout with live facet channel") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2026-04-01",
          modules = [
            ( name = "main.js",
              esModule =
                `import { DurableObject } from "cloudflare:workers";
                `export default {
                `  async fetch(request, env, ctx) {
                `    let id = ctx.exports.Parent.idFromName("test");
                `    let actor = ctx.exports.Parent.get(id);
                `    if (new URL(request.url).pathname === "/start") {
                `      await actor.start();
                `      return new Response("started");
                `    }
                `    return new Response(await actor.status());
                `  }
                `}
                `export class Parent extends DurableObject {
                `  async start() {
                `    await this.ctx.storage.setAlarm(1);
                `  }
                `  async status() {
                `    return (await this.ctx.storage.get("alarmStarted")) || "not started";
                `  }
                `  async alarm() {
                `    await this.ctx.storage.put("alarmStarted", "started");
                `    let facet = this.ctx.facets.get("child",
                `        () => ({class: this.ctx.exports.Child}));
                `    await facet.ping();
                `    await new Promise(() => {});
                `  }
                `}
                `export class Child extends DurableObject {
                `  ping() { return "pong"; }
                `}
            )
          ],
          durableObjectNamespaces = [
            ( className = "Parent",
              uniqueKey = "parentkey",
              enableSql = true,
            )
          ],
          durableObjectStorage = (localDisk = "my-disk")
        )
      ),
      ( name = "my-disk",
        disk = (
          path = "../../do-storage",
          writable = true,
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.root->openSubdir(kj::Path({"do-storage"_kj}), kj::WriteMode::CREATE);
  test.server.allowExperimental();
  test.start();

  {
    auto conn = test.connect("test-addr");
    conn.httpGet200("/start", "started");
  }

  test.wait(15 * 60 + 1);

  auto conn = test.connect("test-addr");
  conn.httpGet200("/status", "started");
}

KJ_TEST("Server: Ephemeral Objects") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    let actor = env.ns.get(request.url)
                `    return await actor.fetch(request)
                `  }
                `}
                `export class MyActorClass {
                `  constructor(state, env) {
                `    if (state.storage) throw new Error("storage shouldn't be present");
                `    this.id = state.id;
                `    if (typeof this.id != "string") {
                `      throw new Error("ephemeral ID should be type string, " +
                `                      `got: ${this.id.constructor.name}`);
                `    }
                `    this.count = 0;
                `  }
                `  async fetch(request) {
                `    return new Response(this.id + ": " + request.url + " " + this.count++);
                `  }
                `}
            )
          ],
          bindings = [(name = "ns", durableObjectNamespace = "MyActorClass")],
          durableObjectNamespaces = [
            ( className = "MyActorClass",
              ephemeralLocal = void,
            )
          ],
          durableObjectStorage = (inMemory = void)
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.server.allowExperimental();
  test.start();
  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "http://foo/: http://foo/ 0");
  conn.httpGet200("/", "http://foo/: http://foo/ 1");
  conn.httpGet200("/", "http://foo/: http://foo/ 2");
  conn.httpGet200("/bar", "http://foo/bar: http://foo/bar 0");
  conn.httpGet200("/bar", "http://foo/bar: http://foo/bar 1");
  conn.httpGet200("/", "http://foo/: http://foo/ 3");
  conn.httpGet200("/bar", "http://foo/bar: http://foo/bar 2");
}

constexpr kj::StringPtr ON_HIBERNATE_CONFIG = R"((
  services = [
    (name = "main", worker = (
      compatibilityDate = "2026-01-01",
      compatibilityFlags = ["unsafe_module"],
      modules = [(name = "main.js", esModule =
        `import { DurableObject } from "cloudflare:workers";
        `import { onHibernate } from "cloudflare:durable-objects";
        `import unsafe from "workerd:unsafe";
        `let nextInstance = 0;
        `export class Actor extends DurableObject {
        `  instance = ++nextInstance;
        `  async fetch() {
        `    const checkpoint = await this.ctx.storage.get("checkpoint") ?? 0;
        `    return new Response(`${this.instance}:${checkpoint}`);
        `  }
        `  async [onHibernate](info) {
        `    const response = await this.env.GATE.fetch(
        `        `http://hook/${info.reason}/${Object.isFrozen(info)}`);
        `    await response.text();
        `    this.ctx.storage.put("checkpoint", this.instance);
        `  }
        `}
        `export default {
        `  async fetch(request, env) {
        `    const path = new URL(request.url).pathname;
        `    try {
        `      if (path === "/evict") {
        `        await unsafe.evict(env.NS.getByName("test"));
        `        return new Response("evicted");
        `      }
        `      if (path === "/abort") await unsafe.abortAllDurableObjects();
        `      return await env.NS.getByName("test").fetch(request);
        `    } catch (error) {
        `      return new Response("failed");
        `    }
        `  }
        `};
      )],
      bindings = [
        (name = "NS", durableObjectNamespace = "Actor"),
        (name = "GATE", service = "gate"),
      ],
      durableObjectNamespaces = [(className = "Actor", uniqueKey = "on-hibernate")],
      durableObjectStorage = (localDisk = "my-disk"),
    )),
    (name = "my-disk", disk = (path = "../../do-storage", writable = true)),
    (name = "gate", external = (address = "hook-addr")),
  ],
  sockets = [(name = "http", address = "test-addr", service = "main")],
))"_kj;

KJ_TEST("Server: onHibernate checkpoints before an idle actor's successor starts") {
  TestServer test(ON_HIBERNATE_CONFIG);
  test.root->openSubdir(kj::Path({"do-storage"_kj}), kj::WriteMode::CREATE);
  test.server.allowExperimental();
  test.start();
  test.connect("test-addr").httpGet200("/", "1:0");

  test.wait(10);
  auto hook = test.receiveSubrequest("hook-addr");
  hook.recvRegex("GET /inactive/true HTTP/1.1\n[\\s\\S]*\n\n");
  auto arrival = test.connect("test-addr");
  arrival.sendHttpGet("/");
  char c;
  KJ_EXPECT(!arrival.getStream().tryRead(&c, 1, 1).poll(test.ws));

  hook.send("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
  arrival.recvHttp200("2:1");
}

KJ_TEST("Server: onHibernate retirement survives a canceled eviction caller") {
  TestServer test(ON_HIBERNATE_CONFIG);
  test.root->openSubdir(kj::Path({"do-storage"_kj}), kj::WriteMode::CREATE);
  test.server.allowExperimental();
  test.start();
  test.connect("test-addr").httpGet200("/", "1:0");

  auto eviction = kj::heap(test.connect("test-addr"));
  eviction->sendHttpGet("/evict");
  auto hook = test.receiveSubrequest("hook-addr");
  hook.recvRegex("GET /inactive/true HTTP/1.1\n[\\s\\S]*\n\n");
  // Nothing else waits for the retirement when its only caller goes away.
  eviction = nullptr;
  test.wait(0);

  auto otherEviction = test.connect("test-addr");
  otherEviction.sendHttpGet("/evict");
  auto arrival = test.connect("test-addr");
  arrival.sendHttpGet("/");
  char c;
  KJ_EXPECT(!otherEviction.getStream().tryRead(&c, 1, 1).poll(test.ws));
  KJ_EXPECT(!arrival.getStream().tryRead(&c, 1, 1).poll(test.ws));

  hook.send("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
  otherEviction.recvHttp200("evicted");
  arrival.recvHttp200("2:1");
  KJ_EXPECT(!test.server.accept("hook-addr").poll(test.ws), "hook ran twice");
}

KJ_TEST("Server: a failed onHibernate retirement leaves the replacement actor in place") {
  TestServer test(ON_HIBERNATE_CONFIG);
  test.root->openSubdir(kj::Path({"do-storage"_kj}), kj::WriteMode::CREATE);
  test.server.allowExperimental();
  test.start();
  test.connect("test-addr").httpGet200("/", "1:0");

  test.wait(10);
  auto hook = test.receiveSubrequest("hook-addr");
  hook.recvRegex("GET /inactive/true HTTP/1.1\n[\\s\\S]*\n\n");
  // Keeps the retiring container alive once the abort removes it from the namespace.
  auto arrival = test.connect("test-addr");
  arrival.sendHttpGet("/");
  char c;
  KJ_EXPECT(!arrival.getStream().tryRead(&c, 1, 1).poll(test.ws));

  test.connect("test-addr").httpGet200("/abort", "2:0");
  arrival.recvHttp200("failed");
  test.connect("test-addr").httpGet200("/", "2:0");
}

KJ_TEST("Server: a tail worker gets the outcome of an onHibernate handler that runs out of time") {
  TestServer test(R"((
    services = [
      (name = "main", worker = (
        compatibilityDate = "2026-01-01",
        modules = [(name = "main.js", esModule =
          `import { DurableObject } from "cloudflare:workers";
          `import { onHibernate } from "cloudflare:durable-objects";
          `export class Actor extends DurableObject {
          `  fetch() {
          `    return new Response("OK");
          `  }
          `  async [onHibernate]() {
          `    await this.env.GATE.fetch("http://hook/");
          `  }
          `}
          `export default {
          `  fetch(request, env) {
          `    return env.NS.getByName("test").fetch(request);
          `  }
          `};
        )],
        bindings = [
          (name = "NS", durableObjectNamespace = "Actor"),
          (name = "GATE", service = "gate"),
        ],
        durableObjectNamespaces = [(className = "Actor", uniqueKey = "on-hibernate")],
        durableObjectStorage = (inMemory = void),
        tails = ["tail"],
      )),
      (name = "tail", worker = (
        compatibilityDate = "2026-01-01",
        modules = [(name = "main.js", esModule =
          `export default {
          `  async tail(traces, env) {
          `    for (const trace of traces.filter((trace) => trace.event.reason)) {
          `      await env.OUT.fetch(`http://tail/${trace.event.reason}/${trace.outcome}`);
          `    }
          `  }
          `};
        )],
        bindings = [(name = "OUT", service = "tail-out")],
      )),
      (name = "gate", external = (address = "hook-addr")),
      (name = "tail-out", external = (address = "tail-addr")),
    ],
    sockets = [(name = "http", address = "test-addr", service = "main")],
  ))"_kj);
  test.start();
  test.connect("test-addr").httpGet200("/", "OK");

  test.wait(10);
  // Never answered, so the handler runs until its budget is spent.
  auto hook = test.receiveSubrequest("hook-addr");
  hook.recvRegex("GET / HTTP/1.1\n[\\s\\S]*\n\n");
  test.wait(10);
  auto tail = test.receiveSubrequest("tail-addr");
  tail.recvRegex("GET /inactive/exceededWallTime HTTP/1.1\n[\\s\\S]*\n\n");
  tail.send("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
}

KJ_TEST("Server: a tail worker gets canceled when an onHibernate handler is aborted") {
  TestServer test(R"((
    services = [
      (name = "main", worker = (
        compatibilityDate = "2026-01-01",
        compatibilityFlags = ["unsafe_module"],
        modules = [(name = "main.js", esModule =
          `import { DurableObject } from "cloudflare:workers";
          `import { onHibernate } from "cloudflare:durable-objects";
          `import unsafe from "workerd:unsafe";
          `// Named "test" to also verify that a Durable Object class of that name is still traced.
          `export class test extends DurableObject {
          `  fetch() { return new Response("OK"); }
          `  async [onHibernate]() {
          `    await this.env.GATE.fetch("http://hook/");
          `  }
          `}
          `export default {
          `  async fetch(request, env) {
          `    if (new URL(request.url).pathname === "/abort") {
          `      await unsafe.abortAllDurableObjects();
          `      return new Response("aborted");
          `    }
          `    return env.NS.getByName("actor").fetch(request);
          `  }
          `};
        )],
        bindings = [
          (name = "NS", durableObjectNamespace = "test"),
          (name = "GATE", service = "gate"),
        ],
        durableObjectNamespaces = [(className = "test", uniqueKey = "on-hibernate-abort-tail")],
        durableObjectStorage = (inMemory = void),
        tails = ["tail"],
      )),
      (name = "tail", worker = (
        compatibilityDate = "2026-01-01",
        modules = [(name = "main.js", esModule =
          `export default {
          `  async tail(traces, env) {
          `    for (const trace of traces.filter((trace) => trace.event.reason)) {
          `      await env.OUT.fetch(`http://tail/${trace.event.reason}/${trace.outcome}`);
          `    }
          `  }
          `};
        )],
        bindings = [(name = "OUT", service = "tail-out")],
      )),
      (name = "gate", external = (address = "hook-addr")),
      (name = "tail-out", external = (address = "tail-addr")),
    ],
    sockets = [(name = "http", address = "test-addr", service = "main")],
  ))"_kj);
  test.server.allowExperimental();
  test.start();
  test.connect("test-addr").httpGet200("/", "OK");

  test.wait(10);
  auto hook = test.receiveSubrequest("hook-addr");
  hook.recvRegex("GET / HTTP/1.1\n[\\s\\S]*\n\n");
  test.connect("test-addr").httpGet200("/abort", "aborted");

  auto tail = test.receiveSubrequest("tail-addr");
  tail.recvRegex("GET /inactive/canceled HTTP/1.1\n[\\s\\S]*\n\n");
  tail.send("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
}

KJ_TEST("Server: a stub that onHibernate restores reaches the actor's next instance") {
  TestServer test(R"((
    services = [
      (name = "main", worker = (
        compatibilityDate = "2026-01-01",
        compatibilityFlags = ["allow_irrevocable_stub_storage"],
        modules = [(name = "main.js", esModule =
          `import { DurableObject, RpcTarget, restore } from "cloudflare:workers";
          `import { onHibernate } from "cloudflare:durable-objects";
          `let nextInstance = 0;
          `class Callback extends RpcTarget {
          `  constructor(instance, job) { super(); this.instance = instance; this.job = job; }
          `  done() { return `${this.instance}:${this.job}`; }
          `}
          `export class Actor extends DurableObject {
          `  instance = ++nextInstance;
          `  fetch() { return new Response("OK"); }
          `  [restore](params) { return new Callback(this.instance, params.job); }
          `  async [onHibernate]() {
          `    const callback = await this.ctx.restore({ job: "report" });
          `    await this.env.REGISTRY.getByName("registry").register(callback);
          `  }
          `}
          `export class Registry extends DurableObject {
          `  register(callback) { return this.ctx.storage.put("callback", callback); }
          `  async call() {
          `    const callback = await this.ctx.storage.get("callback");
          `    return callback ? await callback.done() : "none";
          `  }
          `}
          `export default {
          `  async fetch(request, env) {
          `    if (new URL(request.url).pathname === "/call") {
          `      return new Response(await env.REGISTRY.getByName("registry").call());
          `    }
          `    return env.NS.getByName("test").fetch(request);
          `  }
          `};
        )],
        bindings = [
          (name = "NS", durableObjectNamespace = "Actor"),
          (name = "REGISTRY", durableObjectNamespace = "Registry"),
        ],
        durableObjectNamespaces = [
          (className = "Actor", uniqueKey = "on-hibernate-restore"),
          (className = "Registry", uniqueKey = "on-hibernate-registry"),
        ],
        durableObjectStorage = (localDisk = "my-disk"),
      )),
      (name = "my-disk", disk = (path = "../../do-storage", writable = true)),
    ],
    sockets = [(name = "http", address = "test-addr", service = "main")],
  ))"_kj);
  test.root->openSubdir(kj::Path({"do-storage"_kj}), kj::WriteMode::CREATE);
  test.start();
  test.connect("test-addr").httpGet200("/", "OK");

  test.wait(10);
  // Waits for the retirement, then starts the next instance.
  test.connect("test-addr").httpGet200("/", "OK");
  test.connect("test-addr").httpGet200("/call", "2:report");
}

KJ_TEST("Server: onHibernate flushes ws.send() and ws.close() after storage writes") {
  TestServer test(R"((
    services = [
      (name = "main", worker = (
        compatibilityDate = "2026-01-01",
        modules = [(name = "main.js", esModule =
          `import { DurableObject } from "cloudflare:workers";
          `import { onHibernate } from "cloudflare:durable-objects";
          `let nextInstance = 0;
          `export class Actor extends DurableObject {
          `  instance = ++nextInstance;
          `  async fetch(request) {
          `    const path = new URL(request.url).pathname;
          `    if (path === "/ws-send" || path === "/ws-close") {
          `      const [client, server] = Object.values(new WebSocketPair());
          `      this.ctx.acceptWebSocket(server, [path.slice(1)]);
          `      return new Response(null, { status: 101, webSocket: client });
          `    }
          `    const checkpoint = await this.ctx.storage.get("checkpoint") ?? "none";
          `    return new Response(`${this.instance}:${checkpoint}`);
          `  }
          `  webSocketMessage(ws, message) {
          `    ws.send(`echo:${this.instance}:${message}`);
          `  }
          `  [onHibernate]() {
          `    this.ctx.storage.put("checkpoint", `saved-${this.instance}`);
          `    for (const ws of this.ctx.getWebSockets("ws-send")) {
          `      ws.send(`hibernating-${this.instance}`);
          `    }
          `    for (const ws of this.ctx.getWebSockets("ws-close")) {
          `      ws.send(`goodbye-${this.instance}`);
          `      ws.close(1000, "hibernating");
          `    }
          `  }
          `}
          `export default {
          `  fetch(request, env) {
          `    return env.NS.getByName("test").fetch(request);
          `  }
          `};
        )],
        bindings = [(name = "NS", durableObjectNamespace = "Actor")],
        durableObjectNamespaces = [(className = "Actor", uniqueKey = "on-hibernate-ws")],
        durableObjectStorage = (localDisk = "my-disk"),
      )),
      (name = "my-disk", disk = (path = "../../do-storage", writable = true)),
    ],
    sockets = [(name = "http", address = "test-addr", service = "main")],
  ))"_kj);
  test.root->openSubdir(kj::Path({"do-storage"_kj}), kj::WriteMode::CREATE);
  test.start();

  auto sendWs = test.connect("test-addr");
  sendWs.upgradeToWebSocket("/ws-send");

  auto closeWs = test.connect("test-addr");
  closeWs.upgradeToWebSocket("/ws-close");

  test.wait(10);

  sendWs.recvWebSocket("hibernating-1");
  closeWs.recvWebSocket("goodbye-1");
  closeWs.recvWebSocketClose(1000);

  // The non-closed WebSocket stayed hibernated and wakes a fresh instance when it sends a message.
  sendWs.send(kj::str("\x81\x04", "ping"_kj));
  sendWs.recvWebSocket("echo:2:ping");

  // Storage write from onHibernate was flushed and is visible to instance 2.
  test.connect("test-addr").httpGet200("/state", "2:saved-1");
}

KJ_TEST("Server: onHibernate gives up on a stalled WebSocket drain after its timeout") {
  TestServer test(R"((
    services = [
      (name = "main", worker = (
        compatibilityDate = "2026-01-01",
        modules = [(name = "main.js", esModule =
          `import { DurableObject } from "cloudflare:workers";
          `import { onHibernate } from "cloudflare:durable-objects";
          `let nextInstance = 0;
          `export class Actor extends DurableObject {
          `  instance = ++nextInstance;
          `  fetch() { return new Response(`${this.instance}`); }
          `  [onHibernate]() {
          `    // Sending to a WebSocketPair whose peer never accepts stalls pump() indefinitely.
          `    const [client, server] = Object.values(new WebSocketPair());
          `    this.stalledPeer = client;
          `    server.accept();
          `    server.send("stalled");
          `  }
          `}
          `export default {
          `  fetch(request, env) {
          `    return env.NS.getByName("test").fetch(request);
          `  }
          `};
        )],
        bindings = [(name = "NS", durableObjectNamespace = "Actor")],
        durableObjectNamespaces = [(className = "Actor", uniqueKey = "on-hibernate-ws-stall")],
        durableObjectStorage = (localDisk = "my-disk"),
      )),
      (name = "my-disk", disk = (path = "../../do-storage", writable = true)),
    ],
    sockets = [(name = "http", address = "test-addr", service = "main")],
  ))"_kj);
  test.root->openSubdir(kj::Path({"do-storage"_kj}), kj::WriteMode::CREATE);
  test.start();

  test.connect("test-addr").httpGet200("/", "1");

  // Idle timeout runs onHibernate, then flushAfterOnHibernate() waits up to 2s on the stalled pump.
  test.wait(10);
  KJ_EXPECT_LOG(WARNING, "onHibernate WebSocket drain exceeded its allowed time");
  test.wait(2);

  // The timeout is best-effort: hibernation finishes and the next request reaches a fresh instance.
  test.connect("test-addr").httpGet200("/", "2");
}

KJ_TEST("Server: aborted onHibernate drops queued ws.send()") {
  TestServer test(R"((
    services = [
      (name = "main", worker = (
        compatibilityDate = "2026-01-01",
        compatibilityFlags = ["unsafe_module"],
        modules = [(name = "main.js", esModule =
          `import { DurableObject } from "cloudflare:workers";
          `import { onHibernate } from "cloudflare:durable-objects";
          `import unsafe from "workerd:unsafe";
          `export class Actor extends DurableObject {
          `  async fetch(request) {
          `    const path = new URL(request.url).pathname;
          `    if (path === "/ws") {
          `      const [client, server] = Object.values(new WebSocketPair());
          `      this.ctx.acceptWebSocket(server);
          `      return new Response(null, { status: 101, webSocket: client });
          `    }
          `    return new Response(await this.ctx.storage.get("checkpoint") ?? "none");
          `  }
          `  [onHibernate]() {
          `    this.ctx.storage.put("checkpoint", "should-not-flush");
          `    for (const ws of this.ctx.getWebSockets()) {
          `      ws.send("should-not-deliver");
          `    }
          `    this.ctx.abort("boom");
          `  }
          `}
          `export default {
          `  async fetch(request, env) {
          `    const path = new URL(request.url).pathname;
          `    if (path === "/evict") {
          `      try {
          `        await unsafe.evict(env.NS.getByName("test"));
          `        return new Response("evicted");
          `      } catch {
          `        return new Response("aborted");
          `      }
          `    }
          `    return env.NS.getByName("test").fetch(request);
          `  }
          `};
        )],
        bindings = [(name = "NS", durableObjectNamespace = "Actor")],
        durableObjectNamespaces = [(className = "Actor", uniqueKey = "on-hibernate-ws-abort")],
        durableObjectStorage = (localDisk = "my-disk"),
      )),
      (name = "my-disk", disk = (path = "../../do-storage", writable = true)),
    ],
    sockets = [(name = "http", address = "test-addr", service = "main")],
  ))"_kj);
  test.root->openSubdir(kj::Path({"do-storage"_kj}), kj::WriteMode::CREATE);
  test.server.allowExperimental();
  test.start();

  auto wsConn = test.connect("test-addr");
  wsConn.upgradeToWebSocket("/ws");

  test.connect("test-addr").httpGet200("/evict", "aborted");
  KJ_EXPECT(wsConn.isEof());
  test.connect("test-addr").httpGet200("/state", "none");
}

KJ_TEST("Server: Durable Objects (ephemeral) eviction") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2023-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    let id = env.ns.idFromName("59002eb8cf872e541722977a258a12d6a93bbe8192b502e1c0cb250aa91af234");
                `    let obj = env.ns.get(id)
                `    if (request.url.endsWith("/setup")) {
                `      return await obj.fetch("http://example.com/setup");
                `    } else if (request.url.endsWith("/check")) {
                `      try {
                `        return await obj.fetch("http://example.com/check");
                `      } catch(e) {
                `        throw e;
                `      }
                `    } else if (request.url.endsWith("/checkEvicted")) {
                `      return await obj.fetch("http://example.com/checkEvicted");
                `    }
                `    return new Response("Invalid Route!")
                `  }
                `}
                `export class MyActorClass {
                `  constructor(state, env) {
                `    this.defaultMessage = false; // Set to true on first "setup" request
                `  }
                `  async fetch(request) {
                `    if (request.url.endsWith("/setup")) {
                `      // Request 1, set defaultMessage, will remain true as long as actor is live.
                `      this.defaultMessage = true;
                `      return new Response("OK");
                `    } else if (request.url.endsWith("/check")) {
                `      // Request 2, assert that actor is still in alive (defaultMessage is still true).
                `      if (this.defaultMessage) {
                `        // Actor is still alive and we did not re-run the constructor
                `        return new Response("OK");
                `      }
                `      throw new Error("Error: Actor was evicted!");
                `    } else if (request.url.endsWith("/checkEvicted")) {
                `      // Final request (3), check if the defaultMessage has been set to false,
                `      //  indicating the actor was evicted
                `      if (!this.defaultMessage) {
                `        // Actor was evicted and we re-ran the constructor!
                `        return new Response("OK");
                `      }
                `      throw new Error("Error: Actor was not evicted! We were still alive.");
                `    }
                `  }
                `}
            )
          ],
          bindings = [(name = "ns", durableObjectNamespace = "MyActorClass")],
          durableObjectNamespaces = [
            ( className = "MyActorClass",
              uniqueKey = "mykey",
            )
          ],
          durableObjectStorage = (inMemory = void)
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.start();
  auto conn = test.connect("test-addr");
  conn.httpGet200("/setup", "OK");
  conn.httpGet200("/check", "OK");

  // Force hibernation by waiting 10 seconds.
  test.wait(10);
  // Need a second connection because of 5 second HTTP timeout.
  auto connTwo = test.connect("test-addr");
  connTwo.httpGet200("/checkEvicted", "OK");
}

KJ_TEST("Server: Durable Objects (ephemeral) prevent eviction") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2023-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    let id = env.ns.idFromName("59002eb8cf872e541722977a258a12d6a93bbe8192b502e1c0cb250aa91af234");
                `    let obj = env.ns.get(id);
                `    if (request.url.endsWith("/setup")) {
                `      return await obj.fetch("http://example.com/setup");
                `    } else if (request.url.endsWith("/assertNotEvicted")) {
                `      try {
                `        return await obj.fetch("http://example.com/assertNotEvicted");
                `      } catch(e) {
                `        throw e;
                `      }
                `    }
                `    return new Response("Invalid Route!")
                `  }
                `}
                `export class MyActorClass {
                `  constructor(state, env) {
                `    this.defaultMessage = false; // Set to true on first "setup" request
                `  }
                `  async fetch(request) {
                `    if (request.url.endsWith("/setup")) {
                `      // Request 1, set defaultMessage, will remain true as long as actor is live.
                `      this.defaultMessage = true;
                `      return new Response("OK");
                `    } else if (request.url.endsWith("/assertNotEvicted")) {
                `      // Request 2, assert that actor is still in alive (defaultMessage is still true).
                `      if (this.defaultMessage) {
                `        // Actor is still alive and we did not re-run the constructor
                `        return new Response("OK");
                `      }
                `      throw new Error("Error: Actor was evicted!");
                `    }
                `  }
                `}
            )
          ],
          bindings = [(name = "ns", durableObjectNamespace = "MyActorClass")],
          durableObjectNamespaces = [
            ( className = "MyActorClass",
              uniqueKey = "mykey",
              preventEviction = true,
            )
          ],
          durableObjectStorage = (inMemory = void)
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.start();
  auto conn = test.connect("test-addr");
  conn.httpGet200("/setup", "OK");
  conn.httpGet200("/assertNotEvicted", "OK");

  // Attempt to force hibernation by waiting 10 seconds.
  test.wait(10);
  // Need a second connection because of 5 second HTTP timeout.
  auto connTwo = test.connect("test-addr");
  connTwo.httpGet200("/assertNotEvicted", "OK");
}

KJ_TEST("Server: Durable Object evictions when callback scheduled") {
  kj::StringPtr config = R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2023-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    let id = env.ns.idFromName("59002eb8cf872e541722977a258a12d6a93bbe8192b502e1c0cb250aa91af234");
                `    let obj = env.ns.get(id)
                `    return await obj.fetch(request.url);
                `  }
                `}
                `export class MyActorClass {
                `  constructor(state, env) {
                `    this.defaultMessage = false; // Set to true on first "setup" request
                `    this.storage = state.storage;
                `    this.count = 0;
                `  }
                `  async fetch(request) {
                `    if (request.url.endsWith("/15Seconds")) {
                `      // Schedule a callback to run in 15 seconds.
                `      // The DO should NOT be evicted by the inactivity timeout before this runs.
                `      this.defaultMessage = true;
                `      let id = setInterval(() => { clearInterval(id); }, 15000);
                `      return new Response("OK");
                `    } else if (request.url.endsWith("/20Seconds")) {
                `      // Schedule a callback to run every 20 seconds.
                `      // The DO should expire after 70 seconds.
                `      this.defaultMessage = true;
                `      this.count = 0;
                `      await this.storage.put("count", this.count);
                `      let id = setInterval(() => {
                `        // Increment number of times we ran this.
                `        this.count += 1;
                `        this.storage.put("count", this.count);
                `      }, 20000);
                `      return new Response("OK");
                `    } else if (request.url.endsWith("/assertActive")) {
                `      // Assert that actor is still in alive (defaultMessage is still true).
                `      if (this.defaultMessage) {
                `        // Actor is still alive and we did not re-run the constructor
                `        return new Response("OK");
                `      }
                `      throw new Error("Error: Actor was evicted!");
                `    } else if (request.url.endsWith("/assertEvicted")) {
                `      // Check if the defaultMessage has been set to false,
                `      // indicating the actor was evicted
                `      if (!this.defaultMessage) {
                `        // Actor was evicted and we re-ran the constructor!
                `        return new Response("OK");
                `      }
                `      throw new Error("Error: Actor was not evicted! We were still alive.");
                `    } else if (request.url.endsWith("/assertEvictedAndCount")) {
                `      // Check if the defaultMessage has been set to false,
                `      // indicating the actor was evicted
                `      if (!this.defaultMessage) {
                `        var count = await this.storage.get("count");
                `        if (!(4 < count && count < 8)) {
                `          // Something must have gone wrong. We have a 70 sec expiration,
                `          // and worst case is it takes ~140 seconds to evict. The callback runs
                `          // every 20 seconds, so it has to be evicted before the 8th callback.
                `          throw new Error(`Callback ran ${count} times, expected between 4 to 8!`);
                `        }
                `        // Actor was evicted and we had the right count!
                `        return new Response("OK");
                `      }
                `      throw new Error("Error: Actor was not evicted! We were still alive.");
                `    }
                `  }
                `}
            )
          ],
          bindings = [(name = "ns", durableObjectNamespace = "MyActorClass")],
          durableObjectNamespaces = [
            ( className = "MyActorClass",
              uniqueKey = "mykey",
            )
          ],
          durableObjectStorage = (localDisk = "my-disk")
        )
      ),
      ( name = "my-disk",
        disk = (
          path = "../../var/do-storage",
          writable = true,
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj;

  // Create a directory outside of the test scope which we can use across multiple TestServers.
  auto dir = newSharedDirectory();
  {
    TestServer test(config);
    // Link our directory into the test filesystem.
    test.root.symlink(kj::Path({"var"_kj, "do-storage"_kj}), dir.path,
        kj::WriteMode::CREATE | kj::WriteMode::CREATE_PARENT);

    test.start();
    auto conn = test.connect("test-addr");
    // Setup a callback that will run in 15 seconds.
    // This callback should prevent the DO from being evicted.
    conn.httpGet200("/15Seconds", "OK");

    // If we weren't waiting on anything, the DO would be evicted after 10 seconds,
    // however, it will actually be evicted in 25 seconds (15 seconds until setInterval is cleared +
    // 10 seconds for inactivity timer).

    test.wait(15);
    // The `setInterval()` will be cleared around now. Let's verify that we didn't get evicted.

    // Need a new connection because of 5 second HTTP timeout.
    auto connTwo = test.connect("test-addr");
    connTwo.httpGet200("/assertActive", "OK");

    // Force hibernation by waiting at least 10 seconds since we haven't scheduled any new work.
    test.wait(10);

    // Need a new connection because of 5 second HTTP timeout.
    auto connThree = test.connect("test-addr");
    connThree.httpGet200("/assertEvicted", "OK");

    // Now we know we aren't evicting DOs early if they have future work scheduled. Next, let's
    // ensure we ARE evicting DOs if there are no connected clients for 70 seconds.
    // Note that the `/20seconds` path calls setInterval to run every 20 seconds, and never clears.
    auto connFour = test.connect("test-addr");
    connFour.httpGet200("/20Seconds", "OK");
    // It's unlikely, but the worst case is the cleanupLoop checks just before the 70 sec expiration,
    // and has to wait another 70 seconds before trying to remove again. We'll wait for 142 seconds
    // to account for this.
    test.wait(142);

    auto connFive = test.connect("test-addr");
    connFive.httpGet200("/assertEvictedAndCount", "OK");
  }
}

KJ_TEST("Server: Durable Objects websocket") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2023-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    let id = env.ns.idFromName("59002eb8cf872e541722977a258a12d6a93bbe8192b502e1c0cb250aa91af234");
                `    let obj = env.ns.get(id)
                `    return await obj.fetch(request);
                `  }
                `}
                `
                `export class MyActorClass {
                `  constructor(state) {}
                `
                `  async fetch(request) {
                `    let pair = new WebSocketPair();
                `    let ws = pair[1]
                `    ws.accept();
                `
                `    ws.addEventListener("message", (m) => {
                `      ws.send(m.data);
                `    });
                `    ws.addEventListener("close", (c) => {
                `      ws.close(c.code, c.reason);
                `    });
                `
                `    return new Response(null, {status: 101, statusText: "Switching Protocols", webSocket: pair[0]});
                `  }
                `}
            )
          ],
          bindings = [(name = "ns", durableObjectNamespace = "MyActorClass")],
          durableObjectNamespaces = [
            ( className = "MyActorClass",
              uniqueKey = "mykey",
            )
          ],
          durableObjectStorage = (inMemory = void)
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.start();
  auto wsConn = test.connect("test-addr");
  wsConn.upgradeToWebSocket();
  constexpr kj::StringPtr expectedOne = "Hello"_kj;
  constexpr kj::StringPtr expectedTwo = "There"_kj;
  // \x81\x05 are part of the websocket frame.
  // \x81 is 10000001 -- leftmost bit implies this is the final frame, rightmost implies text data.
  // \x05 says the payload length is 5.
  wsConn.send(kj::str("\x81\x05", expectedOne));
  wsConn.send(kj::str("\x81\x05", expectedTwo));
  wsConn.recvWebSocket(expectedOne);
  wsConn.recvWebSocket(expectedTwo);

  // Force hibernation by waiting 10 seconds.
  test.wait(10);
  wsConn.send(kj::str("\x81\x05", expectedOne));
  wsConn.send(kj::str("\x81\x05", expectedTwo));
  wsConn.recvWebSocket(expectedOne);
  wsConn.recvWebSocket(expectedTwo);
}

KJ_TEST("Server: Durable Objects websocket hibernation") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2023-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    let id = env.ns.idFromName("59002eb8cf872e541722977a258a12d6a93bbe8192b502e1c0cb250aa91af234");
                `    let obj = env.ns.get(id)
                `
                `    // 1. Create a websocket (request 1)
                `    // 2. Use websocket once
                `    // 3. Let actor hibernate
                `    // 4. Wake actor by sending new request (request 2)
                `    //  - This confirms we get back hibernation manager.
                `    //    5. Use websocket once
                `    // 6. Let actor hibernate
                `    // 7. Wake actor by using websocket
                `    //  - This confirms we get back hibernation manager.
                `    //    8. Use websocket once
                `    try {
                `      return await obj.fetch(request);
                `    } catch (err) {
                `      if (request.url.endsWith("/abort")) {
                `        // expected
                `        return new Response("OK");
                `      } else {
                `        throw err;
                `      }
                `    }
                `  }
                `}
                `
                `export class MyActorClass {
                `  constructor(state) {
                `    this.state = state;
                `    // If reqCount is 0, then the actor's constructor has run.
                `    // This implies we're starting up, so either this is the first request or we were evicted.
                `    this.reqCount = 0;
                `  }
                `
                `  async fetch(request) {
                `    if (request.url.endsWith("/")) {
                `      // Request 1, accept a websocket.
                `      let pair = new WebSocketPair(true);
                `      let ws = pair[1];
                `      this.state.acceptWebSocket(ws);
                `
                `      this.reqCount += 1;
                `      if (this.reqCount != 1) {
                `        throw new Error(`Expected request count of 1 but got ${this.reqCount}`);
                `      }
                `      return new Response(null, {status: 101, statusText: "Switching Protocols", webSocket: pair[0]});
                `    } else if (request.url.endsWith("/wakeUpAndCheckWS")) {
                `      // Request 2, wake actor and check if WS available.
                `      let allWebsockets = this.state.getWebSockets();
                `      for (const ws of allWebsockets) {
                `        ws.send("Hello! Just woke up from a nap.");
                `      }
                `
                `      this.reqCount += 1;
                `      if (this.reqCount != 1) {
                `        throw new Error(`Expected request count of 1 but got ${this.reqCount}`);
                `      }
                `
                `      return new Response("OK");
                `    } else if (request.url.endsWith("/abort")) {
                `      this.state.abort("test abort message");
                `    }
                `    return new Error("Unknown path!");
                `  }
                `
                `  async webSocketMessage(ws, msg) {
                `    if (msg == "Regular message.") {
                `      ws.send("Regular response.");
                `    } else if (msg == "Confirm actor was evicted.") {
                `      // Called when waking from hibernation due to inbound websocket message.
                `      if (this.reqCount == 0) {
                `        ws.send("OK")
                `      } else {
                `        ws.send(`[ FAILURE ] - reqCount was ${this.reqCount} so actor wasn't evicted`);
                `      }
                `    }
                `  }
                `
                `  async webSocketClose(ws, code, reason, wasClean) {
                `    if (code == 1006) {
                `      if (reason != "WebSocket disconnected without sending Close frame.") {
                `        throw new Error(`Got abnormal closure with unexpected reason: ${reason}`);
                `      }
                `      if (wasClean) {
                `        throw new Error("Got abnormal closure but wasClean was true!");
                `      }
                `    } else if (code != 1234) {
                `      throw new Error(`Expected close code 1234, got ${code}`);
                `    } else if (reason != "OK") {
                `      throw new Error(`Expected close reason "OK", got ${reason}`);
                `    } else {
                `      ws.close(4321, "KO");
                `    }
                `  }
                `
                `  async webSocketError(ws, error) {
                `    console.log(`Encountered error: ${error}`);
                `    throw new Error(error);
                `  }
                `}

            )
          ],
          bindings = [(name = "ns", durableObjectNamespace = "MyActorClass")],
          durableObjectNamespaces = [
            ( className = "MyActorClass",
              uniqueKey = "mykey",
            )
          ],
          durableObjectStorage = (inMemory = void)
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.start();
  auto wsConn = test.connect("test-addr");
  wsConn.upgradeToWebSocket();
  // 1. Make hibernatable ws and use it.
  constexpr kj::StringPtr message = "Regular message."_kj;
  constexpr kj::StringPtr response = "Regular response."_kj;
  wsConn.send(kj::str("\x81\x10", message));
  wsConn.recvWebSocket(response);

  // 2. Hibernate
  test.wait(10);
  // 3. Use normal connection and read from ws.
  {
    auto conn = test.connect("test-addr");
    conn.httpGet200("/wakeUpAndCheckWS", "OK"_kj);
  }
  constexpr kj::StringPtr unpromptedResponse = "Hello! Just woke up from a nap."_kj;
  wsConn.recvWebSocket(unpromptedResponse);

  // 4. Hibernate again
  test.wait(10);

  // 5. Wake up by sending a message.
  constexpr kj::StringPtr confirmEviction = "Confirm actor was evicted."_kj;
  constexpr kj::StringPtr evicted = "OK"_kj;
  wsConn.send(kj::str("\x81\x1a", confirmEviction));
  wsConn.recvWebSocket(evicted);

  // 6. Hibernate again
  test.wait(10);

  // 7. Wake up the actor and have it abort itself. This should disconnect the WebSocket, even
  // though the WebSocket itself is still hibernated.
  KJ_EXPECT_LOG(INFO, "Error: test abort message");
  KJ_EXPECT_LOG(INFO, "other end of WebSocketPipe was destroyed");
  {
    auto conn = test.connect("test-addr");
    conn.httpGet200("/abort", "OK"_kj);
  }

  KJ_EXPECT(wsConn.isEof());
}

KJ_TEST("Server: Durable Objects websocket close() persists across hibernations") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2023-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    let id = env.ns.idFromName("closed-across-hibernation");
                `    return await env.ns.get(id).fetch(request);
                `  }
                `}
                `
                `export class MyActorClass {
                `  constructor(state) {
                `    this.state = state;
                `    // Counts requests served by this instance. A count of 1 on a later request
                `    // shows the actor was evicted and constructed again in between.
                `    this.reqCount = 0;
                `  }
                `
                `  async fetch(request) {
                `    this.reqCount += 1;
                `    if (request.url.endsWith("/")) {
                `      let pair = new WebSocketPair();
                `      this.state.acceptWebSocket(pair[1]);
                `      return new Response(null, {status: 101, webSocket: pair[0]});
                `    }
                `
                `    let [ws] = this.state.getWebSockets();
                `    if (request.url.endsWith("/close")) {
                `      ws.close(1000, "closed by DO");
                `    }
                `    let sendThrew = false;
                `    try { ws.send("sent after close"); } catch (e) { sendThrew = true; }
                `    return new Response(
                `        `readyState=${ws.readyState} sendThrew=${sendThrew} reqCount=${this.reqCount}`);
                `  }
                `}
            )
          ],
          bindings = [(name = "ns", durableObjectNamespace = "MyActorClass")],
          durableObjectNamespaces = [
            ( className = "MyActorClass",
              uniqueKey = "mykey",
            )
          ],
          durableObjectStorage = (inMemory = void)
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.start();
  auto wsConn = test.connect("test-addr");
  wsConn.upgradeToWebSocket();

  // The actor closes the WebSocket. The client reads the Close frame but never sends one back, so
  // the WebSocket stays CLOSING.
  {
    auto conn = test.connect("test-addr");
    conn.httpGet200("/close", "readyState=2 sendThrew=true reqCount=2");
  }
  wsConn.recvWebSocketClose(1000);

  // Force hibernation by waiting 10 seconds.
  test.wait(10);
  {
    auto conn = test.connect("test-addr");
    conn.httpGet200("/state", "readyState=2 sendThrew=true reqCount=1");
  }

  // Force hibernation again. This one saves the state that the previous wake-up restored.
  test.wait(10);
  {
    auto conn = test.connect("test-addr");
    conn.httpGet200("/state", "readyState=2 sendThrew=true reqCount=1");
  }
}

KJ_TEST("Server: Durable Objects websocket constructor throws after send") {
  // This is a regression test for a memory-safety bug. It should be run under ASAN.
  TestServer test(R"((
    services = [(
      name = "main",
      worker = (
        compatibilityDate = "2026-07-01",
        modules = [(
          name = "main.js",
          esModule =
            `export default {
            `  fetch(request, env) {
            `    return env.ns.getByName("repro").fetch(request);
            `  }
            `};
            `
            `export class VulnerableActor {
            `  constructor(ctx) {
            `    this.ctx = ctx;
            `    const sockets = ctx.getWebSockets();
            `    if (sockets.length > 0) {
            `      sockets[0].send("pending");
            `      throw new Error("constructor failed after send");
            `    }
            `  }
            `
            `  fetch() {
            `    const [client, server] = Object.values(new WebSocketPair());
            `    this.ctx.acceptWebSocket(server);
            `    return new Response(null, {status: 101, webSocket: client});
            `  }
            `}
        )],
        bindings = [(name = "ns", durableObjectNamespace = "VulnerableActor")],
        durableObjectNamespaces = [(
          className = "VulnerableActor",
          uniqueKey = "repro-key",
        )],
        durableObjectStorage = (inMemory = void),
      ),
    )],
    sockets = [(name = "main", address = "test-addr", service = "main")],
  ))"_kj);

  test.start();
  auto wsConn = test.connect("test-addr");
  wsConn.upgradeToWebSocket();

  // Force hibernation by waiting 10 seconds.
  test.wait(10);

  // Send a close event. The event reconstructs an actor whose constructor starts a send pump and then throws.
  // Before the fix, `ws.send` inside `LegacyWebSocketAdapter::pump` was called on the freed
  // `kj::WebSocket& ws`, which caused a UAF.
  wsConn.send(kj::str("\x88\x02\x03\xe8"));
  // Wait for a pump loop to finish.
  test.wait(1);
  // Nothing was sent from the DO, ws is closed now.
  KJ_ASSERT(wsConn.isEof());
}

KJ_TEST("Server: Durable Objects websocket constructor blockConcurrencyWhile throws after send") {
  // Calling `blockConcurrencyWhile()` from the constructor lets us do two things:
  // 1. Make the websocket suspend on send before we throw an exception.
  // 2. Observe the "normal" behavior when `LegacyWebSocketAdapter::pump` is canceled after `ctx.abort()`.
  // This test showcases that the only situation in which `ws` can be freed during the pump loop is when
  // we throw from the constructor.
  TestServer test(R"((
    services = [(
      name = "main",
      worker = (
        compatibilityDate = "2026-07-01",
        modules = [(
          name = "main.js",
          esModule =
            `export default {
            `  fetch(request, env) {
            `    return env.ns.getByName("repro").fetch(request);
            `  }
            `};
            `
            `export class VulnerableActor {
            `  constructor(ctx) {
            `    this.ctx = ctx;
            `    const sockets = ctx.getWebSockets();
            `    if (sockets.length > 0) {
            `      ctx.blockConcurrencyWhile(async () => {
            `        sockets[0].send("pending");
            `        // we use fetch to yield from JS to IO event loop
            `        const resp = await fetch("http://subhost/foo");
            `        const text = await resp.text();
            `        // at that moment we expect `sockets[0]` to suspend on `ws.send`
            `        // in `LegacyWebSocketAdapter::pump` loop, because we haven't read from this websocket yet
            `        throw new Error("constructor failed after send");
            `      });
            `    }
            `  }
            `
            `  fetch() {
            `    const [client, server] = Object.values(new WebSocketPair());
            `    this.ctx.acceptWebSocket(server);
            `    return new Response(null, {status: 101, webSocket: client});
            `  }
            `}
        )],
        bindings = [(name = "ns", durableObjectNamespace = "VulnerableActor")],
        durableObjectNamespaces = [(
          className = "VulnerableActor",
          uniqueKey = "repro-key",
        )],
        durableObjectStorage = (inMemory = void),
      ),
    )],
    sockets = [(name = "main", address = "test-addr", service = "main")],
  ))"_kj);

  test.start();
  auto wsConn = test.connect("test-addr");
  wsConn.upgradeToWebSocket();

  // Force hibernation by waiting 10 seconds.
  test.wait(10);

  // Send a close event. The event reconstructs an actor whose constructor enters a `blockConcurrencyWhile` block,
  // starts a send pump and then throws.
  wsConn.send(kj::str("\x88\x02\x03\xe8"));

  // The reconstructed actor's constructor makes an outbound fetch to yield from JS to IO event loop,
  // we need wait for it.
  auto subreq = test.receiveInternetSubrequest("subhost");
  subreq.recv(R"(
    GET /foo HTTP/1.1
    Host: subhost

  )"_blockquote);
  subreq.send(R"(
    HTTP/1.1 200 OK
    Content-Length: 11

    hello world
  )"_blockquote);

  // The only way I can find to check that the `LegacyWebSocketAdapter::pump` was canceled is to
  // assert on the disconnection exception that gets logged when the WebSocketPipe is torn down:
  //   exception = kj/compat/http.c++:4362: disconnected: other end of WebSocketPipe was destroyed
  KJ_EXPECT_LOG(INFO, "other end of WebSocketPipe was destroyed");

  // Wait for a pump loop to finish.
  test.wait(1);
  // The pump's first frame is in the connection's buffer before the pump is canceled, so it
  // reaches the client ahead of the close. (kj's in-memory pipe holds a write back until it is
  // read, and would cancel it with the pump.)
  wsConn.recvWebSocket("pending");
  // Nothing else was sent from the DO, ws is closed now.
  KJ_ASSERT(wsConn.isEof());
}

KJ_TEST("Server: tail workers") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2024-11-01",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(req, env, ctx) {
                `    console.log("foo", "bar");
                `    console.log("baz");
                `    return new Response("OK");
                `  }
                `}
            )
          ],
          tails = ["tail", "tail2"],
        )
      ),
      ( name = "tail",
        worker = (
          compatibilityDate = "2024-11-01",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async tail(req, env, ctx) {
                `    await fetch("http://tail", {
                `      method: "POST",
                `      body: JSON.stringify(req[0].logs.map(log => log.message))
                `    });
                `  }
                `}
            )
          ],
        )
      ),
      ( name = "tail2",
        worker = (
          compatibilityDate = "2024-11-01",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async tail(req, env, ctx) {
                `    await fetch("http://tail2/" + req[0].logs.length);
                `  }
                `}
            )
          ],
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.start();
  auto conn = test.connect("test-addr");
  conn.sendHttpGet("/");
  conn.recvHttp200("OK");

  auto subreq = test.receiveInternetSubrequest("tail");
  subreq.recv(R"(
    POST / HTTP/1.1
    Content-Length: 23
    Host: tail
    Content-Type: text/plain;charset=UTF-8

    [["foo","bar"],["baz"]])"_blockquote);

  auto subreq2 = test.receiveInternetSubrequest("tail2");
  subreq2.recv(R"(
    GET /2 HTTP/1.1
    Host: tail2

    )"_blockquote);

  subreq.send(R"(
    HTTP/1.1 200 OK
    Content-Length: 0

  )"_blockquote);

  subreq2.send(R"(
    HTTP/1.1 200 OK
    Content-Length: 0

  )"_blockquote);
}

KJ_TEST("Server: tail workers turned off") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2024-11-01",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(req, env, ctx) {
                `    return new Response("OK");
                `  }
                `}
            )
          ],
          tails = ["tail"],
          streamingTails = ["tail"],
        )
      ),
      ( name = "tail",
        worker = (
          compatibilityDate = "2024-11-01",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async tail(req, env, ctx) {
                `    await fetch("http://tail");
                `  },
                `  tailStream(event, env, ctx) {
                `    ctx.waitUntil(fetch("http://tail"));
                `    return {};
                `  }
                `}
            )
          ],
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.server.disableTailWorkers();
  test.start();
  auto conn = test.connect("test-addr");
  conn.sendHttpGet("/");
  conn.recvHttp200("OK");

  // Give a tail worker, which runs after the response, time to run.
  test.wait(1);
  KJ_EXPECT(!test.server.accept("tail").poll(test.ws), "a tail worker ran");
}

KJ_TEST("Server: tail workers turned off for a dynamic worker") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2025-01-01",
          compatibilityFlags = ["enable_ctx_exports", "experimental"],
          modules = [
            ( name = "main.js",
              esModule =
                `import {WorkerEntrypoint} from "cloudflare:workers";
                `export class Tail extends WorkerEntrypoint {
                `  async tail(events) {
                `    await fetch("http://tail");
                `  }
                `}
                `export default {
                `  async fetch(req, env, ctx) {
                `    let worker = env.LOADER.get("dynamic", () => ({
                `      compatibilityDate: "2025-01-01",
                `      mainModule: "main.js",
                `      modules: {
                `        "main.js": "export default { fetch() { return new Response('OK'); } }",
                `      },
                `      tails: [ctx.exports.Tail({})],
                `    }));
                `    return worker.getEntrypoint().fetch(req);
                `  }
                `}
            )
          ],
          bindings = [( name = "LOADER", workerLoader = () )],
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.server.allowExperimental();
  test.server.disableTailWorkers();
  test.start();
  auto conn = test.connect("test-addr");
  conn.sendHttpGet("/");
  conn.recvHttp200("OK");

  // Give a tail worker, which runs after the response, time to run.
  test.wait(1);
  KJ_EXPECT(!test.server.accept("tail").poll(test.ws), "a tail worker ran");
}

KJ_TEST("Server: tail workers turned off are still looked up") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2024-11-01",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  fetch(req, env, ctx) { return new Response("OK"); }
                `}
            )
          ],
          tails = ["missing"],
        )
      ),
    ]
  ))"_kj);

  test.server.disableTailWorkers();
  test.expectErrors(R"(
    Worker "hello"'s tails refers to a service "missing", but no such service is defined.
  )"_blockquote);
}

// =======================================================================================
// Cluster deployments

KJ_TEST("Server: a deployment's broken service fails its requests without stopping the instance") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2024-11-01",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(req, env) {
                `    try {
                `      await env.DEP.fetch("http://dep/");
                `      return new Response("reached");
                `    } catch (e) {
                `      return new Response(e.message);
                `    }
                `  }
                `}
            )
          ],
          bindings = [ ( name = "DEP", service = "dep" ) ],
          tails = ["dep"],
        )
      ),
      ( name = "dep",
        worker = (
          compatibilityDate = "2024-11-01",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  fetch() { return new Response("dep"); },
                `  tail() {},
                `}
            )
          ],
          bindings = [ ( name = "X", service = "nope" ) ],
        )
      ),
    ],
    sockets = [
      ( name = "main", address = "test-addr", service = "hello" ),
      ( name = "dep", address = "dep-addr", service = "dep" ),
    ]
  ))"_kj);

  test.server.allowExperimental();
  test.server.addDeploymentService("d", "dep");
  test.startWithErrors(R"(
    deployment "d": Worker "dep"'s binding "X" refers to a service "nope", but no such service is defined.
    deployment "d": service "dep" cannot handle requests because of the errors above.
  )"_blockquote);

  // The instance's service answers, without its tail, and its binding to the broken service
  // fails.
  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "Service cannot handle requests because its config is invalid.");

  KJ_EXPECT_LOG(ERROR, "Service cannot handle requests because its config is invalid.");
  auto depConn = test.connect("dep-addr");
  depConn.sendHttpGet("/");
  depConn.recv(R"(
    HTTP/1.1 500 Internal Server Error
    Connection: close
    Content-Length: 21

    Internal Server Error)"_blockquote);
}

KJ_TEST("Server: undefined service references from the instance are deployment references") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2024-11-01",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(req, env) {
                `    let results = [];
                `    for (let binding of [env.SKIPPED, env.UNKNOWN]) {
                `      try {
                `        await binding.fetch("http://x/");
                `        results.push("reached");
                `      } catch (e) {
                `        results.push(e.message);
                `      }
                `    }
                `    return new Response(results.join(" | "));
                `  }
                `}
            )
          ],
          bindings = [
            ( name = "SKIPPED", service = "lost" ),
            ( name = "UNKNOWN", service = "nowhere" ),
          ],
          accessBindingService = (name = "dep", entrypoint = "Nope"),
          tails = ["lost", "nowhere"],
        )
      ),
      ( name = "dep",
        worker = (
          compatibilityDate = "2024-11-01",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  fetch() { return new Response("dep"); }
                `}
            )
          ],
        )
      ),
    ],
    sockets = [
      ( name = "main", address = "test-addr", service = "hello" ),
      ( name = "other", address = "other-addr", service = "elsewhere" ),
    ]
  ))"_kj);

  test.server.allowExperimental();
  test.server.addDeploymentService("d", "dep");
  test.server.addSkippedDeploymentService("gone", "lost");
  test.startWithErrors(R"(
    deployment "gone": Worker "hello"'s binding "SKIPPED" refers to a service "lost", but no such service is defined. "lost" is defined by this deployment, which was skipped.
    cluster: Worker "hello"'s binding "UNKNOWN" refers to a service "nowhere", but no such service is defined. Neither the instance's config nor a deployment defines "nowhere".
    deployment "d": Worker "hello"'s accessBindingService refers to service "dep" with a named entrypoint "Nope", but "dep" has no such named entrypoint. "dep" is defined by this deployment.
    deployment "gone": Worker "hello"'s tails refers to a service "lost", but no such service is defined. "lost" is defined by this deployment, which was skipped.
    cluster: Worker "hello"'s tails refers to a service "nowhere", but no such service is defined. Neither the instance's config nor a deployment defines "nowhere".
    cluster: Socket "other" refers to a service "elsewhere", but no such service is defined. Neither the instance's config nor a deployment defines "elsewhere".
  )"_blockquote);

  auto conn = test.connect("test-addr");
  conn.httpGet200("/",
      "Service cannot handle requests because its config is invalid. | "
      "Service cannot handle requests because its config is invalid.");
}

KJ_TEST("Server: a deployment service's warnings are attributed to its deployment") {
  TestServer test(R"((
    services = [
      ( name = "dep",
        worker = (
          compatibilityDate = "2022-08-17",
          compatibilityFlags = ["global_navigator"],
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  fetch() { return new Response("dep"); }
                `}
            )
          ],
        )
      ),
    ],
    sockets = [ ( name = "main", address = "test-addr", service = "dep" ) ]
  ))"_kj);

  test.server.allowExperimental();
  test.server.addDeploymentService("d", "dep");
  test.expectWarnings(
      "deployment \"d\": service dep: The compatibility flag global_navigator became the default "
      "as of 2022-03-21 so does not need to be specified anymore.\n"_kj);
  test.start();
  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "dep");
}

// =======================================================================================
// Test OTLP export through configured services

KJ_TEST("Server: OTLP collector must exist") {
  TestServer test(R"((tracing = (otlp = "missing")))"_kj);
  test.expectErrors(R"(
    tracing.otlp refers to a service "missing", but no such service is defined.
  )"_blockquote);
}

KJ_TEST("Server: OTLP exports dynamic workers and excludes every collector entrypoint") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2025-01-01",
          modules = [(name = "main.js", esModule =
            `export default {
            `  async fetch(req, env) {
            `    const worker = env.LOADER.get("dynamic", () => ({
            `      compatibilityDate: "2025-01-01",
            `      mainModule: "main.js",
            `      modules: {
            `        "main.js": "export default { async fetch(req, env, ctx) { return ctx.tracing.enterSpan('dynamic-operation', async () => new Response('OK')); } }",
            `      },
            `    }));
            `    return worker.getEntrypoint().fetch(req);
            `  }
            `}
          )],
          bindings = [(name = "LOADER", workerLoader = ())],
        )
      ),
      ( name = "collector",
        worker = (
          compatibilityDate = "2025-01-01",
          modules = [(name = "main.js", esModule =
            `import {WorkerEntrypoint} from "cloudflare:workers";
            `let count = 0;
            `let dynamic = false;
            `export class Sink extends WorkerEntrypoint {
            `  async fetch(req) {
            `    if (new URL(req.url).pathname !== "/v1/traces" ||
            `        req.headers.get("content-type") !== "application/x-protobuf") {
            `      throw new Error("invalid OTLP request");
            `    }
            `    const body = new TextDecoder().decode(await req.arrayBuffer());
            `    dynamic ||= body.includes("dynamic-operation");
            `    if (++count > 2) throw new Error("collector was traced recursively");
            `    return new Response(null, {status: 204});
            `  }
            `}
            `export default {
            `  fetch() { return new Response(count + ":" + dynamic); }
            `}
          )],
        )
      ),
    ],
    tracing = (otlp = (name = "collector", entrypoint = "Sink")),
    sockets = [
      (name = "main", address = "test-addr", service = "hello"),
      (name = "stats", address = "stats-addr", service = "collector"),
    ],
  ))"_kj);

  test.server.allowExperimental();
  test.useUniqueEntropy();
  test.start();
  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "OK");
  test.wait(1);

  auto stats = test.connect("stats-addr");
  stats.httpGet200("/", "2:true");
  test.wait(1);
  stats.httpGet200("/", "2:true");
}

KJ_TEST("Server: OTLP shares export concurrency and drains queued requests across workers") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2025-01-01",
          modules = [(name = "main.js", esModule =
            `export default {
            `  fetch(req, env, ctx) {
            `    const name = "export-" + new URL(req.url).pathname.slice(1);
            `    return ctx.tracing.enterSpan(name, () => new Response("OK"));
            `  }
            `}
          )],
        )
      ),
      ( name = "other",
        worker = (
          compatibilityDate = "2025-01-01",
          modules = [(name = "main.js", esModule =
            `export default {
            `  fetch(req, env, ctx) {
            `    const name = "export-" + new URL(req.url).pathname.slice(1);
            `    return ctx.tracing.enterSpan(name, () => new Response("OK"));
            `  }
            `}
          )],
        )
      ),
      ( name = "collector",
        worker = (
          compatibilityDate = "2025-01-01",
          modules = [(name = "main.js", esModule =
            `let hold = true;
            `const queued = new Set();
            `export default {
            `  async fetch(req) {
            `    if (req.method === "POST") {
            `      const body = await req.arrayBuffer();
            `      const text = new TextDecoder().decode(body);
            `      for (const [name] of text.matchAll(/export-queued-\d+/g)) queued.add(name);
            `      if (hold) await fetch("http://gate");
            `      return new Response(null, {status: 204});
            `    }
            `    if (new URL(req.url).pathname === "/release") {
            `      hold = false;
            `      return new Response("OK");
            `    }
            `    return new Response(String(queued.size));
            `  }
            `}
          )],
        )
      ),
    ],
    tracing = (otlp = "collector"),
    sockets = [
      (name = "main", address = "test-addr", service = "hello"),
      (name = "other", address = "other-addr", service = "other"),
      (name = "stats", address = "stats-addr", service = "collector"),
    ],
  ))"_kj);

  test.useUniqueEntropy();
  test.start();
  auto conn = test.connect("test-addr");
  auto other = test.connect("other-addr");
  kj::Vector<TestStream> held;
  for (auto i: kj::zeroTo(16)) {
    (i % 2 == 0 ? conn : other).httpGet200(kj::str("/active-", i), "OK");
    held.add(test.receiveInternetSubrequest("gate"));
  }

  // Both workers still complete invocations while the shared collector is stalled.
  for (auto i: kj::zeroTo(2)) {
    (i % 2 == 0 ? conn : other).httpGet200(kj::str("/queued-", i), "OK");
  }
  auto extra = test.server.accept("gate");
  KJ_EXPECT(!extra.poll(test.ws), "more than 16 exports reached the collector");

  auto stats = test.connect("stats-addr");
  stats.httpGet200("/release", "OK");
  held[0].send("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
  test.wait(1);
  stats.httpGet200("/stats", "2");

  conn.httpGet200("/queued-2", "OK");
  test.wait(1);
  stats.httpGet200("/stats", "3");
  for (uint i = 1; i < held.size(); ++i) {
    held[i].send("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
  }
  test.wait(1);
}

KJ_TEST("Server: OTLP timeouts cover response bodies and release concurrency slots") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2025-01-01",
          modules = [(name = "main.js", esModule =
            `export default { fetch() { return new Response("OK"); } }
          )],
        )
      ),
      (name = "collector", external = (address = "collector-addr")),
    ],
    tracing = (otlp = "collector"),
    sockets = [(name = "main", address = "test-addr", service = "hello")],
  ))"_kj);

  test.start();
  auto conn = test.connect("test-addr");
  kj::HttpHeaderTable headerTable;
  kj::Vector<TestStream> held;
  for (uint i = 0; i < 16; ++i) {
    conn.httpGet200("/", "OK");
    auto collector = test.receiveSubrequest("collector-addr");
    auto input = kj::newHttpInputStream(collector.getStream(), headerTable);
    auto request = input->readRequest().wait(test.ws);
    KJ_EXPECT(request.body->readAllBytes().wait(test.ws).size() > 0);
    held.add(kj::mv(collector));
  }
  // One response supplies headers but never finishes its body; the others never send headers.
  held[0].send("HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\n");
  conn.httpGet200("/queued", "OK");
  auto pending = test.server.accept("collector-addr");
  test.wait(9);
  KJ_EXPECT(!pending.poll(test.ws), "a concurrency slot was released before the timeout");
  KJ_EXPECT(!held[0].isEof());
  {
    class TimeoutLogs final: public kj::ExceptionCallback {
     public:
      uint count = 0;
      void logMessage(kj::LogSeverity severity,
          const char* file,
          int line,
          int contextDepth,
          kj::String&& text) override {
        if (severity == kj::LogSeverity::ERROR &&
            text.contains("error exporting spans to the OTLP collector") &&
            text.contains("operation timed out")) {
          ++count;
          return;
        }
        kj::ExceptionCallback::logMessage(severity, file, line, contextDepth, kj::mv(text));
      }
    } logs;
    test.wait(1);
    KJ_EXPECT(logs.count == 16);
  }
  for (auto& collector: held) {
    KJ_EXPECT(collector.isEof(), "timed-out export was not canceled");
  }
  KJ_ASSERT(pending.poll(test.ws), "queued export did not start after timeouts");
  TestStream recovered(test.ws, pending.wait(test.ws));
  auto input = kj::newHttpInputStream(recovered.getStream(), headerTable);
  auto request = input->readRequest().wait(test.ws);
  KJ_EXPECT(request.body->readAllBytes().wait(test.ws).size() > 0);
  recovered.send("HTTP/1.1 204 No Content\r\nContent-Length: 0\r\n\r\n");
  test.wait(10);
  KJ_EXPECT(!test.server.accept("collector-addr").poll(test.ws), "failed exports were retried");
}

KJ_TEST("Server: OTLP shutdown cancels active and queued collector requests") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2025-01-01",
          modules = [(name = "main.js", esModule =
            `export default { fetch() { return new Response("OK"); } }
          )],
        )
      ),
      (name = "collector", external = (address = "collector-addr")),
    ],
    tracing = (otlp = "collector"),
    sockets = [(name = "main", address = "test-addr", service = "hello")],
  ))"_kj);

  test.start();
  auto conn = test.connect("test-addr");
  for (uint i = 0; i < 17; ++i) {
    conn.httpGet200("/", "OK");
  }
  auto pending = test.server.accept("collector-addr");
  KJ_ASSERT(pending.poll(test.ws), "no export reached the collector");
  auto collector = pending.wait(test.ws);
  kj::HttpHeaderTable headerTable;
  auto input = kj::newHttpInputStream(*collector, headerTable);
  auto request = input->readRequest().wait(test.ws);
  KJ_EXPECT(request.method == kj::HttpMethod::POST);
  KJ_EXPECT(request.url == "/v1/traces"_kj);
  KJ_EXPECT(request.body->readAllBytes().wait(test.ws).size() > 0);

  // Close while all 16 slots are occupied and another request is queued. The fixture checks
  // that cancellation releases every service and its factory, without logging an export error.
  test.runTask = kj::none;
  test.server.close().wait(test.ws);
}

// =======================================================================================
// Test HttpOptions on receive

KJ_TEST("Server: serve proxy requests") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          serviceWorkerScript =
              `addEventListener("fetch", event => {
              `  event.respondWith(new Response("Hello: " + event.request.url + "\n"));
              `})
        )
      )
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello",
        http = (style = proxy)
      )
    ]
  ))"_kj);

  test.start();

  auto conn = test.connect("test-addr");

  // Send a proxy-style request. No `Host:` header!
  conn.send(R"(
    GET http://foo/bar HTTP/1.1

  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 200 OK
    Content-Length: 22
    Content-Type: text/plain;charset=UTF-8

    Hello: http://foo/bar
  )"_blockquote);
}

KJ_TEST("Server: forwardedProtoHeader") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          serviceWorkerScript =
              `addEventListener("fetch", event => {
              `  event.respondWith(new Response("Hello: " + event.request.url + "\n"));
              `})
        )
      )
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello",
        http = (forwardedProtoHeader = "Test-Proto")
      )
    ]
  ))"_kj);

  test.start();

  auto conn = test.connect("test-addr");

  // Send a request with a forwarded proto header.
  conn.send(R"(
    GET /bar HTTP/1.1
    Host: foo
    tEsT-pRoTo: baz

  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 200 OK
    Content-Length: 21
    Content-Type: text/plain;charset=UTF-8

    Hello: baz://foo/bar
  )"_blockquote);

  // Send a request without one.
  conn.send(R"(
    GET /bar HTTP/1.1
    Host: foo

  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 200 OK
    Content-Length: 22
    Content-Type: text/plain;charset=UTF-8

    Hello: http://foo/bar
  )"_blockquote);
}

KJ_TEST("Server: cfBlobHeader") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          serviceWorkerScript =
              `addEventListener("fetch", event => {
              `  if (event.request.cf) {
              `    event.respondWith(new Response("cf.foo = " + event.request.cf.foo + "\n"));
              `  } else {
              `    event.respondWith(new Response("cf is null\n"));
              `  }
              `})
        )
      )
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello",
        http = (cfBlobHeader = "CF-Blob")
      )
    ]
  ))"_kj);

  test.start();

  auto conn = test.connect("test-addr");

  // Send a request with a CF blob.
  conn.send(R"(
    GET / HTTP/1.1
    Host: bar
    cF-bLoB: {"foo": "hello"}

  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 200 OK
    Content-Length: 15
    Content-Type: text/plain;charset=UTF-8

    cf.foo = hello
  )"_blockquote);

  // Send a request without one
  conn.send(R"(
    GET / HTTP/1.1
    Host: bar

  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 200 OK
    Content-Length: 11
    Content-Type: text/plain;charset=UTF-8

    cf is null
  )"_blockquote);
}

KJ_TEST("Server: inject headers on incoming request/response") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          serviceWorkerScript =
              `addEventListener("fetch", event => {
              `  let text = [...event.request.headers]
              `      .map(([k,v]) => { return `${k}: ${v}\n` }).join("");
              `  event.respondWith(new Response(text));
              `})
        )
      )
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello",
        http = (
          injectRequestHeaders = [
            (name = "Foo", value = "oof"),
            (name = "Bar", value = "rab"),
          ],
          injectResponseHeaders = [
            (name = "Baz", value = "zab"),
            (name = "Qux", value = "xuq"),
          ]
        )
      )
    ]
  ))"_kj);

  test.start();

  auto conn = test.connect("test-addr");

  // Send a request, check headers.
  conn.send(R"(
    GET / HTTP/1.1
    Host: example.com

  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 200 OK
    Content-Length: 36
    Content-Type: text/plain;charset=UTF-8
    Baz: zab
    Qux: xuq

    bar: rab
    foo: oof
    host: example.com
  )"_blockquote);
}

KJ_TEST("Server: drain incoming HTTP connections") {
  TestServer test(singleWorker(R"((
    compatibilityDate = "2022-08-17",
    serviceWorkerScript =
        `addEventListener("fetch", event => {
        `  event.respondWith(new Response("hello"));
        `})
  ))"_kj));

  auto paf = kj::newPromiseAndFulfiller<void>();

  test.start(kj::mv(paf.promise));

  auto conn = test.connect("test-addr");
  auto conn2 = test.connect("test-addr");

  // Send a request on each connection, get a response.
  conn.httpGet200("/", "hello");
  conn2.httpGet200("/", "hello");

  // Send a partial request on conn2.
  conn2.send("GET");

  // No EOF yet.
  KJ_EXPECT(!conn.isEof());
  KJ_EXPECT(!conn2.isEof());

  // Drain the server.
  paf.fulfiller->fulfill();

  // Now we get EOF on conn.
  KJ_EXPECT(conn.isEof());

  // But conn2 is still open.
  KJ_EXPECT(!conn2.isEof());

  // New connections shouldn't be accepted at this point.
  KJ_EXPECT(test.connectHangs("test-addr"));

  // Finish the request on conn2.
  conn2.send(" / HTTP/1.1\nHost: foo\n\n");

  // We receive a response with Connection: close
  conn2.recv(R"(
    HTTP/1.1 200 OK
    Connection: close
    Content-Length: 5
    Content-Type: text/plain;charset=UTF-8

    hello)"_blockquote);

  // And then the connection is, in fact, closed.
  KJ_EXPECT(conn2.isEof());
}

// A worker that answers "hello" on "test-addr", served with `shutdownDelayMs` set to `delayMs`.
kj::String helloWithShutdownDelay(kj::StringPtr delayMs) {
  return kj::str(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          serviceWorkerScript =
              `addEventListener("fetch", event => {
              `  event.respondWith(new Response("hello"));
              `})
        )
      )
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ],
    shutdownDelayMs = )"_kj,
      delayMs, R"(
  ))"_kj);
}

KJ_TEST("Server: the shutdown delay serves on after the drain signal, then drains") {
  TestServer test(helloWithShutdownDelay("20000"));
  test.start();

  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "hello");

  test.server.drain();

  // Until the delay ends, open connections and new ones are served as before.
  conn.httpGet200("/", "hello");
  KJ_EXPECT(!conn.isEof());
  test.wait(19);
  conn.httpGet200("/", "hello");
  auto conn2 = test.connect("test-addr");
  conn2.httpGet200("/", "hello");
  conn2.send("GET");

  // Then the server drains: idle connections close, the one with a request in progress finishes
  // it, and new ones are not accepted.
  test.wait(1);
  KJ_EXPECT(conn.isEof());
  KJ_EXPECT(!conn2.isEof());
  KJ_EXPECT(test.connectHangs("test-addr"));
  conn2.send(" / HTTP/1.1\nHost: foo\n\n");
  conn2.recv(R"(
    HTTP/1.1 200 OK
    Connection: close
    Content-Length: 5
    Content-Type: text/plain;charset=UTF-8

    hello)"_blockquote);
  KJ_EXPECT(conn2.isEof());
}

KJ_TEST("Server: a second drain signal cuts the shutdown delay short") {
  TestServer test(helloWithShutdownDelay("1000000"));
  test.start();

  auto conn = test.connect("test-addr");
  auto conn2 = test.connect("test-addr");
  test.server.drain();
  conn.httpGet200("/", "hello");
  conn2.httpGet200("/", "hello");
  conn2.send("GET");
  KJ_EXPECT(!conn.isEof());

  test.server.drain();
  KJ_EXPECT(conn.isEof());
  KJ_EXPECT(!conn2.isEof());
  KJ_EXPECT(test.connectHangs("test-addr"));
  conn2.send(" / HTTP/1.1\nHost: foo\n\n");
  conn2.recv(R"(
    HTTP/1.1 200 OK
    Connection: close
    Content-Length: 5
    Content-Type: text/plain;charset=UTF-8

    hello)"_blockquote);
  KJ_EXPECT(conn2.isEof());
}

KJ_TEST("Server: a drain signal sent before the server serves drains it at once") {
  TestServer test(helloWithShutdownDelay("20000"));
  // `run()` creates the server, which starts once the promise is polled: the signal is pending
  // as it starts, as a SIGTERM that arrives while the process starts is.
  auto run = test.server.run(v8System, *test.config);
  test.server.drain();

  // With no connections to finish, the run ends without the timer advancing.
  KJ_EXPECT(run.poll(test.ws));
  run.wait(test.ws);
}

KJ_TEST("Server: mocked internet refuses outbound UDP") {
  TestServer test(R"((
    services = [
      (name = "worker", worker = (
        compatibilityDate = "2026-01-01",
        compatibilityFlags = ["udp_egress"],
        globalOutbound = "network",
        modules = [(name = "worker.js", esModule =
          `import { connect } from 'cloudflare:sockets';
          `export default {
          `  async fetch() {
          `    const socket = connect({ hostname: '127.0.0.1', port: 9 }, { protocol: 'udp' });
          `    const closed = socket.closed.then(() => 'closed', error => error.message);
          `    const opened = await socket.opened.then(() => 'opened', error => error.message);
          `    // Release a mistakenly opened socket too, so a failing regression does not leak it.
          `    await socket.close().catch(() => {});
          `    return new Response(JSON.stringify([opened, await closed]));
          `  }
          `};
        )]
      )),
      (name = "network", network = (allow = ["local"]))
    ],
    sockets = [(name = "main", address = "test-addr", service = "worker")]
  ))"_kj);

  test.server.allowExperimental();
  test.start();
  auto conn = test.connect("test-addr");
  conn.sendHttpGet("/");
  conn.recvHttp200(
      "[\"UDP is unavailable on the mocked network.\",\"UDP is unavailable on the mocked network.\"]");
}

// =======================================================================================
// Test alternate service types
//
// We're going to stop using JavaScript here because it's not really helping. We can directly
// connect a socket to a non-Worker service.

KJ_TEST("Server: network outbound with allow/deny") {
  TestServer test(R"((
    services = [
      (name = "hello", network = (allow = ["10.0.0.0/8", "192.168.0.0/16"],
                                  deny = ["10.1.0.0/16", "192.168.1.0/24"]))
    ],
    sockets = [
      (name = "main", address = "test-addr", service = "hello")
    ]
  ))"_kj);

  test.start();

  auto conn = test.connect("test-addr");

  conn.sendHttpGet("/path");

  {
    auto subreq = test.receiveSubrequest(
        "foo", {"10.0.0.0/8", "192.168.0.0/16"}, {"10.1.0.0/16", "192.168.1.0/24"});
    subreq.recv(R"(
      GET /path HTTP/1.1
      Host: foo

    )"_blockquote);
    subreq.send(R"(
      HTTP/1.1 200 OK
      Content-Length: 2
      Content-Type: text/plain;charset=UTF-8

      OK)"_blockquote);
  }

  conn.recvHttp200("OK");
}

KJ_TEST("Server: external server") {
  TestServer test(R"((
    services = [
      (name = "hello", external = "ext-addr")
    ],
    sockets = [
      (name = "main", address = "test-addr", service = "hello")
    ]
  ))"_kj);

  test.start();

  auto conn = test.connect("test-addr");

  conn.sendHttpGet("/path");

  {
    auto subreq = test.receiveSubrequest("ext-addr");
    subreq.recv(R"(
      GET /path HTTP/1.1
      Host: foo

    )"_blockquote);
    subreq.send(R"(
      HTTP/1.1 200 OK
      Content-Length: 2
      Content-Type: text/plain;charset=UTF-8

      OK)"_blockquote);
  }

  conn.recvHttp200("OK");
}

KJ_TEST("Server: external server reuses its connection") {
  TestServer test(R"((
    services = [
      (name = "hello", external = "ext-addr")
    ],
    sockets = [
      (name = "main", address = "test-addr", service = "hello")
    ]
  ))"_kj);

  test.start();

  auto conn = test.connect("test-addr");
  conn.sendHttpGet("/first");

  auto subreq = test.receiveSubrequest("ext-addr");
  subreq.recv(R"(
    GET /first HTTP/1.1
    Host: foo

  )"_blockquote);
  subreq.send(R"(
    HTTP/1.1 200 OK
    Content-Length: 2
    Content-Type: text/plain;charset=UTF-8

    OK)"_blockquote);
  conn.recvHttp200("OK");

  // The second request, an event of its own, goes over the connection the first one opened.
  conn.sendHttpGet("/second");
  subreq.recv(R"(
    GET /second HTTP/1.1
    Host: foo

  )"_blockquote);
  subreq.send(R"(
    HTTP/1.1 200 OK
    Content-Length: 3
    Content-Type: text/plain;charset=UTF-8

    OK2)"_blockquote);
  conn.recvHttp200("OK2");
}

KJ_TEST("Server: external server proxy style") {
  TestServer test(R"((
    services = [
      (name = "hello", external = (address = "ext-addr", http = (style = proxy)))
    ],
    sockets = [
      (name = "main", address = "test-addr", service = "hello")
    ]
  ))"_kj);

  test.start();

  auto conn = test.connect("test-addr");

  conn.sendHttpGet("/path");

  {
    auto subreq = test.receiveSubrequest("ext-addr");
    subreq.recv(R"(
      GET http://foo/path HTTP/1.1
      Host: foo

    )"_blockquote);
    subreq.send(R"(
      HTTP/1.1 200 OK
      Content-Length: 2
      Content-Type: text/plain;charset=UTF-8

      OK)"_blockquote);
  }

  conn.recvHttp200("OK");
}

KJ_TEST("Server: external server forwarded-proto") {
  TestServer test(R"((
    services = [
      (name = "hello", external = (address = "ext-addr", http = (forwardedProtoHeader = "X-Proto")))
    ],
    sockets = [
      (name = "main", address = "test-addr", service = "hello", http = (style = proxy))
    ]
  ))"_kj);

  test.start();

  auto conn = test.connect("test-addr");

  conn.send(R"(
    GET https://foo/path HTTP/1.1

  )"_blockquote);

  {
    auto subreq = test.receiveSubrequest("ext-addr");
    subreq.recv(R"(
      GET /path HTTP/1.1
      Host: foo
      X-Proto: https

    )"_blockquote);
    subreq.send(R"(
      HTTP/1.1 200 OK
      Content-Length: 2
      Content-Type: text/plain;charset=UTF-8

      OK)"_blockquote);
  }

  conn.recvHttp200("OK");
}

KJ_TEST("Server: external server inject headers") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        external = (
          address = "ext-addr",
          http = (
            injectRequestHeaders = [
              (name = "Foo", value = "oof"),
              (name = "Bar", value = "rab"),
            ],
            injectResponseHeaders = [
              (name = "Baz", value = "zab"),
              (name = "Qux", value = "xuq"),
            ]
          )
        )
      )
    ],
    sockets = [
      (name = "main", address = "test-addr", service = "hello")
    ]
  ))"_kj);

  test.start();

  auto conn = test.connect("test-addr");

  conn.sendHttpGet("/path");

  {
    auto subreq = test.receiveSubrequest("ext-addr");
    subreq.recv(R"(
      GET /path HTTP/1.1
      Host: foo
      Foo: oof
      Bar: rab

    )"_blockquote);
    subreq.send(R"(
      HTTP/1.1 200 OK
      Content-Length: 2
      Content-Type: text/plain;charset=UTF-8

      OK)"_blockquote);
  }

  conn.recv(R"(
    HTTP/1.1 200 OK
    Content-Length: 2
    Content-Type: text/plain;charset=UTF-8
    Baz: zab
    Qux: xuq

    OK)"_blockquote);
}

KJ_TEST("Server: external server cf blob header") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    return env.ext.fetch("http://ext/path2", {cf: {hello: "world"}});
                `  }
                `}
            )
          ],
          bindings = [(name = "ext", service = "ext")]
        )
      ),
      (name = "ext", external = (address = "ext-addr", http = (cfBlobHeader = "CF-Blob")))
    ],
    sockets = [
      (name = "main", address = "test-addr", service = "hello")
    ]
  ))"_kj);

  test.start();

  auto conn = test.connect("test-addr");

  conn.sendHttpGet("/path");

  {
    auto subreq = test.receiveSubrequest("ext-addr");
    subreq.recv(R"(
      GET /path2 HTTP/1.1
      Host: ext
      CF-Blob: {"hello":"world"}

    )"_blockquote);
    subreq.send(R"(
      HTTP/1.1 200 OK
      Content-Length: 2
      Content-Type: text/plain;charset=UTF-8

      OK)"_blockquote);
  }

  conn.recv(R"(
    HTTP/1.1 200 OK
    Content-Length: 2
    Content-Type: text/plain;charset=UTF-8

    OK)"_blockquote);
}

KJ_TEST("Server: disk service") {
  TestServer test(R"((
    services = [
      (name = "hello", disk = "../../frob/blah")
    ],
    sockets = [
      (name = "main", address = "test-addr", service = "hello")
    ]
  ))"_kj);

  auto mode = kj::WriteMode::CREATE | kj::WriteMode::CREATE_PARENT;
  auto dir = test.root->openSubdir(kj::Path({"frob"_kj, "blah"_kj}), mode);
  // The files are real, so each one's modification time is set rather than read off a mock clock
  // as it is written.
  auto date = kj::UNIX_EPOCH + 2 * kj::DAYS + 5 * kj::HOURS + 18 * kj::MINUTES + 23 * kj::SECONDS;
  dir->openFile(kj::Path({"foo.txt"}), mode)->writeAll("hello from foo.txt\n");
  test.setModified("frob/blah/foo.txt", date);
  dir->openFile(kj::Path({"numbers.txt"}), mode)->writeAll("0123456789\n");
  test.setModified("frob/blah/numbers.txt", date);
  date = kj::UNIX_EPOCH + 400 * kj::DAYS + 2 * kj::HOURS + 52 * kj::MINUTES + 9 * kj::SECONDS +
      163 * kj::MILLISECONDS;
  dir->openFile(kj::Path({"bar.txt"}), mode)->writeAll("hello from bar.txt\n");
  test.setModified("frob/blah/bar.txt", date);
  dir->openFile(kj::Path({"baz", "qux.txt"}), mode)->writeAll("hello from qux.txt\n");
  test.setModified("frob/blah/baz/qux.txt", kj::UNIX_EPOCH);
  dir->openFile(kj::Path({".dot"}), mode)->writeAll("this is a dotfile\n");
  dir->openFile(kj::Path({".dotdir", "foo"}), mode)->writeAll("this is a dotfile\n");

  test.start();

  auto conn = test.connect("test-addr");

  conn.sendHttpGet("/foo.txt");
  conn.recv(R"(
    HTTP/1.1 200 OK
    Content-Length: 19
    Content-Type: application/octet-stream
    Last-Modified: Sat, 03 Jan 1970 05:18:23 GMT

    hello from foo.txt
  )"_blockquote);

  conn.sendHttpGet("/bar.txt");
  conn.recv(R"(
    HTTP/1.1 200 OK
    Content-Length: 19
    Content-Type: application/octet-stream
    Last-Modified: Fri, 05 Feb 1971 02:52:09 GMT

    hello from bar.txt
  )"_blockquote);

  conn.sendHttpGet("/baz/qux.txt");
  conn.recv(R"(
    HTTP/1.1 200 OK
    Content-Length: 19
    Content-Type: application/octet-stream
    Last-Modified: Thu, 01 Jan 1970 00:00:00 GMT

    hello from qux.txt
  )"_blockquote);

  // TODO(beta): Test listing a directory. Unfortunately it doesn't work against the in-memory
  //   filesystem right now.
  //
  // conn.sendHttpGet("/");

  // HEAD returns no content.
  conn.send(R"(
    HEAD /numbers.txt HTTP/1.1
    Host: foo

  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 200 OK
    Content-Length: 11
    Content-Type: application/octet-stream
    Last-Modified: Sat, 03 Jan 1970 05:18:23 GMT

  )"_blockquote);

  // GET with single range returns partial content.
  conn.send(R"(
    GET /numbers.txt HTTP/1.1
    Host: foo
    Range: bytes=3-5

  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 206 Partial Content
    Content-Length: 3
    Content-Type: application/octet-stream
    Content-Range: bytes 3-5/11
    Last-Modified: Sat, 03 Jan 1970 05:18:23 GMT

    345)"_blockquote);

  // GET with single covering range returns full content.
  conn.send(R"(
    GET /numbers.txt HTTP/1.1
    Host: foo
    Range: bytes=-50

  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 200 OK
    Content-Length: 11
    Content-Type: application/octet-stream
    Last-Modified: Sat, 03 Jan 1970 05:18:23 GMT

    0123456789
  )"_blockquote);

  // GET with many ranges returns full content.
  conn.send(R"(
    GET /numbers.txt HTTP/1.1
    Host: foo
    Range: bytes=1-3, 6-8

  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 200 OK
    Content-Length: 11
    Content-Type: application/octet-stream
    Last-Modified: Sat, 03 Jan 1970 05:18:23 GMT

    0123456789
  )"_blockquote);

  // GET with unsatisfiable range.
  conn.send(R"(
    GET /numbers.txt HTTP/1.1
    Host: foo
    Range: bytes=20-30

  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 416 Range Not Satisfiable
    Content-Length: 21
    Content-Range: bytes */11

    Range Not Satisfiable)"_blockquote);

  // File not found...
  conn.sendHttpGet("/no-such-file.txt");
  conn.recv(R"(
    HTTP/1.1 404 Not Found
    Content-Length: 9

    Not Found)"_blockquote);

  // Directory not found...
  conn.sendHttpGet("/no-such-dir/file.txt");
  conn.recv(R"(
    HTTP/1.1 404 Not Found
    Content-Length: 9

    Not Found)"_blockquote);

  // PUT is denied because not writable.
  conn.send(R"(
    PUT /corge.txt HTTP/1.1
    Host: foo
    Content-Length: 6

    corge
  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 405 Method Not Allowed
    Content-Length: 18

    Method Not Allowed)"_blockquote);

  // DELETE is denied because not writable.
  conn.send(R"(
    DELETE /corge.txt HTTP/1.1
    Host: foo

  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 405 Method Not Allowed
    Content-Length: 18

    Method Not Allowed)"_blockquote);

  // POST is denied because invalid method.
  conn.send(R"(
    POST /corge.txt HTTP/1.1
    Host: foo
    Content-Length: 6

    corge
  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 501 Not Implemented
    Content-Length: 15

    Not Implemented)"_blockquote);

  // Dotfile access is denied.
  conn.sendHttpGet("/.dot");
  conn.recv(R"(
    HTTP/1.1 404 Not Found
    Content-Length: 9

    Not Found)"_blockquote);

  // Dotfile directory access is denied.
  conn.sendHttpGet("/.dotdir/foo");
  conn.recv(R"(
    HTTP/1.1 404 Not Found
    Content-Length: 9

    Not Found)"_blockquote);
}

KJ_TEST("Server: disk service writable") {
  TestServer test(R"((
    services = [
      (name = "hello", disk = (path = "../../frob/blah", writable = true))
    ],
    sockets = [
      (name = "main", address = "test-addr", service = "hello")
    ]
  ))"_kj);

  auto mode = kj::WriteMode::CREATE | kj::WriteMode::CREATE_PARENT;
  auto dir = test.root->openSubdir(kj::Path({"frob"_kj, "blah"_kj}), mode);
  dir->openFile(kj::Path({"existing.txt"}), mode)->writeAll("replace me!");

  test.start();

  auto conn = test.connect("test-addr");

  // Write a file.
  conn.send(R"(
    PUT /newfile.txt HTTP/1.1
    Host: foo
    Content-Length: 6

    corge
  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 204 No Content

    )"_blockquote);

  // Read it back.
  KJ_EXPECT(dir->openFile(kj::Path({"newfile.txt"}))->readAllText() == "corge\n");

  // Delete it.
  conn.send(R"(
    DELETE /newfile.txt HTTP/1.1
    Host: foo

  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 204 No Content

    )"_blockquote);
  KJ_EXPECT(!dir->exists(kj::Path({"newfile.txt"})));

  // Delete a non-existent file.
  conn.send(R"(
    DELETE /notfound.txt HTTP/1.1
    Host: foo

  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 404 Not Found
    Content-Length: 9

    Not Found)"_blockquote);

  // Replace a file.
  conn.send(R"(
    PUT /existing.txt HTTP/1.1
    Host: foo
    Content-Length: 7

    grault
  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 204 No Content

    )"_blockquote);

  // Read it back.
  KJ_EXPECT(dir->openFile(kj::Path({"existing.txt"}))->readAllText() == "grault\n");

  // Write a file to a new directory.
  conn.send(R"(
    PUT /newdir/newfile.txt HTTP/1.1
    Host: foo
    Content-Length: 7

    garply
  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 204 No Content

    )"_blockquote);

  // Read it back.
  KJ_EXPECT(dir->openFile(kj::Path({"newdir", "newfile.txt"}))->readAllText() == "garply\n");

  // Delete the new directory.
  conn.send(R"(
    DELETE /newdir/ HTTP/1.1
    Host: foo

  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 204 No Content

    )"_blockquote);
  KJ_EXPECT(!dir->exists(kj::Path({"newdir"})));

  // POST is denied because invalid method.
  conn.send(R"(
    POST /corge.txt HTTP/1.1
    Host: foo
    Content-Length: 6

    waldo
  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 501 Not Implemented
    Content-Length: 15

    Not Implemented)"_blockquote);

  // Dotfile write access is denied.
  conn.send(R"(
    PUT /.dot HTTP/1.1
    Host: foo
    Content-Length: 6

    waldo
  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 403 Unauthorized
    Content-Length: 12

    Unauthorized)"_blockquote);

  // Dotfile directory write access is denied.
  conn.send(R"(
    PUT /.dotdir/foo HTTP/1.1
    Host: foo
    Content-Length: 6

    waldo
  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 403 Unauthorized
    Content-Length: 12

    Unauthorized)"_blockquote);

  // Dotfile delete access is denied.
  conn.send(R"(
    DELETE /.dot HTTP/1.1
    Host: foo

  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 403 Unauthorized
    Content-Length: 12

    Unauthorized)"_blockquote);

  // Root write is denied.
  conn.send(R"(
    PUT / HTTP/1.1
    Host: foo
    Content-Length: 6

    corge
  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 403 Unauthorized
    Content-Length: 12

    Unauthorized)"_blockquote);

  // Root delete is denied.
  conn.send(R"(
    DELETE / HTTP/1.1
    Host: foo

  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 403 Unauthorized
    Content-Length: 12

    Unauthorized)"_blockquote);
}

KJ_TEST("Server: disk service allow dotfiles") {
  TestServer test(R"((
    services = [
      (name = "hello", disk = (path = "../../frob", writable = true, allowDotfiles = true))
    ],
    sockets = [
      (name = "main", address = "test-addr", service = "hello")
    ]
  ))"_kj);

  auto mode = kj::WriteMode::CREATE | kj::WriteMode::CREATE_PARENT;
  auto dir = test.root->openSubdir(kj::Path({"frob"_kj}), mode);

  // Put a file at root that shouldn't be accessible.
  test.root->openFile(kj::Path({"secret"}), mode)->writeAll("this is super-secret");

  test.start();

  auto conn = test.connect("test-addr");

  conn.send(R"(
    PUT /.dot HTTP/1.1
    Host: foo
    Content-Length: 6

    waldo
  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 204 No Content

    )"_blockquote);

  KJ_EXPECT(dir->openFile(kj::Path({".dot"}))->readAllText() == "waldo\n");
  // The server wrote a real file, at the real time: set the time the next response reports.
  test.setModified("frob/.dot", kj::UNIX_EPOCH);

  conn.sendHttpGet("/.dot");
  conn.recv(R"(
    HTTP/1.1 200 OK
    Content-Length: 6
    Content-Type: application/octet-stream
    Last-Modified: Thu, 01 Jan 1970 00:00:00 GMT

    waldo
  )"_blockquote);

  conn.sendHttpGet("/../secret");
  conn.recv(R"(
    HTTP/1.1 404 Not Found
    Content-Length: 9

    Not Found)"_blockquote);
  conn.sendHttpGet("/%2e%2e/secret");
  conn.recv(R"(
    HTTP/1.1 404 Not Found
    Content-Length: 9

    Not Found)"_blockquote);

  conn.send(R"(
    PUT /../secret HTTP/1.1
    Host: foo
    Content-Length: 5

    evil
  )"_blockquote);
  conn.recv(R"(
    HTTP/1.1 204 No Content

    )"_blockquote);
  // This actually wrote to /secret, because URL parsing simply ignores leading "../".
  KJ_EXPECT(dir->openFile(kj::Path({"secret"}))->readAllText() == "evil\n");
  KJ_EXPECT(test.root->openFile(kj::Path({"secret"}))->readAllText() == "this is super-secret");

  conn.send(R"(
    PUT /%2e%2e/secret HTTP/1.1
    Host: foo
    Content-Length: 5

    evil
  )"_blockquote);
  // An encoded ".." is a dot segment as well (the URL standard): this wrote frob/secret again.
  conn.recv(R"(
    HTTP/1.1 204 No Content

    )"_blockquote);
  // This didn't work.
  KJ_EXPECT(test.root->openFile(kj::Path({"secret"}))->readAllText() == "this is super-secret");
}

// =======================================================================================
// Test Cache API

KJ_TEST("Server: If no cache service is defined, access to the cache API should error") {
  TestServer test(singleWorker(R"((
    compatibilityDate = "2022-08-17",
    modules = [
      ( name = "test.js",
        esModule =
          `export default {
          `  async fetch(request) {
          `    try {
          `      return new Response(await caches.default.match(request))
          `    } catch (e) {return new Response(e.message)}
          `
          `  }
          `}
      )
    ]
  ))"_kj));

  test.start();
  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "No Cache was configured");
}

KJ_TEST("Server: cached response") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          cacheApiOutbound = "cache-outbound",
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env, ctx) {
                `    const cache = caches.default;
                `    let response = await cache.match(request);
                `    return response ?? new Response('not cached');
                `  }
                `}
            )
          ]
        )
      ),
      ( name = "cache-outbound", external = "cache-host" ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.start();
  auto conn = test.connect("test-addr");
  conn.sendHttpGet("/");

  {
    auto subreq = test.receiveSubrequest("cache-host");
    subreq.recv(R"(
      GET / HTTP/1.1
      Host: foo
      Cache-Control: only-if-cached

    )"_blockquote);
    subreq.send(R"(
      HTTP/1.1 200 OK
      CF-Cache-Status: HIT
      Content-Length: 6

      cached)"_blockquote);
  }

  conn.recv(R"(
    HTTP/1.1 200 OK
    Content-Length: 6
    CF-Cache-Status: HIT

    cached)"_blockquote);
}

KJ_TEST("Server: re-put of raw cache.match() body resolves") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          cacheApiOutbound = "cache-outbound",
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env, ctx) {
                `    const cache = caches.default;
                `    const cached = await cache.match(request);
                `    if (cached === undefined) return new Response('MISS');
                `    const put = cache.put(request, new Response(cached.body, cached));
                `    const result = await Promise.race([
                `      put.then(() => 'RESOLVED', (e) => 'REJECTED: ' + e),
                `      scheduler.wait(5000).then(() => 'HUNG'),
                `    ]);
                `    return new Response(result);
                `  }
                `}
            )
          ]
        )
      ),
      ( name = "cache-outbound", external = "cache-host" ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.start();
  auto conn = test.connect("test-addr");
  conn.sendHttpGet("/");

  auto getSubreq = test.receiveSubrequest("cache-host");
  getSubreq.recv(R"(
    GET / HTTP/1.1
    Host: foo
    Cache-Control: only-if-cached

  )"_blockquote);
  getSubreq.send(R"(
    HTTP/1.1 200 OK
    CF-Cache-Status: HIT
    Cache-Control: max-age=300
    Content-Length: 4

    seed)"_blockquote);

  // The PUT is issued while the GET's body is still being read, so it goes out on a second
  // connection, and its bytes arrive asynchronously.
  auto putSubreq = test.receiveSubrequest("cache-host");
  putSubreq.recvWaiting(R"(
    PUT / HTTP/1.1
    Content-Length: 92
    Host: foo

    HTTP/1.1 200 OK
    Content-Length: 4
    Cache-Control: max-age=300
    CF-Cache-Status: HIT

    seed)"_blockquote);
  putSubreq.send(R"(
    HTTP/1.1 204 No Content
    Content-Length: 0

  )"_blockquote);

  // Advance past the 5-second hang-detection race in the worker.
  test.wait(6);

  conn.recvHttp200("RESOLVED");
}

KJ_TEST("Server: cache name is passed through to service") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          cacheApiOutbound = "cache-outbound",
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env, ctx) {
                `    const cache = await caches.open('test-cache');
                `    let response = await cache.match(request);
                `    return response ?? new Response('not cached');
                `  }
                `}
            )
          ]
        )
      ),
      ( name = "cache-outbound", external = "cache-host" ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.start();
  auto conn = test.connect("test-addr");
  conn.sendHttpGet("/");

  {
    auto subreq = test.receiveSubrequest("cache-host");
    subreq.recv(R"(
      GET / HTTP/1.1
      Host: foo
      Cache-Control: only-if-cached
      CF-Cache-Namespace: test-cache

    )"_blockquote);
    subreq.send(R"(
      HTTP/1.1 200 OK
      CF-Cache-Status: HIT
      Content-Length: 6

      cached)"_blockquote);
  }

  conn.recv(R"(
    HTTP/1.1 200 OK
    Content-Length: 6
    CF-Cache-Status: HIT

    cached)"_blockquote);
}

// =======================================================================================
// Test the test command

KJ_TEST("Server: cache name is passed through to service") {
  kj::StringPtr config = R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async test(controller, env, ctx) {}
                `}
                `export let fail = {
                `  async test(controller, env, ctx) {
                `    throw new Error("ded");
                `  }
                `}
                `export let nonTest = {
                `  async fetch(req, env, ctx) {
                `    return new Response("ok");
                `  }
                `}
            )
          ]
        )
      ),
      ( name = "another",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async test(controller, env, ctx) {
                `    console.log(env.MESSAGE);
                `  }
                `}
            )
          ],
          bindings = [
            ( name = "MESSAGE", text = "other test" ),
          ]
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj;

  {
    TestServer test(config);
    KJ_EXPECT_LOG(DBG, "[ TEST ] hello");
    KJ_EXPECT_LOG(DBG, "[ PASS ] hello");
    KJ_EXPECT(test.server.test(v8System, *test.config, "hello", "default").wait(test.ws));
  }

  {
    TestServer test(config);
    KJ_EXPECT_LOG(DBG, "[ TEST ] hello:fail");
    KJ_EXPECT_LOG(INFO, "Error: ded");
    KJ_EXPECT_LOG(DBG, "[ FAIL ] hello:fail");
    KJ_EXPECT(!test.server.test(v8System, *test.config, "hello", "fail").wait(test.ws));
  }

  {
    TestServer test(config);
    KJ_EXPECT_LOG(DBG, "[ TEST ] hello");
    KJ_EXPECT_LOG(DBG, "[ PASS ] hello");
    KJ_EXPECT_LOG(DBG, "[ TEST ] hello:fail");
    KJ_EXPECT_LOG(INFO, "Error: ded");
    KJ_EXPECT_LOG(DBG, "[ FAIL ] hello:fail");
    KJ_EXPECT(!test.server.test(v8System, *test.config, "hello", "*").wait(test.ws));
  }

  {
    TestServer test(config);
    KJ_EXPECT_LOG(DBG, "[ TEST ] hello");
    KJ_EXPECT_LOG(DBG, "[ PASS ] hello");
    KJ_EXPECT_LOG(DBG, "[ TEST ] another");
    KJ_EXPECT_LOG(INFO, "other test");
    KJ_EXPECT_LOG(DBG, "[ PASS ] another");
    KJ_EXPECT(test.server.test(v8System, *test.config, "*", "default").wait(test.ws));
  }

  {
    TestServer test(config);
    KJ_EXPECT_LOG(DBG, "[ TEST ] hello");
    KJ_EXPECT_LOG(DBG, "[ PASS ] hello");
    KJ_EXPECT_LOG(DBG, "[ TEST ] hello:fail");
    KJ_EXPECT_LOG(INFO, "Error: ded");
    KJ_EXPECT_LOG(DBG, "[ FAIL ] hello:fail");
    KJ_EXPECT_LOG(DBG, "[ TEST ] another");
    KJ_EXPECT_LOG(INFO, "other test");
    KJ_EXPECT_LOG(DBG, "[ PASS ] another");
    KJ_EXPECT(!test.server.test(v8System, *test.config, "*", "*").wait(test.ws));
  }
}

KJ_TEST("Server: test command failures") {
  kj::StringPtr config = R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export let notFunction = {
                `  test: 42,
                `}
                `export let rejects = {
                `  test() { return Promise.reject(new Error("async boom")); }
                `}
                `export let throws = {
                `  test() { throw new TypeError("sync boom"); }
                `}
                `export let waitUntil = {
                `  test(controller, env, ctx) {
                `    ctx.waitUntil(Promise.reject(new Error("later boom")));
                `  }
                `}
            )
          ]
        )
      ),
      ( name = "sw",
        worker = (
          compatibilityDate = "2022-08-17",
          serviceWorkerScript = `addEventListener("test", () => {});
        )
      ),
      ( name = "classes",
        worker = (
          compatibilityDate = "2025-01-01",
          modules = [
            ( name = "main.js",
              esModule =
                `import {WorkerEntrypoint} from "cloudflare:workers";
                `export class ConstructorThrows extends WorkerEntrypoint {
                `  constructor(ctx, env) {
                `    super(ctx, env);
                `    throw new Error("constructor boom");
                `  }
                `  test() {}
                `}
            )
          ]
        )
      ),
    ]
  ))"_kj;

  {
    TestServer test(config);
    KJ_EXPECT_LOG(DBG, "[ TEST ] hello:notFunction");
    KJ_EXPECT_LOG(INFO, "jsg.Error: Entrypoint does not export a test() function.");
    KJ_EXPECT_LOG(DBG, "[ FAIL ] hello:notFunction");
    KJ_EXPECT(!test.server.test(v8System, *test.config, "hello", "notFunction").wait(test.ws));
  }

  {
    TestServer test(config);
    KJ_EXPECT_LOG(DBG, "[ TEST ] hello:rejects");
    KJ_EXPECT_LOG(INFO, "Error: async boom");
    KJ_EXPECT_LOG(DBG, "[ FAIL ] hello:rejects");
    KJ_EXPECT(!test.server.test(v8System, *test.config, "hello", "rejects").wait(test.ws));
  }

  {
    TestServer test(config);
    KJ_EXPECT_LOG(DBG, "[ TEST ] hello:throws");
    KJ_EXPECT_LOG(INFO, "TypeError: sync boom");
    KJ_EXPECT_LOG(DBG, "[ FAIL ] hello:throws");
    KJ_EXPECT(!test.server.test(v8System, *test.config, "hello", "throws").wait(test.ws));
  }

  {
    TestServer test(config);
    KJ_EXPECT_LOG(DBG, "[ TEST ] hello:waitUntil");
    KJ_EXPECT_LOG(INFO, "Error: later boom");
    KJ_EXPECT_LOG(DBG, "[ FAIL ] hello:waitUntil");
    KJ_EXPECT(!test.server.test(v8System, *test.config, "hello", "waitUntil").wait(test.ws));
  }

  // A class entrypoint is constructed in the test's waitUntil task, so a constructor that throws
  // fails the test.
  {
    TestServer test(config);
    KJ_EXPECT_LOG(DBG, "[ TEST ] classes:ConstructorThrows");
    KJ_EXPECT_LOG(INFO, "Error: constructor boom");
    KJ_EXPECT_LOG(DBG, "[ FAIL ] classes:ConstructorThrows");
    KJ_EXPECT(
        !test.server.test(v8System, *test.config, "classes", "ConstructorThrows").wait(test.ws));
  }

  {
    TestServer test(config);
    KJ_EXPECT_LOG(DBG, "[ TEST ] sw");
    KJ_EXPECT_LOG(
        INFO, "jsg.Error: Tests are not currently supported with Service Workers syntax.");
    KJ_EXPECT_LOG(DBG, "[ FAIL ] sw");
    KJ_EXPECT(!test.server.test(v8System, *test.config, "sw", "default").wait(test.ws));
  }
}

// =======================================================================================
// Test the bench command

KJ_TEST("Server: bench command") {
  setBenchMode();
  KJ_DEFER(unsetBenchModeForTest());

  // With no warmup and a fixed batch, each case's function is called exactly batch * samples
  // times, which the "verify" case checks.
  kj::StringPtr config = R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2024-01-01",
          modules = [
            ( name = "main.js",
              esModule =
                `import {WorkerEntrypoint, WorkflowEntrypoint} from "cloudflare:workers";
                `let calls = {sync: 0, async: 0, setup: 0, teardown: 0, state: 0, bareTeardown: 0,
                `    asyncTeardown: 0, overlaps: 0};
                `export default {
                `  fetch() { return new Response("ok"); },
                `  bench(b, env, ctx) {
                `    if (b.options.quick || b.options.filter !== undefined) {
                `      throw new Error("unexpected options");
                `    }
                `    const fixed = {warmup: 0, batch: 3, samples: 4};
                `    b.run("sync", () => { calls.sync++; return b.blackBox(1); }, fixed);
                `    b.run("async", async () => { calls.async++; }, {...fixed, warmup: "0ms"});
                `    b.run("state", (s) => { if (s.n === 7) calls.state++; }, {
                `      ...fixed,
                `      setup() { calls.setup++; return Promise.resolve({n: 7}); },
                `      teardown(s) { if (s.n === 7) calls.teardown++; },
                `    });
                `    b.run("bare teardown", () => {}, {
                `      ...fixed,
                `      teardown(s) { if (s === undefined) calls.bareTeardown++; },
                `    });
                `    // The teardown's subrequest takes several turns of the event loop, so a batch
                `    // that started before it finished would see tearingDown set.
                `    let tearingDown = false;
                `    b.run("async teardown", () => { if (tearingDown) calls.overlaps++; }, {
                `      ...fixed,
                `      async teardown() {
                `        tearingDown = true;
                `        await (await env.SELF.fetch("http://x/")).text();
                `        tearingDown = false;
                `        calls.asyncTeardown++;
                `      },
                `    });
                `    let mixedCalls = 0;
                `    b.run("mixed", () => (mixedCalls++ === 0 ? Promise.resolve() : undefined), {
                `      ...fixed,
                `      batch: 1,
                `    });
                `    b.run("skipped", () => { throw new Error("ran"); }, {skip: true});
                `    b.run("throws", () => { throw new Error("boom"); }, fixed);
                `    b.run("late", () => { b.run("x", () => {}); }, fixed);
                `    b.run("verify", () => {
                `      const expected = {sync: 12, async: 12, setup: 4, teardown: 4, state: 12,
                `          bareTeardown: 4, asyncTeardown: 4, overlaps: 0};
                `      if (JSON.stringify(calls) !== JSON.stringify(expected)) {
                `        throw new Error("wrong call counts: " + JSON.stringify(calls));
                `      }
                `    }, {warmup: 0, batch: 1, samples: 1});
                `  }
                `}
                `export let broken = {
                `  bench(b) { throw new TypeError("not today"); }
                `}
                `export let empty = {
                `  bench(b) {}
                `}
                `export let notBench = {
                `  async fetch(req, env, ctx) { return new Response("ok"); }
                `}
                `// Classes' `bench` methods are RPC methods, not handlers.
                `export class Rpc extends WorkerEntrypoint {
                `  bench(x) { throw new Error("ran as a handler"); }
                `}
                `export class Flow extends WorkflowEntrypoint {
                `  bench(x) { throw new Error("ran as a handler"); }
                `}
            )
          ],
          bindings = [( name = "SELF", service = "hello" )]
        )
      ),
    ]
  ))"_kj;

  // Two samples for the startup group, which also apply to the cases that don't set any.
  auto makeParams = [](capnp::MallocMessageBuilder& message, kj::StringPtr caseFilter) {
    auto params = message.initRoot<bench::BenchParams>();
    params.setCaseFilter(caseFilter);
    params.initDefaults().setSamples(2);
    return params.asReader();
  };

  {
    TestServer test(config);
    capnp::MallocMessageBuilder paramsMessage;
    capnp::MallocMessageBuilder reportMessage;
    auto report = reportMessage.initRoot<bench::BenchReport>();
    KJ_EXPECT_LOG(DBG, "[ BENCH ] hello");
    KJ_EXPECT_LOG(DBG, "[ FAIL ] hello/mixed: Error: The function returned a promise from some");
    KJ_EXPECT_LOG(DBG, "[ SKIP ] hello/skipped");
    KJ_EXPECT_LOG(DBG, "[ FAIL ] hello/throws: Error: boom");
    KJ_EXPECT_LOG(DBG, "[ FAIL ] hello/late: Error: BenchController.run() must be called by");
    KJ_EXPECT_LOG(DBG, "[ FAIL ] hello (");
    KJ_EXPECT_LOG(DBG, "[ BENCH ] hello (startup)");
    KJ_EXPECT_LOG(DBG, "[ DONE ] hello (startup) (");
    KJ_EXPECT(!test.server
                   .bench(v8System, *test.config, makeParams(paramsMessage, ""), report, "hello",
                       "default")
                   .wait(test.ws));

    auto groups = report.getGroups();
    KJ_ASSERT(groups.size() == 2);
    KJ_EXPECT(groups[0].getName() == "hello");
    KJ_EXPECT(!groups[0].getStartup());
    KJ_EXPECT(!groups[0].hasError());
    KJ_ASSERT(groups[0].hasOverhead());
    auto overhead = groups[0].getOverhead();
    KJ_EXPECT(overhead.getSyncNs() > 0);
    KJ_EXPECT(overhead.getAsyncNs() > 0);
    KJ_EXPECT(overhead.getBlackBoxNs() > 0);
    auto cases = groups[0].getCases();
    KJ_ASSERT(cases.size() == 10);

    using Status = bench::BenchReport::Case::Status;
    kj::StringPtr names[] = {"sync", "async", "state", "bare teardown", "async teardown", "mixed",
      "skipped", "throws", "late", "verify"};
    Status statuses[] = {Status::OK, Status::OK, Status::OK, Status::OK, Status::OK, Status::FAILED,
      Status::SKIPPED, Status::FAILED, Status::FAILED, Status::OK};
    for (auto i: kj::indices(names)) {
      KJ_EXPECT(cases[i].getName() == names[i]);
      KJ_EXPECT(cases[i].getStatus() == statuses[i], names[i], cases[i].getError());
    }

    for (auto i: kj::zeroTo(3)) {
      auto c = cases[i];
      KJ_EXPECT(c.getIterationsPerSample() == 3);
      KJ_EXPECT(c.getWallNs().getSamples().size() == 4);
      KJ_EXPECT(c.getCpuNs().getSamples().size() == 4);
      auto wall = c.getWallNs();
      // Samples have the runner's measured overhead subtracted and are clamped at zero. The
      // overhead is measured over long batches, which a loaded machine inflates more than these
      // 3-call batches, so a sample can be zero.
      KJ_EXPECT(wall.getMin() >= 0);
      KJ_EXPECT(wall.getMin() <= wall.getMedian() && wall.getMedian() <= wall.getMax());
      KJ_EXPECT(wall.getMedianLow() <= wall.getMedian());
      KJ_EXPECT(wall.getMedian() <= wall.getMedianHigh());
    }
    KJ_EXPECT(!cases[6].hasWallNs());

    KJ_EXPECT(kj::StringPtr(cases[7].getError()).startsWith("Error: boom"));

    // The service's startup, timed by starting copies of the worker after the handlers ran.
    auto startup = groups[1];
    KJ_EXPECT(startup.getName() == "hello");
    KJ_EXPECT(startup.getStartup());
    KJ_EXPECT(!startup.hasError(), startup.getError());
    KJ_EXPECT(!startup.hasOverhead());
    auto phases = startup.getCases();
    KJ_ASSERT(phases.size() == 4);
    kj::StringPtr phaseNames[] = {
      "startup:isolate", "startup:script", "startup:worker", "startup:total"};
    for (auto i: kj::indices(phaseNames)) {
      auto phase = phases[i];
      KJ_EXPECT(phase.getName() == phaseNames[i]);
      KJ_EXPECT(phase.getStatus() == Status::OK, phase.getError());
      KJ_EXPECT(phase.getIterationsPerSample() == 1);
      KJ_EXPECT(phase.getWallNs().getSamples().size() == 2);
      KJ_EXPECT(phase.getCpuNs().getSamples().size() == 2);
      KJ_EXPECT(phase.getWallNs().getMin() > 0, phaseNames[i]);
    }
    // The total includes each phase.
    auto total = phases[3].getWallNs().getSamples();
    for (auto i: kj::zeroTo(3)) {
      auto samples = phases[i].getWallNs().getSamples();
      for (auto j: kj::indices(samples)) {
        KJ_EXPECT(samples[j] <= total[j], phaseNames[i]);
      }
    }
  }

  {
    // Handlers that fail or register nothing, and a case filter.
    TestServer test(config);
    capnp::MallocMessageBuilder paramsMessage;
    capnp::MallocMessageBuilder reportMessage;
    auto report = reportMessage.initRoot<bench::BenchReport>();
    KJ_EXPECT_LOG(DBG, "[ BENCH ] hello:broken");
    KJ_EXPECT_LOG(DBG, "[ FAIL ] hello:broken: TypeError: not today");
    KJ_EXPECT_LOG(DBG, "[ BENCH ] hello:empty");
    KJ_EXPECT_LOG(DBG, "[ FAIL ] hello:empty: bench() did not register any cases.");
    KJ_EXPECT(!test.server
                   .bench(v8System, *test.config, makeParams(paramsMessage, "nothing"), report,
                       "hello", "*")
                   .wait(test.ws));

    // The default entrypoint's options check fails because a filter is set. The Rpc and Flow
    // classes' `bench` methods aren't handlers, so they have no groups. The filter matches no
    // phase of the service's startup, so its group is empty.
    kj::HashMap<kj::StringPtr, kj::StringPtr> errors;
    uint startupGroups = 0;
    for (auto group: report.getGroups()) {
      KJ_EXPECT(group.getCases().size() == 0, group.getName());
      if (group.getStartup()) {
        ++startupGroups;
        KJ_EXPECT(group.getName() == "hello");
        KJ_EXPECT(!group.hasError(), group.getError());
        continue;
      }
      errors.insert(group.getName(), group.getError());
    }
    KJ_EXPECT(startupGroups == 1);
    KJ_EXPECT(errors.size() == 3);
    KJ_EXPECT(KJ_ASSERT_NONNULL(errors.find("hello"_kj)).startsWith("Error: unexpected options"));
  }

  {
    // `--no-startup` leaves out the startup group.
    TestServer test(config);
    capnp::MallocMessageBuilder paramsMessage;
    capnp::MallocMessageBuilder reportMessage;
    auto report = reportMessage.initRoot<bench::BenchReport>();
    auto params = paramsMessage.initRoot<bench::BenchParams>();
    params.setSkipStartup(true);
    KJ_EXPECT_LOG(DBG, "[ BENCH ] hello:broken");
    KJ_EXPECT_LOG(DBG, "[ FAIL ] hello:broken: TypeError: not today");
    KJ_EXPECT(
        !test.server.bench(v8System, *test.config, params.asReader(), report, "hello", "broken")
             .wait(test.ws));
    auto groups = report.getGroups();
    KJ_ASSERT(groups.size() == 1);
    KJ_EXPECT(groups[0].getName() == "hello:broken");
    KJ_EXPECT(!groups[0].getStartup());
  }

  {
    TestServer test(config);
    capnp::MallocMessageBuilder paramsMessage;
    capnp::MallocMessageBuilder reportMessage;
    auto report = reportMessage.initRoot<bench::BenchReport>();
    KJ_EXPECT_LOG(ERROR, "No benchmarks found!");
    KJ_EXPECT(!test.server
                   .bench(v8System, *test.config, makeParams(paramsMessage, ""), report, "hello",
                       "notBench")
                   .wait(test.ws));
    KJ_EXPECT(report.getGroups().size() == 0);
  }
}

KJ_TEST("Server: bench drains the request, so its waitUntil tasks continue") {
  setBenchMode();
  KJ_DEFER(unsetBenchModeForTest());

  // The default entrypoint's group runs first. Its case's teardown, the last thing its bench()
  // does, starts a waitUntil task whose subrequest makes subrequests until the next group opens a
  // gate, so the task can finish only once the first group's request is draining. The next group's
  // setup opens the gate and makes subrequests until the task has run, and its case checks that it
  // did.
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2024-01-01",
          modules = [
            ( name = "main.js",
              esModule =
                `const once = {warmup: 0, batch: 1, samples: 1};
                `const ping = async (env) => (await env.SELF.fetch("http://x/")).text();
                `export default {
                `  async fetch(request, env) {
                `    if (new URL(request.url).pathname == "/wait") {
                `      while (!globalThis.open) await ping(env);
                `    }
                `    return new Response("ok");
                `  },
                `  bench(b, env, ctx) {
                `    b.run("starts a waitUntil task", () => {}, {...once, teardown() {
                `      ctx.waitUntil(env.SELF.fetch("http://x/wait").then((r) => r.text())
                `          .then(() => { globalThis.drained = true; }));
                `    }});
                `  }
                `}
                `export let check = {
                `  bench(b, env) {
                `    b.run("the waitUntil task ran", () => {
                `      if (!globalThis.drained) throw new Error("the waitUntil task did not run");
                `    }, {...once, async setup() {
                `      globalThis.open = true;
                `      for (let i = 0; i < 100 && !globalThis.drained; i++) await ping(env);
                `    }});
                `  }
                `}
            )
          ],
          bindings = [( name = "SELF", service = "hello" )]
        )
      ),
    ]
  ))"_kj);
  capnp::MallocMessageBuilder paramsMessage;
  auto params = paramsMessage.initRoot<bench::BenchParams>();
  params.setSkipStartup(true);
  capnp::MallocMessageBuilder reportMessage;
  auto report = reportMessage.initRoot<bench::BenchReport>();
  KJ_EXPECT(test.server.bench(v8System, *test.config, params.asReader(), report, "hello", "*")
                .wait(test.ws));
  auto groups = report.getGroups();
  KJ_ASSERT(groups.size() == 2);
  KJ_EXPECT(groups[1].getName() == "hello:check");
  KJ_ASSERT(groups[1].getCases().size() == 1);
  KJ_EXPECT(groups[1].getCases()[0].getStatus() == bench::BenchReport::Case::Status::OK,
      groups[1].getCases()[0].getError());
}

KJ_TEST("Server: bench fails under Service Workers syntax") {
  setBenchMode();
  KJ_DEFER(unsetBenchModeForTest());

  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2024-01-01",
          serviceWorkerScript = `addEventListener("bench", () => {});
        )
      ),
    ]
  ))"_kj);
  capnp::MallocMessageBuilder paramsMessage;
  auto params = paramsMessage.initRoot<bench::BenchParams>();
  params.setSkipStartup(true);
  capnp::MallocMessageBuilder reportMessage;
  auto report = reportMessage.initRoot<bench::BenchReport>();
  KJ_EXPECT_LOG(DBG, "jsg.Error: Benchmarks are not currently supported with Service Workers");
  KJ_EXPECT(!test.server.bench(v8System, *test.config, params.asReader(), report, "hello", "*")
                 .wait(test.ws));
  auto groups = report.getGroups();
  KJ_ASSERT(groups.size() == 1);
  KJ_EXPECT(groups[0].getError() ==
          "expected exportedHandler != nullptr; jsg.Error: Benchmarks are not currently supported "
          "with Service Workers syntax."_kj,
      groups[0].getError());
}

KJ_TEST("Server: bench groups can be larger than capnp's default traversal limit") {
  setBenchMode();
  KJ_DEFER(unsetBenchModeForTest());

  // The case's name is 72 MiB, past the default limit of 8M words (64 MiB) for reading a message.
  kj::StringPtr config = R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2024-01-01",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  bench(b) { b.run("x".repeat(72 << 20), () => {}, {warmup: 0, batch: 1, samples: 1}); }
                `}
            )
          ]
        )
      ),
    ]
  ))"_kj;

  TestServer test(config);
  capnp::MallocMessageBuilder paramsMessage;
  capnp::MallocMessageBuilder reportMessage;
  auto report = reportMessage.initRoot<bench::BenchReport>();
  auto params = paramsMessage.initRoot<bench::BenchParams>();
  params.setSkipStartup(true);
  KJ_EXPECT_LOG(DBG, "[ BENCH ] hello");
  KJ_EXPECT_LOG(DBG, "[ DONE ] hello (");
  KJ_EXPECT(test.server.bench(v8System, *test.config, params.asReader(), report, "hello", "default")
                .wait(test.ws));

  auto groups = report.getGroups();
  KJ_ASSERT(groups.size() == 1);
  KJ_EXPECT(!groups[0].hasError(), groups[0].getError());
  auto cases = groups[0].getCases();
  KJ_ASSERT(cases.size() == 1);
  KJ_EXPECT(cases[0].getStatus() == bench::BenchReport::Case::Status::OK, cases[0].getError());
  KJ_EXPECT(cases[0].getName().size() == 72 << 20);
}

// =======================================================================================

KJ_TEST("Server: JS RPC over HTTP connections") {
  // Test that we can send RPC over an ExternalServer pointing back to our own loopback socket,
  // as long as both are configured with a `capnpConnectHost`.

  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2024-02-23",
          compatibilityFlags = ["experimental"],
          modules = [
            ( name = "main.js",
              esModule =
                `import {WorkerEntrypoint} from "cloudflare:workers";
                `export default {
                `  async fetch(request, env) {
                `    return new Response("got: " + await env.OUT.frob(3, 11));
                `  }
                `}
                `export class MyRpc extends WorkerEntrypoint {
                `  async frob(a, b) { return a * b + 2; }
                `}
            )
          ],
          bindings = [( name = "OUT", service = "outbound")]
        )
      ),
      (name = "outbound", external = (address = "loopback", http = (capnpConnectHost = "cappy")))
    ],
    sockets = [
      ( name = "main", address = "test-addr", service = "hello" ),
      ( name = "alt1", address = "loopback",
        service = (name = "hello", entrypoint = "MyRpc"),
        http = (capnpConnectHost = "cappy")),
    ]
  ))"_kj);

  test.server.allowExperimental();
  test.start();

  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "got: 35");
}

KJ_TEST("Server: UDP RPC over HTTP connections") {
  TestServer test(R"((
    services = [
      ( name = "worker",
        worker = (
          compatibilityDate = "2024-02-23",
          compatibilityFlags = ["udp_ingress"],
          modules = [(
            name = "main.js",
            esModule =
              `export default {
              `  async connect(socket) {
              `    const { value } = await socket.readable.getReader().read();
              `    await socket.writable.getWriter().write(value);
              `  }
              `}
          )]
        )
      ),
      (name = "outbound", external = (address = "loopback", http = (capnpConnectHost = "cappy")))
    ],
    sockets = [
      ( name = "rpc", address = "loopback", service = "worker",
        http = (capnpConnectHost = "cappy")),
      ( name = "udp", address = "udp-address", service = "outbound", udp = ()),
    ]
  ))"_kj);

  test.start();

  test.sendUdp("udp-address", "peer:1234", "hello"_kjb);
  auto response = test.receiveUdp("udp-address");
  KJ_EXPECT(response.content.asPtr() == "hello"_kjb);
  KJ_EXPECT(response.destination == "peer:1234");
}

KJ_TEST("Server: a method outside kj's list reaches the Worker only with OTHER_HTTP_METHODS") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2024-04-03",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request) {
                `    return new Response(request.method);
                `  }
                `}
            )
          ]
        )
      ),
    ],
    sockets = [
      ( name = "main", address = "test-addr", service = "hello" ),
    ]
  ))"_kj);

  test.start();

  auto conn = test.connect("test-addr");
  conn.send(R"(
    BLOCK / HTTP/1.1
    Host: foo

  )"_blockquote);
  // The config enables no autogates, so the gate is on only in the all-autogates variant.
  if (util::Autogate::isEnabled(util::AutogateKey::OTHER_HTTP_METHODS)) {
    conn.recvHttp200("BLOCK");
  } else {
    // (The connection's reader strips \r.)
    conn.recvRegex("HTTP/1\\.1 501 Not Implemented\n[\\s\\S]*");
  }

  // A name with lowercase letters gets 501 with or without the gate.
  auto lowercase = test.connect("test-addr");
  lowercase.send(R"(
    block / HTTP/1.1
    Host: foo

  )"_blockquote);
  lowercase.recvRegex("HTTP/1\\.1 501 Not Implemented\n[\\s\\S]*");
}

KJ_TEST("Server: Entrypoint binding with props") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2024-02-23",
          compatibilityFlags = ["experimental"],
          modules = [
            ( name = "main.js",
              esModule =
                `import {WorkerEntrypoint} from "cloudflare:workers";
                `export default {
                `  async fetch(request, env) {
                `    return new Response("got: " + await env.MyRpc.getProps());
                `  }
                `}
                `export class MyRpc extends WorkerEntrypoint {
                `  getProps() { return this.ctx.props.foo; }
                `}
            )
          ],
          bindings = [
            ( name = "MyRpc",
              service = (
                name = "hello",
                entrypoint = "MyRpc",
                props = (
                  json = `{"foo": 123}
                )
              )
            )
          ]
        )
      ),
    ],
    sockets = [
      ( name = "main", address = "test-addr", service = "hello" ),
    ]
  ))"_kj);

  test.server.allowExperimental();
  test.start();

  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "got: 123");
}

KJ_TEST("Server: ctx.exports self-referential bindings") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2025-02-23",
          compatibilityFlags = ["enable_ctx_exports"],
          modules = [
            ( name = "main.js",
              esModule =
                `import { WorkerEntrypoint, DurableObject, WorkflowEntrypoint } from "cloudflare:workers";
                `export default {
                `  async fetch(request, env, ctx) {
                `    // First set the actor state the old fashion way, to make sure we get
                `    // reconnected to the same actor when using self-referential bindings.
                `    {
                `      let bindingActor = env.NS.get(env.NS.idFromName("qux"));
                `      await bindingActor.setValue(234);
                `    }
                `
                `    let actor = ctx.exports.MyActor.get(ctx.exports.MyActor.idFromName("qux"));
                `    return new Response([
                `      await ctx.exports.MyEntrypoint.foo(123),
                `      await ctx.exports.AnotherEntrypoint.bar(321),
                `      await actor.baz(),
                `      await ctx.exports.default.corge(555),
                `      await actor.grault(456),
                `      ctx.exports.UnconfiguredActor.constructor.name,
                `      await ctx.exports.MyEntrypoint.myProps(),
                `      await ctx.exports.MyEntrypoint({props: {foo: 123, bar: "abc"}}).myProps(),
                `      MyWorkflow in ctx.exports,
                `    ].join(", "));
                `  },
                `  corge(i) { return `corge: ${i}` }
                `}
                `export class MyEntrypoint extends WorkerEntrypoint {
                `  foo(i) { return `foo: ${i}` }
                `  grault(i) { return `grault: ${i}` }
                `  myProps() { return JSON.stringify(this.ctx.props) }
                `}
                `export class AnotherEntrypoint extends WorkerEntrypoint {
                `  bar(i) { return `bar: ${i}` }
                `}
                `export class MyActor extends DurableObject {
                `  setValue(i) { this.value = i; }
                `  baz() { return `baz: ${this.value}` }
                `  grault(i) { return this.ctx.exports.MyEntrypoint.grault(i); }
                `}
                `export class UnconfiguredActor extends DurableObject {
                `  qux(i) { return `qux: ${i}` }
                `}
                `export class MyWorkflow extends WorkflowEntrypoint {}
            )
          ],
          bindings = [
            # A regular binding, just here to make sure it doesn't mess up self-referential
            # channel numbers.
            ( name = "INTERNET", service = "internet" ),

            # Similarly, an actor namespace binding.
            (name = "NS", durableObjectNamespace = "MyActor")
          ],
          durableObjectNamespaces = [
            ( className = "MyActor",
              uniqueKey = "mykey",
            )
          ],
          durableObjectStorage = (inMemory = void)
        )
      ),
    ],
    sockets = [
      ( name = "main", address = "test-addr", service = "hello" ),
    ]
  ))"_kj);

  test.server.allowExperimental();
  test.start();

  auto conn = test.connect("test-addr");
  conn.httpGet200("/",
      "foo: 123, bar: 321, baz: 234, corge: 555, grault: 456, LoopbackDurableObjectClass, "
      "{}, {\"foo\":123,\"bar\":\"abc\"}, false");
}

KJ_TEST("Server: configured Workflow is exposed through ctx.exports") {
  TestServer test(R"((
    services = [
      ( name = "app",
        worker = (
          compatibilityDate = "2025-02-23",
          compatibilityFlags = ["enable_ctx_exports"],
          modules = [
            ( name = "main.js",
              esModule =
                `import { WorkflowEntrypoint } from "cloudflare:workers";
                `export default {
                `  async fetch(request, env, ctx) {
                `    const instance = await ctx.exports.GreetingWorkflow.create({
                `      id: "instance-1",
                `      params: { name: "Ada" },
                `    });
                `    const status = await instance.status();
                `    return new Response([
                `      instance.id,
                `      status.instanceId,
                `      status.actorName,
                `      status.workflowClassName,
                `      status.workflowName,
                `      status.output,
                `      status.restoredOutput,
                `    ].join(" | "));
                `  },
                `};
                `export class GreetingWorkflow extends WorkflowEntrypoint {
                `  run(event) { return `Hello, ${event.payload.name}!`; }
                `}
            )
          ],
          workflowsEngine = (
            actorClass = (name = "engine", entrypoint = "Engine"),
            workflows = [(
              className = "GreetingWorkflow",
              name = "greeting",
              bindingService = (name = "greeting-binding", entrypoint = "WorkflowBinding"),
            )],
          )
        )
      ),
      ( name = "engine",
        worker = (
          compatibilityDate = "2025-02-23",
          compatibilityFlags = ["allow_irrevocable_stub_storage"],
          modules = [
            ( name = "engine.js",
              esModule =
                `import { DurableObject, RpcStub, RpcTarget, restore } from "cloudflare:workers";
                `class GreetingTarget extends RpcTarget {
                `  constructor(prefix) { super(); this.prefix = prefix; }
                `  greet(name) { return `${this.prefix}, ${name}!`; }
                `}
                `export class Engine extends DurableObject {
                `  [restore](params) { return new RpcStub(new GreetingTarget(params.prefix)); }
                `  async execute(instanceId, payload) {
                `    const props = this.ctx.props;
                `    const output = await props.workflowClass.run({ payload }, {});
                `    this.ctx.storage.sql.exec('CREATE TABLE IF NOT EXISTS workflow_test (id INTEGER)');
                `    const stub = await this.ctx.restore({ prefix: "Persisted hello" });
                `    await this.ctx.storage.put("stub", stub);
                `    stub[Symbol.dispose]();
                `    const storedStub = await this.ctx.storage.get("stub");
                `    const restoredOutput = await storedStub.greet(payload.name);
                `    storedStub[Symbol.dispose]();
                `    await this.ctx.storage.delete("stub");
                `    const result = {
                `      instanceId,
                `      actorName: this.ctx.id.name,
                `      workflowClassName: props.workflowClassName,
                `      workflowName: props.workflowName,
                `      output,
                `      restoredOutput,
                `    };
                `    await this.ctx.storage.put("result", result);
                `    return result;
                `  }
                `  status() { return this.ctx.storage.get("result"); }
                `}
            )
          ],
        )
      ),
      ( name = "greeting-binding",
        worker = (
          compatibilityDate = "2025-02-23",
          modules = [
            ( name = "binding.js",
              esModule =
                `import { WorkerEntrypoint } from "cloudflare:workers";
                `export class WorkflowBinding extends WorkerEntrypoint {
                `  async create(options = {}) {
                `    const id = options.id ?? crypto.randomUUID();
                `    const engine = this.env.ENGINE.get(this.env.ENGINE.idFromName(id));
                `    await engine.execute(id, options.params ?? {});
                `    return { id };
                `  }
                `  status(id) {
                `    return this.env.ENGINE.get(this.env.ENGINE.idFromName(id)).status();
                `  }
                `}
            )
          ],
          bindings = [(
            name = "ENGINE",
            durableObjectNamespace = (
              className = "miniflare-workflows-greeting",
              serviceName = "app",
            ),
          )],
          durableObjectStorage = (localDisk = "workflow-storage")
        )
      ),
      ( name = "workflow-storage",
        disk = (path = ".", writable = true)
      ),
    ],
    sockets = [(
      name = "main",
      address = "test-addr",
      service = "app",
    )],
  ))"_kj);

  test.start();
  auto conn = test.connect("test-addr");
  conn.httpGet200("/",
      "instance-1 | instance-1 | instance-1 | GreetingWorkflow | greeting | Hello, Ada! | "
      "Persisted hello, Ada!");
  KJ_EXPECT(test.cwd->exists(kj::Path({"miniflare-workflows-greeting"})));
}

KJ_TEST("Server: configured Workflows share Engine code but isolate namespaces and props") {
  TestServer test(R"((
    services = [
      ( name = "app",
        worker = (
          compatibilityDate = "2025-02-23",
          compatibilityFlags = ["enable_ctx_exports"],
          modules = [
            ( name = "main.js",
              esModule =
                `import { WorkflowEntrypoint } from "cloudflare:workers";
                `export default {
                `  async fetch(request, env, ctx) {
                `    const alpha = await ctx.exports.AlphaWorkflow.create({
                `      id: "shared-id",
                `      params: "one",
                `    });
                `    const beta = await ctx.exports.BetaWorkflow.create({
                `      id: "shared-id",
                `      params: "two",
                `    });
                `    const alphaStatus = await alpha.status();
                `    const betaStatus = await beta.status();
                `    return new Response([
                `      alphaStatus.actorId === betaStatus.actorId ? "same" : "different",
                `      alphaStatus.workflowClassName,
                `      alphaStatus.workflowName,
                `      alphaStatus.output,
                `      betaStatus.workflowClassName,
                `      betaStatus.workflowName,
                `      betaStatus.output,
                `    ].join(" | "));
                `  },
                `};
                `export class AlphaWorkflow extends WorkflowEntrypoint {
                `  run(event) { return `alpha:${event.payload}`; }
                `}
                `export class BetaWorkflow extends WorkflowEntrypoint {
                `  run(event) { return `beta:${event.payload}`; }
                `}
            )
          ],
          workflowsEngine = (
            actorClass = (name = "engine", entrypoint = "Engine"),
            workflows = [
              ( className = "AlphaWorkflow",
                name = "alpha",
                bindingService = (name = "alpha-binding", entrypoint = "WorkflowBinding"),
              ),
              ( className = "BetaWorkflow",
                name = "beta",
                bindingService = (name = "beta-binding", entrypoint = "WorkflowBinding"),
              ),
            ],
          )
        )
      ),
      ( name = "engine",
        worker = (
          compatibilityDate = "2025-02-23",
          modules = [
            ( name = "engine.js",
              esModule =
                `import { DurableObject } from "cloudflare:workers";
                `export class Engine extends DurableObject {
                `  async execute(payload) {
                `    const props = this.ctx.props;
                `    const result = {
                `      actorId: this.ctx.id.toString(),
                `      workflowClassName: props.workflowClassName,
                `      workflowName: props.workflowName,
                `      output: await props.workflowClass.run({ payload }, {}),
                `    };
                `    await this.ctx.storage.put("result", result);
                `    return result;
                `  }
                `  status() { return this.ctx.storage.get("result"); }
                `}
            )
          ],
        )
      ),
      ( name = "alpha-binding",
        worker = (
          compatibilityDate = "2025-02-23",
          modules = [
            ( name = "binding.js",
              esModule =
                `import { WorkerEntrypoint } from "cloudflare:workers";
                `export class WorkflowBinding extends WorkerEntrypoint {
                `  async create(options = {}) {
                `    const id = options.id ?? crypto.randomUUID();
                `    await this.env.ENGINE.get(this.env.ENGINE.idFromName(id)).execute(options.params);
                `    return { id };
                `  }
                `  status(id) {
                `    return this.env.ENGINE.get(this.env.ENGINE.idFromName(id)).status();
                `  }
                `}
            )
          ],
          bindings = [(
            name = "ENGINE",
            durableObjectNamespace = (
              className = "miniflare-workflows-alpha",
              serviceName = "app",
            ),
          )],
          durableObjectStorage = (localDisk = "alpha-storage")
        )
      ),
      ( name = "beta-binding",
        worker = (
          compatibilityDate = "2025-02-23",
          modules = [
            ( name = "binding.js",
              esModule =
                `import { WorkerEntrypoint } from "cloudflare:workers";
                `export class WorkflowBinding extends WorkerEntrypoint {
                `  async create(options = {}) {
                `    const id = options.id ?? crypto.randomUUID();
                `    await this.env.ENGINE.get(this.env.ENGINE.idFromName(id)).execute(options.params);
                `    return { id };
                `  }
                `  status(id) {
                `    return this.env.ENGINE.get(this.env.ENGINE.idFromName(id)).status();
                `  }
                `}
            )
          ],
          bindings = [(
            name = "ENGINE",
            durableObjectNamespace = (
              className = "miniflare-workflows-beta",
              serviceName = "app",
            ),
          )],
          durableObjectStorage = (localDisk = "beta-storage")
        )
      ),
      ( name = "alpha-storage",
        disk = (path = "alpha-storage", writable = true)
      ),
      ( name = "beta-storage",
        disk = (path = "beta-storage", writable = true)
      ),
    ],
    sockets = [(
      name = "main",
      address = "test-addr",
      service = "app",
    )],
  ))"_kj);

  test.cwd->openSubdir(kj::Path({"alpha-storage"}), kj::WriteMode::CREATE);
  test.cwd->openSubdir(kj::Path({"beta-storage"}), kj::WriteMode::CREATE);
  test.start();
  auto conn = test.connect("test-addr");
  conn.httpGet200(
      "/", "different | AlphaWorkflow | alpha | alpha:one | BetaWorkflow | beta | beta:two");
  KJ_EXPECT(test.cwd->exists(kj::Path({"alpha-storage", "miniflare-workflows-alpha"})));
  KJ_EXPECT(test.cwd->exists(kj::Path({"beta-storage", "miniflare-workflows-beta"})));
}

KJ_TEST("Server: ctx.exports channels handle interleaved Workflow and WorkerEntrypoint exports") {
  TestServer test(R"((
    services = [
      ( name = "app",
        worker = (
          compatibilityDate = "2025-02-23",
          compatibilityFlags = ["enable_ctx_exports"],
          modules = [
            ( name = "main.js",
              esModule =
                `import { WorkerEntrypoint, WorkflowEntrypoint } from "cloudflare:workers";
                `export default {
                `  async fetch(request, env, ctx) {
                `    const instance = await ctx.exports.BWorkflow.create({ id: "channel-id" });
                `    return new Response([
                `      await ctx.exports.AEntry.value(),
                `      (await instance.status()).output,
                `      await ctx.exports.CEntry.value(),
                `    ].join(" | "));
                `  },
                `};
                `export class AEntry extends WorkerEntrypoint {
                `  value() { return "AEntry"; }
                `}
                `export class BWorkflow extends WorkflowEntrypoint {
                `  run() { return "BWorkflow"; }
                `}
                `export class CEntry extends WorkerEntrypoint {
                `  value() { return "CEntry"; }
                `}
            )
          ],
          workflowsEngine = (
            actorClass = (name = "engine", entrypoint = "Engine"),
            workflows = [(
              className = "BWorkflow",
              name = "channel-workflow",
              bindingService = (name = "workflow-binding", entrypoint = "WorkflowBinding"),
            )],
          )
        )
      ),
      ( name = "engine",
        worker = (
          compatibilityDate = "2025-02-23",
          modules = [
            ( name = "engine.js",
              esModule =
                `import { DurableObject } from "cloudflare:workers";
                `export class Engine extends DurableObject {
                `  async execute() {
                `    const result = { output: await this.ctx.props.workflowClass.run({}, {}) };
                `    await this.ctx.storage.put("result", result);
                `    return result;
                `  }
                `  status() { return this.ctx.storage.get("result"); }
                `}
            )
          ],
        )
      ),
      ( name = "workflow-binding",
        worker = (
          compatibilityDate = "2025-02-23",
          modules = [
            ( name = "binding.js",
              esModule =
                `import { WorkerEntrypoint } from "cloudflare:workers";
                `export class WorkflowBinding extends WorkerEntrypoint {
                `  async create(options = {}) {
                `    const id = options.id ?? crypto.randomUUID();
                `    await this.env.ENGINE.get(this.env.ENGINE.idFromName(id)).execute();
                `    return { id };
                `  }
                `  status(id) {
                `    return this.env.ENGINE.get(this.env.ENGINE.idFromName(id)).status();
                `  }
                `}
            )
          ],
          bindings = [(
            name = "ENGINE",
            durableObjectNamespace = (
              className = "miniflare-workflows-channel-workflow",
              serviceName = "app",
            ),
          )],
          durableObjectStorage = (localDisk = "workflow-storage")
        )
      ),
      ( name = "workflow-storage",
        disk = (path = ".", writable = true)
      ),
    ],
    sockets = [(
      name = "main",
      address = "test-addr",
      service = "app",
    )],
  ))"_kj);

  test.start();
  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "AEntry | BWorkflow | CEntry");
}

KJ_TEST("Server: unconfigured Workflow remains absent from ctx.exports") {
  TestServer test(R"((
    services = [
      ( name = "app",
        worker = (
          compatibilityDate = "2025-02-23",
          compatibilityFlags = ["enable_ctx_exports"],
          modules = [
            ( name = "main.js",
              esModule =
                `import { WorkflowEntrypoint } from "cloudflare:workers";
                `export default {
                `  fetch(request, env, ctx) {
                `    return new Response([
                `      typeof ctx.exports.ConfiguredWorkflow.create,
                `      "UnconfiguredWorkflow" in ctx.exports,
                `    ].join(" | "));
                `  },
                `};
                `export class ConfiguredWorkflow extends WorkflowEntrypoint {}
                `export class UnconfiguredWorkflow extends WorkflowEntrypoint {}
            )
          ],
          workflowsEngine = (
            actorClass = (name = "engine", entrypoint = "Engine"),
            workflows = [(
              className = "ConfiguredWorkflow",
              name = "configured",
              bindingService = (name = "workflow-binding", entrypoint = "WorkflowBinding"),
            )],
          )
        )
      ),
      ( name = "engine",
        worker = (
          compatibilityDate = "2025-02-23",
          modules = [
            ( name = "engine.js",
              esModule =
                `import { DurableObject } from "cloudflare:workers";
                `export class Engine extends DurableObject {}
            )
          ],
        )
      ),
      ( name = "workflow-binding",
        worker = (
          compatibilityDate = "2025-02-23",
          modules = [
            ( name = "binding.js",
              esModule =
                `import { WorkerEntrypoint } from "cloudflare:workers";
                `export class WorkflowBinding extends WorkerEntrypoint {}
            )
          ],
          bindings = [(
            name = "ENGINE",
            durableObjectNamespace = (
              className = "miniflare-workflows-configured",
              serviceName = "app",
            ),
          )],
          durableObjectStorage = (localDisk = "workflow-storage")
        )
      ),
      ( name = "workflow-storage",
        disk = (path = ".", writable = true)
      ),
    ],
    sockets = [(
      name = "main",
      address = "test-addr",
      service = "app",
    )],
  ))"_kj);

  test.start();
  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "function | false");
}

KJ_TEST("Server: Workflow configuration validates binding services and names") {
  TestServer test(R"((
    services = [
      ( name = "app",
        worker = (
          compatibilityDate = "2025-02-23",
          compatibilityFlags = ["enable_ctx_exports"],
          modules = [(
            name = "main.js",
            esModule =
              `import { DurableObject, WorkflowEntrypoint } from "cloudflare:workers";
              `export class TestWorkflow extends WorkflowEntrypoint {}
              `export class InvalidWorkflow extends WorkflowEntrypoint {}
              `export class MissingBindingWorkflow extends WorkflowEntrypoint {}
              `export class CollidingWorkflow extends WorkflowEntrypoint {}
              `export class BindingWorkflow extends WorkflowEntrypoint {}
              `export class UsesWorkflowBinding extends WorkflowEntrypoint {}
              `class CollidingObject extends DurableObject {}
              `export { CollidingObject as "miniflare-workflows-colliding" };
          )],
          workflowsEngine = (
            actorClass = (name = "engine", entrypoint = "Engine"),
            workflows = [
              (
                className = "TestWorkflow",
                name = "test",
                bindingService = (name = "binding", entrypoint = "WorkflowBinding"),
              ),
              (
                className = "InvalidWorkflow",
                name = "invalid/name",
                bindingService = (name = "binding", entrypoint = "WorkflowBinding"),
              ),
              (
                className = "MissingBindingWorkflow",
                name = "missing-binding",
                bindingService = (name = "binding", entrypoint = "BindingObject"),
              ),
              (
                className = "CollidingWorkflow",
                name = "colliding",
                bindingService = (name = "binding", entrypoint = "WorkflowBinding"),
              ),
              (
                className = "UsesWorkflowBinding",
                name = "workflow-binding",
                bindingService = (name = "app", entrypoint = "BindingWorkflow"),
              ),
            ],
          )
        )
      ),
      ( name = "engine",
        worker = (
          compatibilityDate = "2025-02-23",
          modules = [(
            name = "engine.js",
            esModule =
              `import { DurableObject } from "cloudflare:workers";
              `export class Engine extends DurableObject {}
          )],
        )
      ),
      ( name = "binding",
        worker = (
          compatibilityDate = "2025-02-23",
          modules = [(
            name = "binding.js",
            esModule =
              `import { DurableObject, WorkerEntrypoint } from "cloudflare:workers";
              `export class WorkflowBinding extends WorkerEntrypoint {}
              `export class BindingObject extends DurableObject {}
          )],
          durableObjectStorage = (inMemory = void)
        )
      ),
    ],
  ))"_kj);

  test.expectErrors(R"(
    Worker service "app" configures Workflow name "invalid/name" containing a path separator.
    service app: Workflow "test"'s bindingService Worker must configure durableObjectStorage.localDisk; in-memory and absent storage are unsupported.
    service app: Workflow "missing-binding"'s bindingService Worker does not export WorkerEntrypoint "BindingObject".
    service app: Workflow "colliding" namespace "miniflare-workflows-colliding" conflicts with an exported Durable Object class.
    service app: Workflow "workflow-binding"'s bindingService Worker does not export WorkerEntrypoint "BindingWorkflow".
  )"_blockquote);
}

KJ_TEST("Server: Workflow namespace key cannot collide with a Durable Object") {
  TestServer test(R"((
    services = [
      ( name = "app",
        worker = (
          compatibilityDate = "2025-02-23",
          compatibilityFlags = ["enable_ctx_exports"],
          modules = [(
            name = "main.js",
            esModule =
              `import { WorkflowEntrypoint } from "cloudflare:workers";
              `export class TestWorkflow extends WorkflowEntrypoint {}
          )],
          workflowsEngine = (
            actorClass = (name = "engine", entrypoint = "Engine"),
            workflows = [(
              className = "TestWorkflow",
              name = "test",
              bindingService = (name = "binding", entrypoint = "WorkflowBinding"),
            )],
          )
        )
      ),
      ( name = "engine",
        worker = (
          compatibilityDate = "2025-02-23",
          modules = [(
            name = "engine.js",
            esModule =
              `import { DurableObject } from "cloudflare:workers";
              `export class Engine extends DurableObject {}
          )],
          durableObjectNamespaces = [(
            className = "Engine",
            uniqueKey = "miniflare-workflows-test",
          )],
          durableObjectStorage = (inMemory = void)
        )
      ),
      ( name = "binding",
        worker = (
          compatibilityDate = "2025-02-23",
          modules = [(
            name = "binding.js",
            esModule =
              `import { WorkerEntrypoint } from "cloudflare:workers";
              `export class WorkflowBinding extends WorkerEntrypoint {}
          )],
          durableObjectStorage = (localDisk = "workflow-storage")
        )
      ),
      ( name = "workflow-storage",
        disk = (path = ".", writable = true)
      ),
    ],
  ))"_kj);

  test.expectErrors(R"(
    Workflow ActorNamespace key "miniflare-workflows-test" conflicts with a Durable Object namespace unique key.
  )"_blockquote);
}

KJ_TEST("Server: Workflow engine configuration is checked field by field") {
  TestServer test(R"((
    services = [
      ( name = "app",
        worker = (
          compatibilityDate = "2025-02-23",
          compatibilityFlags = ["enable_ctx_exports"],
          modules = [(
            name = "main.js",
            esModule =
              `import { WorkflowEntrypoint } from "cloudflare:workers";
              `export class A extends WorkflowEntrypoint {}
          )],
          workflowsEngine = (
            workflows = [
              (className = "", name = ""),
              (className = "A", name = "a"),
              (className = "A", name = "a", bindingService = (name = "app")),
            ],
          )
        )
      ),
    ],
  ))"_kj);

  test.expectErrors(R"(
    Worker service "app"'s workflowsEngine is missing actorClass.
    Worker service "app" configures a Workflow without className.
    Worker service "app" configures a Workflow without name.
    Worker service "app"'s Workflow "" is missing bindingService.
    Worker service "app"'s Workflow "a" is missing bindingService.
    Worker service "app" configures multiple Workflows for class "A".
    Worker service "app" configures multiple Workflows named "a".
  )"_blockquote);
}

KJ_TEST("Server: loopback binding calls accept version property") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2025-08-01",
          compatibilityFlags = ["enable_ctx_exports", "enable_version_api"],
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env, ctx) {
                `    const serviceVersions = await Promise.all([
                `      ctx.exports.default({ version: {} }),
                `      ctx.exports.default({ version: { cohort: null } }),
                `      ctx.exports.default({ version: { cohort: "test" } }),
                `      ctx.exports.default({ props: {}, version: { cohort: "test" } }),
                `    ].map(service => service.version));
                `    if (serviceVersions.every(version => version === this.version)) {
                `      return new Response(serviceVersions[0]);
                `    }
                `    return new Response(null, { status: 500 });
                `  },
                `  get version() { return "constant"; },
                `}
            )
          ],
        )
      ),
    ],
    sockets = [
      ( name = "main", address = "test-addr", service = "hello" ),
    ]
  ))"_kj);

  test.server.allowExperimental();
  test.start();

  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "constant");
}

// =======================================================================================

// TODO(beta): Test TLS (send and receive)
// TODO(beta): Test CLI overrides

KJ_TEST("Server: compressed event streams flush while other responses stay buffered") {
  TestServer test(singleWorker(R"((
    compatibilityDate = "2024-04-29",
    modules = [
      ( name = "main.js",
        esModule =
          `const event = new TextEncoder().encode("data: first\n\n");
          `export default {
          `  async fetch(request, env, ctx) {
          `    const [kind, encoding] = new URL(request.url).pathname.slice(1).split("/");
          `    const stream = new TransformStream();
          `    const writer = stream.writable.getWriter();
          `    ctx.waitUntil((async () => {
          `      await writer.write(event);
          `      await fetch("http://sse-gate/release/" + kind + "/" + encoding);
          `      await writer.close();
          `    })());
          `    return new Response(stream.readable, { headers: {
          `      "Content-Type": kind === "events"
          `          ? "Text/Event-Stream; charset=utf-8"
          `          : "text/plain",
          `      "Content-Encoding": encoding,
          `    }});
          `  }
          `}
      )
    ]
  ))"_kj));

  test.start();
  auto& waitScope = test.getWaitScope();
  enum class ExpectedDelivery { BEFORE_STREAM_END, AFTER_STREAM_END };
  auto expectDelivery = [&]<typename Decompressor>(kj::StringPtr kind, kj::StringPtr encoding,
                            ExpectedDelivery expectedDelivery) {
    auto connection = test.connect("test-addr");
    kj::HttpHeaderTable headerTable;
    kj::HttpHeaders headers(headerTable);
    headers.setPtr(kj::HttpHeaderId::HOST, "foo");
    auto client = kj::newHttpClient(headerTable, connection.getStream());
    auto path = kj::str("/", kind, "/", encoding);
    auto response = client->request(kj::HttpMethod::GET, path, headers).response.wait(waitScope);
    KJ_ASSERT(response.statusCode == 200);

    auto gate = test.receiveInternetSubrequest("sse-gate");
    gate.recv(kj::str("GET /release/", kind, "/", encoding, " HTTP/1.1\nHost: sse-gate\n\n"));

    constexpr auto expected = "data: first\n\n"_kj;
    Decompressor decoded(*response.body);
    kj::byte buffer[expected.size()]{};
    auto firstEvent = decoded.tryRead(buffer, expected.size(), expected.size());
    bool deliveredBeforeEnd = firstEvent.poll(waitScope);

    gate.send(R"(
      HTTP/1.1 204 No Content
      Content-Length: 0

    )"_blockquote);

    KJ_EXPECT(deliveredBeforeEnd == (expectedDelivery == ExpectedDelivery::BEFORE_STREAM_END));
    KJ_EXPECT(firstEvent.wait(waitScope) == expected.size());
    KJ_EXPECT(kj::arrayPtr(buffer) == expected.asBytes());
    KJ_EXPECT(decoded.readAllBytes().wait(waitScope).size() == 0);
  };

  expectDelivery.template operator()<kj::GzipAsyncInputStream>(
      "events", "gzip", ExpectedDelivery::BEFORE_STREAM_END);
  expectDelivery.template operator()<kj::BrotliAsyncInputStream>(
      "events", "br", ExpectedDelivery::BEFORE_STREAM_END);
  expectDelivery.template operator()<kj::GzipAsyncInputStream>(
      "text", "gzip", ExpectedDelivery::AFTER_STREAM_END);
  expectDelivery.template operator()<kj::BrotliAsyncInputStream>(
      "text", "br", ExpectedDelivery::AFTER_STREAM_END);
}

KJ_TEST("Server: encodeResponseBody: manual option") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    // Make a subrequest with encodeResponseBody: "manual"
                `    let response = await fetch("http://subhost/foo", {
                `      encodeResponseBody: "manual"
                `    });
                `
                `    // Get the raw bytes, which should not be decompressed
                `    let rawBytes = await response.arrayBuffer();
                `    let decoder = new TextDecoder();
                `    let rawText = decoder.decode(rawBytes);
                `
                `    return new Response(
                `      "Content-Encoding: " + response.headers.get("Content-Encoding") + "\n" +
                `      "Raw content: " + rawText
                `    );
                `  }
                `}
            )
          ]
        )
      )
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.start();
  auto conn = test.connect("test-addr");
  conn.sendHttpGet("/");

  auto subreq = test.receiveInternetSubrequest("subhost");
  subreq.recv(R"(
    GET /foo HTTP/1.1
    Host: subhost

  )"_blockquote);

  // Send a response with Content-Encoding: gzip, but the body is not actually
  // compressed - it's just "fake-gzipped-content" as plain text
  subreq.send(R"(
    HTTP/1.1 200 OK
    Content-Length: 20
    Content-Encoding: gzip

    fake-gzipped-content
  )"_blockquote);

  // Verify that:
  // 1. The Content-Encoding header was preserved
  // 2. The body was not decompressed (we get the raw "fake-gzipped-content")
  conn.recvHttp200(R"(
    Content-Encoding: gzip
    Raw content: fake-gzipped-content)"_blockquote);
}

KJ_TEST("Server: encodeResponseBody: manual pass-through") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    // Make a subrequest with encodeResponseBody: "manual" and pass through the response
                `    return fetch("http://subhost/foo", {
                `      encodeResponseBody: "manual"
                `    });
                `  }
                `}
            )
          ]
        )
      )
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.start();
  auto conn = test.connect("test-addr");
  conn.sendHttpGet("/");

  auto subreq = test.receiveInternetSubrequest("subhost");
  subreq.recv(R"(
    GET /foo HTTP/1.1
    Host: subhost

  )"_blockquote);

  // Send a response with Content-Encoding: gzip, but the body is not actually
  // compressed - it's just "fake-gzipped-content" as plain text
  subreq.send(R"(
    HTTP/1.1 200 OK
    Content-Length: 20
    Content-Encoding: gzip

    fake-gzipped-content
  )"_blockquote);

  // Verify that the response is passed through verbatim, with:
  // 1. The Content-Encoding header preserved
  // 2. The body not decompressed
  // 3. The body not re-encoded
  conn.recv(R"(
    HTTP/1.1 200 OK
    Content-Length: 20
    Content-Encoding: gzip

    fake-gzipped-content)"_blockquote);
}

KJ_TEST("Server: Catch websocket server errors") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2025-04-01",
          modules = [
            ( name = "main.js",
              esModule =
               ` export default {
               `   async fetch(request) {
               `     try {
               `        return await handleRequest(request)
               `     } catch (e) {
               `        console.log("eerrrrr", e)
               `        return new Response("ok")
               `     }
               `   }
               ` }
               `
               ` let lastError = "none";
               `
               ` async function handleRequest(request) {
               `   const upgradeHeader = request.headers.get('Upgrade');
               `   if (!upgradeHeader || upgradeHeader !== 'websocket') {
               `       return new Response('Expected Upgrade: websocket' , { status: 426 });
               `   }
               `
               `   const webSocketPair = new WebSocketPair();
               `   const [client, server] = Object.values(webSocketPair);
               `
               `   server.accept();
               `   server.addEventListener('message', event => {
               `       if (event.data === "getLastError") {
               `         server.send(lastError)
               `       } else {
               `         let msg = event.data
               `         server.send(msg)
               `       }
               `   });
               `
               `   server.addEventListener('error', event => {
               `     lastError = event.message;
               `   });
               `
               `   return new Response(null, {
               `       status: 101,
               `       webSocket: client,
               `   });
               ` }
            )
          ]
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  class NotVeryGoodEntropySource: public kj::EntropySource {
   public:
    void generate(kj::ArrayPtr<byte> buffer) override {
      buffer.fill('4');
    }
  };

  KJ_EXPECT_LOG(ERROR,
      "jsg.Error: WebSocket protocol error; protocolError.statusCode = 1009; protocolError.description = Message is too large: 34603008 > 33554432");
  test.start();
  auto& waitScope = test.getWaitScope();

  kj::HttpHeaderTable headerTable;
  NotVeryGoodEntropySource entropySource;
  kj::HttpHeaders headers(headerTable);
  headers.setPtr(kj::HttpHeaderId::HOST, "foo");
  headers.setPtr(kj::HttpHeaderId::UPGRADE, "websocket");
  {
    auto wsConn = test.connect("test-addr");
    auto client = kj::newHttpClient(
        headerTable, wsConn.getStream(), kj::HttpClientSettings{.entropySource = entropySource});
    auto res = client->openWebSocket("/", headers).wait(waitScope);
    KJ_ASSERT(res.statusCode == 101, res.statusCode, res.statusText);
    auto ws = kj::mv(res.webSocketOrBody.get<kj::Own<kj::WebSocket>>());
    const auto smallMessage = kj::str("hello");
    ws->send(smallMessage).wait(waitScope);
    auto smallResponse = ws->receive().wait(waitScope);
    KJ_EXPECT(smallResponse.get<kj::String>() == smallMessage);
    const auto bigMessage = kj::heapArray<kj::byte>(33 * 1024 * 1024);
    auto sendProm =
        kj::evalNow([&]() { return ws->send(bigMessage); }).catch_([](kj::Exception ex) {});
    // Message is too big; we should close the connection.
    auto msg = ws->receive().wait(waitScope);
    sendProm.wait(waitScope);
    auto& resp = msg.get<kj::WebSocket::Close>();
    KJ_EXPECT(resp.code == 1009);  // WebSocket-ese for "message too large"
  }
  {
    auto wsConn = test.connect("test-addr");
    headers.setPtr(kj::HttpHeaderId::HOST, "foo");
    headers.setPtr(kj::HttpHeaderId::UPGRADE, "websocket");
    auto client = kj::newHttpClient(
        headerTable, wsConn.getStream(), kj::HttpClientSettings{.entropySource = entropySource});
    auto res = client->openWebSocket("/", headers).wait(waitScope);
    KJ_ASSERT(res.statusCode == 101, res.statusCode, res.statusText);
    auto ws = kj::mv(res.webSocketOrBody.get<kj::Own<kj::WebSocket>>());
    const auto query = kj::str("getLastError");
    ws->send(query).wait(waitScope);
    auto response = ws->receive().wait(waitScope);

    kj::StringPtr responseString = response.get<kj::String>();
    KJ_EXPECT(responseString.find("1009"_kjc) != kj::none, responseString);  // Error code
    KJ_EXPECT(responseString.find("Message is too large"_kjc) != kj::none, responseString);
    ws->close(1000, "").wait(waitScope);
  }
}

KJ_TEST("Server: Durable Object facets") {
  kj::StringPtr config = R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2026-04-01",
          modules = [
            ( name = "main.js",
              esModule =
                `import { DurableObject } from "cloudflare:workers";
                `export default {
                `  async fetch(request, env, ctx) {
                `    let id = ctx.exports.MyActorClass.idFromName("name");
                `    let actor = ctx.exports.MyActorClass.get(id);
                `    return await actor.fetch(request);
                `  }
                `}
                `export class MyActorClass extends DurableObject {
                `  async fetch(request) {
                `    let results = [];
                `
                `    if (request.url.endsWith("/part1")) {
                `      let foo = this.ctx.facets.get("foo",
                `          () => ({class: this.ctx.exports.CounterFacet, id: "abc"}));
                `      results.push(await foo.increment(true));  // increments foo
                `      results.push(await foo.increment());  // increments foo
                `      results.push(await foo.increment());  // increments foo
                `      await foo.assertId("abc");
                `
                `      let bar = this.ctx.facets.get("bar", () => ({class: this.env.NESTED}));
                `      results.push(await bar.increment("foo", true));  // increments bar.foo
                `      results.push(await bar.increment("bar", true));  // increments bar.bar
                `      results.push(await bar.increment("foo"));        // increments bar.foo
                `      await bar.assertId(this.ctx.id.toString());
                `
                `      // Get foo again to make sure we get the same object.
                `      let foo2 = this.ctx.facets.get("foo", () => {
                `        throw new Error("callback should not be called when already running");
                `      });
                `      results.push(await foo2.increment());  // increments foo
                `      results.push(await foo.increment());   // increments foo
                `      await foo.assertId("abc");
                `    } else if (request.url.endsWith("/part2")) {
                `      let callbackCount = 0;
                `
                `      // Get in a different order from before to make sure ID assignment is
                `      // consistent.
                `      let bar = this.ctx.facets.get("bar", () => {
                `        ++callbackCount;
                `        return {class: this.env.NESTED};
                `      });
                `      results.push(await bar.increment("bar", true));  // increments bar.bar
                `      results.push(await bar.increment("foo", true));  // increments bar.foo
                `      let foo = this.ctx.facets.get("foo", async () => {
                `        await Promise.resolve();  // prove that callback can be async
                `        ++callbackCount;
                `        return {class: this.env.COUNTER, id: "abc"};
                `      });
                `      results.push(await foo.increment(true));  // increments foo
                `
                `      if (callbackCount !== 2) {
                `        throw new Error(`callbackCount = ${callbackCount} (expected 2)`);
                `      }
                `
                `      // Force "foo" to abort, so we can start it up with a different class.
                `      this.ctx.facets.abort("foo", new Error("test abort facet"));
                `
                `      let foo2 = this.ctx.facets.get(
                `          "foo", () => ({class: this.env.EXFILTRATOR, id: "abc"}));
                `      results.push(await foo2.exfiltrate());
                `
                `      try {
                `        await foo.increment();
                `        throw new Error("broken stub didn't throw?");
                `      } catch (err) {
                `        if (err.message != "test abort facet") {
                `          throw err;
                `        }
                `      }
                `
                `      // Delete bar, which recursively deletes its children.
                `      this.ctx.facets.delete("bar");
                `
                `      // Delete a facet name that never existed, to make sure this doesn't throw.
                `      this.ctx.facets.delete("no-such-facet-ever");
                `    } else if (request.url.endsWith("/props")) {
                `      results.push(JSON.stringify(this.ctx.props));
                `
                `      let prop1 = this.ctx.facets.get("prop1",
                `          () => ({class: this.env.COUNTER, id: "abc"}));
                `      results.push(await prop1.myProps());
                `
                `      let prop2 = this.ctx.facets.get("prop2",
                `          () => ({class: this.ctx.exports.CounterFacet, id: "abc"}));
                `      results.push(await prop2.myProps());
                `
                `      let prop3 = this.ctx.facets.get("prop3",
                `          () => ({class: this.ctx.exports.CounterFacet({props: {bProp: 321}}),
                `                  id: "abc"}));
                `      results.push(await prop3.myProps());
                `
                `      let prop4 = this.ctx.facets.get("prop4",
                `          () => ({class: this.ctx.exports.MyActorClass, id: "abc"}));
                `      results.push(await prop4.mainClassProps());
                `
                `      let prop5 = this.ctx.facets.get("prop5",
                `          () => ({class: this.ctx.exports.MyActorClass({props: {cProp: 555}}),
                `                  id: "abc"}));
                `      results.push(await prop5.mainClassProps());
                `    } else {
                `      throw new Error(`bad url: ${request.url}`);
                `    }
                `
                `    return new Response(results.join(" "));
                `  }
                `  mainClassProps() { return JSON.stringify(this.ctx.props) }
                `}
                `export class CounterFacet extends DurableObject {
                `  async increment(first) {
                `    let storedI = (await this.ctx.storage.get("value")) || 0;
                `    if (first) {
                `      this.i = storedI;
                `    } else if (this.i != storedI) {
                `      throw new Error("inconsistent stored value ${storedI} != ${this.i}");
                `    }
                `    this.ctx.storage.put("value", this.i + 1);
                `    return this.i++;
                `  }
                `  assertId(id) {
                `    if (this.ctx.id.toString() != id) {
                `      throw new Error(`Wrong ID, expected ${id}, got ${this.ctx.id}`);
                `    }
                `  }
                `  myProps() { return JSON.stringify(this.ctx.props) }
                `}
                `export class NestedFacet extends DurableObject {
                `  increment(name, first) {
                `    let facet = this.ctx.facets.get(name, () => ({class: this.env.COUNTER}));
                `    return facet.increment(first);
                `  }
                `  assertId(id) {
                `    if (this.ctx.id.toString() != id) {
                `      throw new Error(`Wrong ID, expected ${id}, got ${this.ctx.id}`);
                `    }
                `  }
                `}
                `export class ExfiltrationFacet extends DurableObject {
                `  exfiltrate() {
                `    return this.ctx.storage.get("value");
                `  }
                `}
            )
          ],
          bindings = [
            ( name = "COUNTER",
              durableObjectClass = (
                name = "hello",
                entrypoint = "CounterFacet",
                props = (
                  json = `{"aProp": 123}
                )
              )
            ),
            (name = "NESTED", durableObjectClass = (name = "hello", entrypoint = "NestedFacet")),
            ( name = "EXFILTRATOR",
              durableObjectClass = (name = "hello", entrypoint = "ExfiltrationFacet") )
          ],
          durableObjectNamespaces = [
            ( className = "MyActorClass",
              uniqueKey = "mykey",
            )
          ],
          durableObjectStorage = (localDisk = "my-disk")
        )
      ),
      ( name = "my-disk",
        disk = (
          path = "../../do-storage",
          writable = true,
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj;

  // Create a directory outside of the test scope which we can use across multiple TestServers.
  auto dir = newSharedDirectory();

  {
    TestServer test(config);

    // Link our directory into the test filesystem.
    test.root.symlink(kj::Path({"do-storage"_kj}), dir.path, kj::WriteMode::CREATE);

    test.server.allowExperimental();
    test.start();
    auto conn = test.connect("test-addr");
    conn.httpGet200("/part1", "0 1 2 0 0 1 3 4");
  }

  // Verify the expected files exist.
  auto nsDir = dir->openSubdir(kj::Path({"mykey"}));
  KJ_EXPECT(nsDir->exists(
      kj::Path({"3652ef6221834806dc8df802d1d216e27b7d07e0a6b7adf6cfdaeec90f06459a.sqlite"})));
  KJ_EXPECT(nsDir->exists(
      kj::Path({"3652ef6221834806dc8df802d1d216e27b7d07e0a6b7adf6cfdaeec90f06459a.1.sqlite"})));
  KJ_EXPECT(nsDir->exists(
      kj::Path({"3652ef6221834806dc8df802d1d216e27b7d07e0a6b7adf6cfdaeec90f06459a.2.sqlite"})));
  KJ_EXPECT(nsDir->exists(
      kj::Path({"3652ef6221834806dc8df802d1d216e27b7d07e0a6b7adf6cfdaeec90f06459a.3.sqlite"})));
  KJ_EXPECT(nsDir->exists(
      kj::Path({"3652ef6221834806dc8df802d1d216e27b7d07e0a6b7adf6cfdaeec90f06459a.4.sqlite"})));
  KJ_EXPECT(nsDir->exists(
      kj::Path({"3652ef6221834806dc8df802d1d216e27b7d07e0a6b7adf6cfdaeec90f06459a.facets"})));

  // We should only have created four child facets (foo, bar, bar.foo, bar.bar). No ID 5 should
  // exist.
  KJ_EXPECT(!nsDir->exists(
      kj::Path({"3652ef6221834806dc8df802d1d216e27b7d07e0a6b7adf6cfdaeec90f06459a.5.sqlite"})));

  // We didn't create any other durable objects in the namespace. All files in the namespace should
  // be prefixed with our one DO ID, except for metadata.sqlite (the per-namespace alarm scheduler).
  for (auto& name: nsDir->listNames()) {
    KJ_EXPECT(
        name.startsWith("3652ef6221834806dc8df802d1d216e27b7d07e0a6b7adf6cfdaeec90f06459a.") ||
            name.startsWith("metadata.sqlite"),
        "unexpected file found in namespace storage", name);
  }

  // Start a new server, make sure it's able to load the files again.
  {
    TestServer test(config);

    // Link our directory into the test filesystem.
    test.root.symlink(kj::Path({"do-storage"_kj}), dir.path, kj::WriteMode::CREATE);

    test.server.allowExperimental();
    test.start();
    auto conn = test.connect("test-addr");
    conn.httpGet200("/part2", "1 2 5 6");
  }

  // Root and foo still exist, bar does not.
  KJ_EXPECT(nsDir->exists(
      kj::Path({"3652ef6221834806dc8df802d1d216e27b7d07e0a6b7adf6cfdaeec90f06459a.sqlite"})));
  KJ_EXPECT(nsDir->exists(
      kj::Path({"3652ef6221834806dc8df802d1d216e27b7d07e0a6b7adf6cfdaeec90f06459a.1.sqlite"})));
  KJ_EXPECT(!nsDir->exists(
      kj::Path({"3652ef6221834806dc8df802d1d216e27b7d07e0a6b7adf6cfdaeec90f06459a.2.sqlite"})));
  KJ_EXPECT(!nsDir->exists(
      kj::Path({"3652ef6221834806dc8df802d1d216e27b7d07e0a6b7adf6cfdaeec90f06459a.3.sqlite"})));
  KJ_EXPECT(!nsDir->exists(
      kj::Path({"3652ef6221834806dc8df802d1d216e27b7d07e0a6b7adf6cfdaeec90f06459a.4.sqlite"})));

  // Test facets can have custom ctx.props.
  {
    TestServer test(config);

    // We don't need the existing storage but the path does have to exist for the test to work.
    test.root->openSubdir(kj::Path({"do-storage"_kj}), kj::WriteMode::CREATE);

    test.server.allowExperimental();
    test.start();
    auto conn = test.connect("test-addr");
    conn.httpGet200("/props", "{} {\"aProp\":123} {} {\"bProp\":321} {} {\"cProp\":555}");
  }
}

KJ_TEST("Server: Durable Object facet cloning") {
  kj::StringPtr config = R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2026-04-01",
          modules = [
            ( name = "main.js",
              esModule =
                `import { DurableObject } from "cloudflare:workers";
                `export default {
                `  async fetch(request, env, ctx) {
                `    let id = ctx.exports.MyActorClass.idFromName("name");
                `    let actor = ctx.exports.MyActorClass.get(id);
                `    return await actor.fetch(request);
                `  }
                `}
                `export class MyActorClass extends DurableObject {
                `  async fetch(request) {
                `    let url = new URL(request.url);
                `    switch (url.pathname) {
                `      case "/setup": {
                `        // Create "src" with a value, and "src" has children "a" and "b".
                `        let src = this.ctx.facets.get("src", () => ({class: this.env.NESTED}));
                `        await src.setValue(10);
                `        await src.setChildValue("a", 100);
                `        await src.setChildValue("b", 200);
                `        return new Response("ok");
                `      }
                `      case "/clone-basic": {
                `        // Clone src to dst. Verify dst has matching data.
                `        this.ctx.facets.clone("src", "dst");
                `        let dst = this.ctx.facets.get("dst", () => ({class: this.env.NESTED}));
                `        let dstVal = await dst.getValue();
                `        let dstA = await dst.getChildValue("a");
                `        let dstB = await dst.getChildValue("b");
                `        return new Response(`dst=${dstVal} dst.a=${dstA} dst.b=${dstB}`);
                `      }
                `      case "/verify-src-unchanged": {
                `        // The original src should still have its data, untouched.
                `        let src = this.ctx.facets.get("src", () => ({class: this.env.NESTED}));
                `        let srcVal = await src.getValue();
                `        let srcA = await src.getChildValue("a");
                `        let srcB = await src.getChildValue("b");
                `        return new Response(`src=${srcVal} src.a=${srcA} src.b=${srcB}`);
                `      }
                `      case "/mutate-dst-then-check-src": {
                `        // Mutating dst should not affect src.
                `        let dst = this.ctx.facets.get("dst", () => ({class: this.env.NESTED}));
                `        await dst.setValue(999);
                `        await dst.setChildValue("a", 888);
                `        let src = this.ctx.facets.get("src", () => ({class: this.env.NESTED}));
                `        let srcVal = await src.getValue();
                `        let srcA = await src.getChildValue("a");
                `        return new Response(`src=${srcVal} src.a=${srcA}`);
                `      }
                `      case "/clone-replaces-existing": {
                `        // Create a populated `target`, then clone src over it. The previous
                `        // data of `target` should be gone.
                `        let target = this.ctx.facets.get("target",
                `            () => ({class: this.env.NESTED}));
                `        await target.setValue(42);
                `        await target.setChildValue("oldChild", 77);
                `        this.ctx.facets.clone("src", "target");
                `        // Look up "target" again -- the previous handle was aborted.
                `        let target2 = this.ctx.facets.get("target",
                `            () => ({class: this.env.NESTED}));
                `        let val = await target2.getValue();
                `        let a = await target2.getChildValue("a");
                `        // The old child "oldChild" should NOT have data (it was deleted).
                `        let oldChild = await target2.getChildValue("oldChild");
                `        return new Response(`target=${val} target.a=${a} oldChild=${oldChild}`);
                `      }
                `      case "/clone-from-nonexistent-deletes-dst": {
                `        // Populate dst, then clone from a never-existed src. dst should be
                `        // empty afterwards (matching DO semantics: no-data is indistinguishable
                `        // from never-ran).
                `        let dst = this.ctx.facets.get("toBeWiped",
                `            () => ({class: this.env.NESTED}));
                `        await dst.setValue(123);
                `        await dst.setChildValue("c", 456);
                `        this.ctx.facets.clone("never-existed", "toBeWiped");
                `        let dst2 = this.ctx.facets.get("toBeWiped",
                `            () => ({class: this.env.NESTED}));
                `        let val = await dst2.getValue();
                `        let c = await dst2.getChildValue("c");
                `        return new Response(`val=${val} c=${c}`);
                `      }
                `      case "/clone-self-aborts-but-preserves": {
                `        // Set up "self": create it, store some data, and warm up its in-memory
                `        // state by setting a non-persisted property.
                `        let self = this.ctx.facets.get("self",
                `            () => ({class: this.env.NESTED}));
                `        await self.setValue(7);
                `        await self.setMemoryOnly("alive");
                `        // Confirm the in-memory property is set.
                `        let beforeMem = await self.getMemoryOnly();
                `        // Clone "self" onto itself. This should abort the running facet but
                `        // leave its storage untouched.
                `        this.ctx.facets.clone("self", "self");
                `        // Old handle should now throw on use.
                `        let oldThrew = false;
                `        try { await self.getValue(); } catch (e) { oldThrew = true; }
                `        // Get a fresh handle. The persisted data should still be intact, but
                `        // the in-memory property should be cleared (fresh instance).
                `        let self2 = this.ctx.facets.get("self",
                `            () => ({class: this.env.NESTED}));
                `        let val = await self2.getValue();
                `        let mem = await self2.getMemoryOnly();
                `        return new Response(
                `            `beforeMem=${beforeMem} oldThrew=${oldThrew} val=${val} mem=${mem}`);
                `      }
                `      case "/read-restored": {
                `        // Used after a server restart to verify dst's data persisted.
                `        let dst = this.ctx.facets.get("dst", () => ({class: this.env.NESTED}));
                `        let v = await dst.getValue();
                `        let a = await dst.getChildValue("a");
                `        let b = await dst.getChildValue("b");
                `        return new Response(`dst=${v} dst.a=${a} dst.b=${b}`);
                `      }
                `    }
                `    return new Response("bad url", {status: 404});
                `  }
                `}
                `export class NestedFacet extends DurableObject {
                `  async setValue(v) {
                `    await this.ctx.storage.put("value", v);
                `  }
                `  async getValue() {
                `    return (await this.ctx.storage.get("value")) ?? null;
                `  }
                `  async setChildValue(name, v) {
                `    let child = this.ctx.facets.get(name, () => ({class: this.env.LEAF}));
                `    await child.setValue(v);
                `  }
                `  async getChildValue(name) {
                `    let child = this.ctx.facets.get(name, () => ({class: this.env.LEAF}));
                `    return await child.getValue();
                `  }
                `  setMemoryOnly(v) { this.memoryOnly = v; }
                `  getMemoryOnly() { return this.memoryOnly ?? null; }
                `}
                `export class LeafFacet extends DurableObject {
                `  async setValue(v) {
                `    await this.ctx.storage.put("value", v);
                `  }
                `  async getValue() {
                `    return (await this.ctx.storage.get("value")) ?? null;
                `  }
                `}
            )
          ],
          bindings = [
            (name = "NESTED",
              durableObjectClass = (name = "hello", entrypoint = "NestedFacet")),
            (name = "LEAF",
              durableObjectClass = (name = "hello", entrypoint = "LeafFacet"))
          ],
          durableObjectNamespaces = [
            ( className = "MyActorClass",
              uniqueKey = "mykey",
            )
          ],
          durableObjectStorage = (localDisk = "my-disk")
        )
      ),
      ( name = "my-disk",
        disk = (
          path = "../../do-storage",
          writable = true,
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj;

  // A directory outside of the test scope that can be reused across multiple TestServers.
  auto dir = newSharedDirectory();

  {
    TestServer test(config);

    test.root.symlink(kj::Path({"do-storage"_kj}), dir.path, kj::WriteMode::CREATE);

    test.server.allowExperimental();
    test.start();
    auto conn = test.connect("test-addr");

    // Setup: create src with children a and b.
    conn.httpGet200("/setup", "ok");

    // Basic clone with descendant subtree.
    conn.httpGet200("/clone-basic", "dst=10 dst.a=100 dst.b=200");

    // Source is untouched after the clone.
    conn.httpGet200("/verify-src-unchanged", "src=10 src.a=100 src.b=200");

    // Mutating dst should not bleed back into src.
    conn.httpGet200("/mutate-dst-then-check-src", "src=10 src.a=100");

    // dst itself was mutated.
    conn.httpGet200("/verify-src-unchanged", "src=10 src.a=100 src.b=200");

    // Clone over an existing facet: previous data is gone.
    conn.httpGet200("/clone-replaces-existing", "target=10 target.a=100 oldChild=null");

    // Clone from a never-existed src acts as a delete on dst.
    conn.httpGet200("/clone-from-nonexistent-deletes-dst", "val=null c=null");

    // Cloning a facet onto itself aborts it (clearing in-memory state) but does not touch its
    // stored data.
    conn.httpGet200(
        "/clone-self-aborts-but-preserves", "beforeMem=alive oldThrew=true val=7 mem=null");
  }

  // Verify a few key on-disk properties.
  auto nsDir = dir->openSubdir(kj::Path({"mykey"}));
  // The root, src (id 1), src/a, src/b, dst (some id), dst/a, dst/b, target, target/a, target/b
  // should all have files. We don't assume specific IDs beyond src=1, but we do verify that
  // the index and at least the first few facet files exist.
  KJ_EXPECT(nsDir->exists(
      kj::Path({"3652ef6221834806dc8df802d1d216e27b7d07e0a6b7adf6cfdaeec90f06459a.sqlite"})));
  KJ_EXPECT(nsDir->exists(
      kj::Path({"3652ef6221834806dc8df802d1d216e27b7d07e0a6b7adf6cfdaeec90f06459a.facets"})));
  KJ_EXPECT(nsDir->exists(
      kj::Path({"3652ef6221834806dc8df802d1d216e27b7d07e0a6b7adf6cfdaeec90f06459a.1.sqlite"})));

  // After a server restart, clone destinations should still be readable.
  {
    TestServer test(config);

    test.root.symlink(kj::Path({"do-storage"_kj}), dir.path, kj::WriteMode::CREATE);

    test.server.allowExperimental();
    test.start();
    auto conn = test.connect("test-addr");
    // We previously mutated dst to value=999 and dst.a=888, dst.b unchanged at 200.
    conn.httpGet200("/read-restored", "dst=999 dst.a=888 dst.b=200");
  }
}

KJ_TEST("Server: a durableObjectClass binding without props can be sent over RPC") {
  TestServer test(singleWorker(R"((
    compatibilityDate = "2026-04-01",
    modules = [
      ( name = "main.js",
        esModule =
          `import { DurableObject, WorkerEntrypoint } from "cloudflare:workers";
          `export class MyActorClass extends DurableObject {}
          `export class Receiver extends WorkerEntrypoint {
          `  take(cls) {
          `    return cls === undefined ? "missing" : "received";
          `  }
          `}
          `export default {
          `  async fetch(request, env, ctx) {
          `    return new Response(await env.RECEIVER.take(env.CLS));
          `  }
          `}
      )
    ],
    bindings = [
      (name = "CLS", durableObjectClass = (name = "hello", entrypoint = "MyActorClass")),
      (name = "RECEIVER", service = (name = "hello", entrypoint = "Receiver")),
    ]
  ))"_kj));

  test.server.allowExperimental();
  test.start();
  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "received");
}

KJ_TEST("Server: Durable Object facet limits") {
  kj::StringPtr config = R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2025-04-01",
          compatibilityFlags = ["experimental"],
          modules = [
            ( name = "main.js",
              esModule =
                `import { DurableObject } from "cloudflare:workers";
                `export default {
                `  async fetch(request, env, ctx) {
                `    let id = env.MY_ACTOR.idFromName("limits");
                `    let actor = env.MY_ACTOR.get(id);
                `    return await actor.fetch(request);
                `  }
                `}
                `export class MyActorClass extends DurableObject {
                `  async fetch(request) {
                `    let url = new URL(request.url);
                `    switch (url.pathname) {
                `      case "/name-too-long": {
                `        try {
                `          this.ctx.facets.get("x".repeat(257),
                `              () => ({class: this.env.RECURSIVE}));
                `          return new Response("no error");
                `        } catch (e) {
                `          return new Response(e.constructor.name + ": " + e.message);
                `        }
                `      }
                `      case "/name-256-ok": {
                `        this.ctx.facets.get("x".repeat(256),
                `            () => ({class: this.env.RECURSIVE}));
                `        return new Response("ok");
                `      }
                `      case "/abort-name-too-long": {
                `        try {
                `          this.ctx.facets.abort("x".repeat(257), new Error("test"));
                `          return new Response("no error");
                `        } catch (e) {
                `          return new Response(e.constructor.name + ": " + e.message);
                `        }
                `      }
                `      case "/delete-name-too-long": {
                `        try {
                `          this.ctx.facets.delete("x".repeat(257));
                `          return new Response("no error");
                `        } catch (e) {
                `          return new Response(e.constructor.name + ": " + e.message);
                `        }
                `      }
                `      case "/clone-src-name-too-long": {
                `        try {
                `          this.ctx.facets.clone("x".repeat(257), "ok");
                `          return new Response("no error");
                `        } catch (e) {
                `          return new Response(e.constructor.name + ": " + e.message);
                `        }
                `      }
                `      case "/clone-dst-name-too-long": {
                `        try {
                `          this.ctx.facets.clone("ok", "x".repeat(257));
                `          return new Response("no error");
                `        } catch (e) {
                `          return new Response(e.constructor.name + ": " + e.message);
                `        }
                `      }
                `      case "/depth-ok": {
                `        // Create 3 levels of facets below root = 4 total (the max).
                `        let facet = this.ctx.facets.get("a",
                `            () => ({class: this.env.RECURSIVE}));
                `        return new Response(await facet.nestOk(2));
                `      }
                `      case "/depth-exceeded": {
                `        // Create 3 levels below root, then try one more.
                `        let facet = this.ctx.facets.get("b",
                `            () => ({class: this.env.RECURSIVE}));
                `        return new Response(await facet.nestDeeper(2));
                `      }
                `    }
                `  }
                `}
                `export class RecursiveFacet extends DurableObject {
                `  async nestOk(remaining) {
                `    if (remaining <= 0) return "ok";
                `    let facet = this.ctx.facets.get("child",
                `        () => ({class: this.env.RECURSIVE}));
                `    return await facet.nestOk(remaining - 1);
                `  }
                `  async nestDeeper(remaining) {
                `    if (remaining <= 0) {
                `      try {
                `        this.ctx.facets.get("too-deep",
                `            () => ({class: this.env.RECURSIVE}));
                `        return "no error, unexpected";
                `      } catch (e) {
                `        return e.constructor.name + ": " + e.message;
                `      }
                `    }
                `    let facet = this.ctx.facets.get("child",
                `        () => ({class: this.env.RECURSIVE}));
                `    return await facet.nestDeeper(remaining - 1);
                `  }
                `}
            )
          ],
          bindings = [
            (name = "MY_ACTOR", durableObjectNamespace = "MyActorClass"),
            (name = "RECURSIVE",
              durableObjectClass = (name = "hello", entrypoint = "RecursiveFacet"))
          ],
          durableObjectNamespaces = [
            ( className = "MyActorClass",
              uniqueKey = "mykey",
            )
          ],
          durableObjectStorage = (localDisk = "my-disk")
        )
      ),
      ( name = "my-disk",
        disk = (
          path = "../../do-storage",
          writable = true,
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj;

  TestServer test(config);
  test.root->openSubdir(kj::Path({"do-storage"_kj}), kj::WriteMode::CREATE);
  test.server.allowExperimental();
  test.start();
  auto conn = test.connect("test-addr");

  // Name length limit.
  conn.httpGet200("/name-too-long", "TypeError: Facet name is too long (max 256 characters).");
  conn.httpGet200("/name-256-ok", "ok");
  conn.httpGet200(
      "/abort-name-too-long", "TypeError: Facet name is too long (max 256 characters).");
  conn.httpGet200(
      "/delete-name-too-long", "TypeError: Facet name is too long (max 256 characters).");
  conn.httpGet200(
      "/clone-src-name-too-long", "TypeError: Facet name is too long (max 256 characters).");
  conn.httpGet200(
      "/clone-dst-name-too-long", "TypeError: Facet name is too long (max 256 characters).");

  // Depth limit.
  conn.httpGet200("/depth-ok", "ok");
  conn.httpGet200("/depth-exceeded",
      "Error: Facet nesting depth limit exceeded. "
      "The maximum depth including the root Durable Object is 4.");
}

KJ_TEST("Server: Durable Object facets cannot set alarms") {
  kj::StringPtr config = R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2025-04-01",
          compatibilityFlags = ["experimental"],
          modules = [
            ( name = "main.js",
              esModule =
                `import { DurableObject } from "cloudflare:workers";
                `export default {
                `  async fetch(request, env, ctx) {
                `    let id = env.MY_ACTOR.idFromName("alarms");
                `    let actor = env.MY_ACTOR.get(id);
                `    return await actor.fetch(request);
                `  }
                `}
                `export class MyActorClass extends DurableObject {
                `  async fetch(request) {
                `    if (request.url.endsWith("/root")) {
                `      // The root object can set an alarm just fine.
                `      let time = Date.now() + 3600000;
                `      await this.ctx.storage.setAlarm(time);
                `      return new Response(
                `          "alarm set: " + ((await this.ctx.storage.getAlarm()) === time));
                `    } else {
                `      let facet = this.ctx.facets.get("child",
                `          () => ({class: this.env.CHILD}));
                `      try {
                `        await facet.setAlarm();
                `        return new Response("no error, unexpected");
                `      } catch (e) {
                `        return new Response(e.name + ": " + e.message);
                `      }
                `    }
                `  }
                `  async alarm() {}
                `}
                `export class ChildFacet extends DurableObject {
                `  async setAlarm() {
                `    await this.ctx.storage.setAlarm(Date.now() + 3600000);
                `  }
                `  async alarm() {}
                `}
            )
          ],
          bindings = [
            (name = "MY_ACTOR", durableObjectNamespace = "MyActorClass"),
            (name = "CHILD", durableObjectClass = (name = "hello", entrypoint = "ChildFacet"))
          ],
          durableObjectNamespaces = [
            ( className = "MyActorClass",
              uniqueKey = "mykey",
            )
          ],
          durableObjectStorage = (localDisk = "my-disk")
        )
      ),
      ( name = "my-disk",
        disk = (
          path = "../../do-storage",
          writable = true,
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj;

  TestServer test(config);
  test.root->openSubdir(kj::Path({"do-storage"_kj}), kj::WriteMode::CREATE);
  test.server.allowExperimental();
  test.start();
  auto conn = test.connect("test-addr");

  // SQLite-backed Durable Objects do support alarms...
  conn.httpGet200("/root", "alarm set: true");

  // ... but facets don't. The attempt breaks the facet's output gate, so the error surfaces to the
  // parent in place of the RPC response.
  conn.httpGet200("/facet", "Error: Facets currently cannot set alarms.");
}

KJ_TEST("Server: Durable Object facets cannot snapshot or restore") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2026-04-01",
          compatibilityFlags = ["experimental"],
          modules = [
            ( name = "main.js",
              esModule =
                `import { DurableObject } from "cloudflare:workers";
                `export default {
                `  async fetch(request, env, ctx) {
                `    let actor = ctx.exports.MyActorClass.getByName("snapshots");
                `    return new Response(await actor.callStorage(request.url.endsWith("/facet")));
                `  }
                `}
                `export class MyActorClass extends DurableObject {
                `  async callStorage(inFacet) {
                `    if (inFacet) {
                `      let facet = this.ctx.facets.get("child",
                `          () => ({class: this.ctx.exports.MyActorClass}));
                `      return facet.callStorage(false);
                `    }
                `    let results = [];
                `    for (let call of [
                `      () => this.ctx.storage.snapshot(),
                `      () => this.ctx.storage.onNextSessionRestore("bookmark"),
                `      () => this.ctx.storage.onNextSessionRestoreBookmark("bookmark"),
                `    ]) {
                `      try {
                `        await call();
                `        results.push("no error, unexpected");
                `      } catch (e) {
                `        results.push(e.message);
                `      }
                `    }
                `    return results.join("\n");
                `  }
                `}
            )
          ],
          durableObjectNamespaces = [
            ( className = "MyActorClass",
              uniqueKey = "mykey",
              enableSql = true,
            )
          ],
          durableObjectStorage = (localDisk = "my-disk")
        )
      ),
      ( name = "my-disk",
        disk = (
          path = "../../do-storage",
          writable = true,
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.root->openSubdir(kj::Path({"do-storage"_kj}), kj::WriteMode::CREATE);
  test.server.allowExperimental();
  test.start();
  auto conn = test.connect("test-addr");

  // workerd's storage back-end implements neither snapshots nor point-in-time recovery, so the root
  // object reaches the back-end and gets its errors...
  conn.httpGet200("/root",
      "This Durable Object's storage back-end does not implement snapshots.\n"
      "This Durable Object's storage back-end does not implement point-in-time recovery.\n"
      "This Durable Object's storage back-end does not implement point-in-time recovery.");

  // ... but a facet is rejected before reaching the back-end, since snapshots and restores apply to
  // the whole object. onNextSessionRestoreBookmark() predates snapshots and stays available to
  // facets.
  auto facetError = [](kj::StringPtr method) {
    return kj::str("storage.", method,
        "() is not available in a facet. Snapshots and restores apply to the whole Durable "
        "Object, so only the root Durable Object can use them.");
  };
  conn.httpGet200("/facet",
      kj::str(facetError("snapshot"), "\n", facetError("onNextSessionRestore"), "\n",
          "This Durable Object's storage back-end does not implement point-in-time recovery."));
}

KJ_TEST("Server: Pass service stubs in ctx.props.") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2025-08-01",
          compatibilityFlags = ["enable_ctx_exports"],
          modules = [
            ( name = "main.js",
              esModule =
                `import { WorkerEntrypoint } from "cloudflare:workers";
                `export default {
                `  async fetch(request, env, ctx) {
                `    let props = {
                `      foo: ctx.exports.FooEntry({props: {greeting: "Hello"}}),
                `      foo2: ctx.exports.FooEntry({props: {greeting: "Welcome"}}),
                `    }
                `    let result = await ctx.exports.BarEntry({props}).run();
                `    return new Response(result);
                `  },
                `}
                `export class FooEntry extends WorkerEntrypoint {
                `  greet(name) { return `${this.ctx.props.greeting}, ${name}!` }
                `}
                `export class BarEntry extends WorkerEntrypoint {
                `  async run() {
                `    let greet1 = await this.ctx.props.foo.greet("Alice");
                `    let greet2 = await this.ctx.props.foo2.greet("Bob");
                `    return [greet1, greet2].join("\n");
                `  }
                `}
            )
          ],
        )
      ),
    ],
    sockets = [
      ( name = "main", address = "test-addr", service = "hello" ),
    ]
  ))"_kj);

  test.server.allowExperimental();
  test.start();

  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "Hello, Alice!\nWelcome, Bob!");
}

#if __linux__
// This test uses pipe2 and dup2 to capture stdout which is far easier on linux.

struct FdPair {
  kj::AutoCloseFd output;
  kj::AutoCloseFd input;
};

auto makePipeFds() {
  int pipeFds[2]{};
  KJ_SYSCALL(pipe2(pipeFds, 0));

  return FdPair{
    .output = kj::AutoCloseFd(pipeFds[0]),
    .input = kj::AutoCloseFd(pipeFds[1]),
  };
}

// Reads the next line from `fd` and passes it to `f`, skipping the startup snapshot pipeline's
// INFO lines: whether the Worker started from a snapshot or fell back is not what the callers
// check, and TestServer installs no JsonLogger, so KJ logs them as plain text.
template <typename Func>
auto expectLogLine(int fd, Func&& f) {
  char buffer[4096]{};
  for (;;) {
    int pos = 0;
    char c;
    while (read(fd, &c, 1) == 1) {
      if (c == '\n') {
        break;
      }
      if (pos < sizeof(buffer) - 1) {
        buffer[pos++] = c;
      }
    }
    buffer[pos] = '\0';  // null-terminate
    if (!kj::StringPtr(buffer).contains("startup snapshot"_kj)) break;
  }

  kj::StringPtr logline(buffer);
  f(logline);
}

KJ_TEST("Server: structured logging with console methods") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2024-11-01",
          compatibilityFlags = [
            "nodejs_compat",
            "experimental",
            "enable_nodejs_process_v2"
          ],
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env, ctx) {
                `    console.log("This is a log message", { key: "value" });
                `    console.info("This is an info message");
                `    console.warn("This is a warning message");
                `    console.error("This is an error message");
                `    console.debug("This is a debug message");
                `    console.debug({a: 1});
                `
                `    process.stdout.write("stdout");
                `    process.stdout.write("stdout with\nmultiple\nnewlines\nlog");
                `    process.stdout.write("ged");
                `    process.stderr.write("stderr");
                `    await 0;
                `    process.stderr.write("after await");
                `
                `    try {
                `      throw new Error("Test exception for structured logging");
                `    } catch (e) {
                `      console.error(e);
                `    }
                `
                `    return new Response("Structured logging test completed");
                `  }
                `}
            )
          ]
        )
      )
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ],
    # Enable structured logging for this test
    structuredLogging = true
  ))"_kj,
      Worker::ConsoleMode::STDOUT);
  auto interceptorPipe = makePipeFds();
  int originalStdout = dup(STDOUT_FILENO);
  int originalStderr = dup(STDERR_FILENO);
  KJ_SYSCALL(dup2(interceptorPipe.input.get(), STDOUT_FILENO));
  KJ_SYSCALL(dup2(interceptorPipe.input.get(), STDERR_FILENO));
  interceptorPipe.input = nullptr;
  KJ_DEFER({
    // Restore stdout/stderr
    KJ_SYSCALL(dup2(originalStdout, STDOUT_FILENO));
    close(originalStdout);
    KJ_SYSCALL(dup2(originalStderr, STDERR_FILENO));
    close(originalStderr);
  });

  test.server.allowExperimental();
  test.start();
  auto conn = test.connect("test-addr");

  conn.sendHttpGet("/");
  conn.recvHttp200("Structured logging test completed");

  expectLogLine(interceptorPipe.output.get(), [](kj::StringPtr logline) {
    KJ_ASSERT(logline.contains(R"({"timestamp")"), logline);
    KJ_ASSERT(logline.contains(R"("level":"log")"), logline);
    KJ_ASSERT(logline.contains(R"("message":"This is a log message { key: 'value' }")"), logline);
  });

  expectLogLine(interceptorPipe.output.get(), [](kj::StringPtr logline) {
    KJ_ASSERT(logline.contains(R"("level":"info")"), logline);
    KJ_ASSERT(logline.contains(R"("message":"This is an info message")"), logline);
  });

  expectLogLine(interceptorPipe.output.get(), [](kj::StringPtr logline) {
    KJ_ASSERT(logline.contains(R"("level":"warn")"), logline);
    KJ_ASSERT(logline.contains(R"("message":"This is a warning message")"), logline);
  });

  expectLogLine(interceptorPipe.output.get(), [](kj::StringPtr logline) {
    KJ_ASSERT(logline.contains(R"("level":"error")"), logline);
    KJ_ASSERT(logline.contains(R"("message":"This is an error message")"), logline);
  });

  expectLogLine(interceptorPipe.output.get(), [](kj::StringPtr logline) {
    KJ_ASSERT(logline.contains(R"("level":"debug")"), logline);
    KJ_ASSERT(logline.contains(R"("message":"This is a debug message")"), logline);
  });

  expectLogLine(interceptorPipe.output.get(), [](kj::StringPtr logline) {
    KJ_ASSERT(logline.contains(R"("level":"debug")"), logline);
    KJ_ASSERT(logline.contains(R"("message":"{ a: 1 }")"), logline);
  });

  // process.stdout should be logs split by newline
  expectLogLine(interceptorPipe.output.get(), [](kj::StringPtr logline) {
    KJ_ASSERT(logline.contains(R"("level":"log")"), logline);
    KJ_ASSERT(logline.contains(R"("message":"stdout: stdoutstdout with")"), logline);
  });

  expectLogLine(interceptorPipe.output.get(), [](kj::StringPtr logline) {
    KJ_ASSERT(logline.contains(R"("level":"log")"), logline);
    KJ_ASSERT(logline.contains(R"("message":"stdout: multiple")"), logline);
  });

  expectLogLine(interceptorPipe.output.get(), [](kj::StringPtr logline) {
    KJ_ASSERT(logline.contains(R"("level":"log")"), logline);
    KJ_ASSERT(logline.contains(R"("message":"stdout: newlines")"), logline);
  });

  expectLogLine(interceptorPipe.output.get(), [](kj::StringPtr logline) {
    KJ_ASSERT(logline.contains(R"("level":"log")"), logline);
    KJ_ASSERT(logline.contains(R"("message":"stdout: logged")"), logline);
  });

  // process.stderr should be info
  expectLogLine(interceptorPipe.output.get(), [](kj::StringPtr logline) {
    KJ_ASSERT(logline.contains(R"("level":"log")"), logline);
    KJ_ASSERT(logline.contains(R"("message":"stderr: stderr")"), logline);
  });

  expectLogLine(interceptorPipe.output.get(), [](kj::StringPtr logline) {
    KJ_ASSERT(logline.contains(R"("level":"error")"), logline);
    // Stack frames name the module differently between module registries: the
    // original registry uses the bare module name ("main.js"), the new module
    // registry uses the canonical URL ("file:///bundle/main.js"). Match the
    // parts common to both.
    KJ_ASSERT(
        logline.contains(
            R"_("message":"Error: Test exception for structured logging\n    at Object.fetch ()_"),
        logline);
    KJ_ASSERT(logline.contains(R"_(main.js:18:13)")_"), logline);
  });

  expectLogLine(interceptorPipe.output.get(), [](kj::StringPtr logline) {
    KJ_ASSERT(logline.contains(R"("level":"log")"), logline);
    KJ_ASSERT(logline.contains(R"("message":"stderr: after await")"), logline);
  });
}

#endif  // __linux__

KJ_TEST("Server: repeated V8 heap limit callbacks leave room for termination") {
  constexpr size_t limit = size_t{512} << 20;
  auto adjust = [](size_t current, size_t used) {
    return SingleTenantIsolateLimitEnforcer::adjustHeapLimit(current, limit, used, limit);
  };

  auto first = adjust(limit, limit - 1);
  KJ_EXPECT(!first.terminate);
  KJ_EXPECT(first.newLimit == 2 * limit);

  auto repeated = adjust(first.newLimit, limit - 1);
  KJ_EXPECT(repeated.terminate);
  KJ_EXPECT(repeated.newLimit > first.newLimit);

  auto over = adjust(limit, limit);
  KJ_EXPECT(over.terminate);
  KJ_EXPECT(over.newLimit > limit);
  auto unwinding = adjust(over.newLimit, limit);
  KJ_EXPECT(unwinding.terminate);
  KJ_EXPECT(unwinding.newLimit > over.newLimit);

  constexpr size_t max = size_t{3584} << 20;
  auto high = SingleTenantIsolateLimitEnforcer::adjustHeapLimit(max, max, max, max);
  auto next = SingleTenantIsolateLimitEnforcer::adjustHeapLimit(high.newLimit, max, max, max);
  KJ_EXPECT(high.newLimit > max);
  KJ_EXPECT(next.newLimit > high.newLimit);
  KJ_EXPECT(next.newLimit < (size_t{4096} << 20));
}

// Helper types for V8 serialization in tests
class SerializationContextGlobalObject: public jsg::Object, public jsg::ContextGlobal {};
struct SerializationTestContext: public SerializationContextGlobalObject {
  JSG_RESOURCE_TYPE(SerializationTestContext) {}
};
JSG_DECLARE_ISOLATE_TYPE(SerializationTestIsolate, SerializationTestContext);

KJ_TEST("Server: a single large old-generation allocation fits on V8's last retry") {
  auto enforcer = kj::refcounted<SingleTenantIsolateLimitEnforcer>(
      size_t{32} << 20, kj::Own<kj::CrossThreadPromiseFulfiller<void>>());
  SerializationTestIsolate isolate(
      v8System, kj::heap<jsg::IsolateObserver>(), enforcer->getCreateParams());
  isolate.runInLockScope([&](SerializationTestIsolate::Lock& lock) {
    enforcer->customizeIsolate(lock.v8Isolate);
    lock.withinHandleScope([&] {
      // Interned strings go directly into old space. Keep the first live through GC.
      auto text = kj::heapString(22 << 20);
      text.asArray().fill('a');
      auto first = lock.strIntern(text);
      text[0] = 'b';
      auto second = lock.strIntern(text);
      KJ_EXPECT(first != second);
      v8::HeapStatistics stats;
      lock.v8Isolate->GetHeapStatistics(&stats);
      KJ_EXPECT(stats.heap_size_limit() >= (size_t{64} << 20));
    });
  });
}

KJ_TEST("Server: failed ArrayBuffer allocation below the memory limit leaves the isolate usable") {
  class FailingAllocator final: public v8::ArrayBuffer::Allocator {
   public:
    void* Allocate(size_t length) override {
      failed = true;
      return nullptr;
    }
    void* AllocateUninitialized(size_t length) override {
      return Allocate(length);
    }
    void Free(void*, size_t) override {}
    bool failed = false;
  } allocator;

  auto enforcer = kj::refcounted<SingleTenantIsolateLimitEnforcer>(
      size_t{32} << 20, kj::Own<kj::CrossThreadPromiseFulfiller<void>>());
  auto params = enforcer->getCreateParams();
  params.array_buffer_allocator = &allocator;
  SerializationTestIsolate isolate(v8System, kj::heap<jsg::IsolateObserver>(), params);
  isolate.runInLockScope([&](SerializationTestIsolate::Lock& lock) {
    enforcer->customizeIsolate(lock.v8Isolate);
    JSG_WITHIN_CONTEXT_SCOPE(lock,
        lock.newContext<SerializationTestContext>().getHandle(lock.v8Isolate), [&](jsg::Lock& js) {
      auto source = jsg::v8Str(js.v8Isolate,
          "try { new ArrayBuffer(1024); false } catch (e) { e instanceof RangeError }"_kj);
      auto script = jsg::check(v8::Script::Compile(js.v8Context(), source));
      // The last-resort GC should restore the limit between failed reservations.
      for (auto i KJ_UNUSED: kj::zeroTo(2)) {
        allocator.failed = false;
        KJ_EXPECT(jsg::check(script->Run(js.v8Context()))->IsTrue());
        KJ_EXPECT(allocator.failed);
        KJ_EXPECT(!enforcer->exitJs(js));
      }
    });
  });
}

// Helper function to serialize JavaScript values using V8
kj::Array<kj::byte> serializeJsArguments(
    std::initializer_list<std::function<jsg::JsValue(jsg::Lock&)>> argBuilders) {
  // Create an evaluator to get access to a V8 isolate
  jsg::test::Evaluator<SerializationTestContext, SerializationTestIsolate> evaluator(v8System);

  kj::Array<kj::byte> result;
  evaluator.run([&](auto& lock) {
    jsg::Lock& js = lock;

    // Create an array with the arguments
    auto argsArray = js.arr();
    for (auto& builder: argBuilders) {
      argsArray.add(js, builder(js));
    }

    // Serialize the array using jsg::Serializer
    jsg::Serializer serializer(js,
        jsg::Serializer::Options{
          .version = 15,
          .omitHeader = false,
        });
    serializer.write(js, jsg::JsValue(argsArray));
    result = serializer.release().data;
  });

  return result;
}

// Helper function to deserialize V8 data and convert to JSON string
kj::String deserializeV8ToJson(kj::ArrayPtr<const kj::byte> data) {
  jsg::test::Evaluator<SerializationTestContext, SerializationTestIsolate> evaluator(v8System);

  kj::String result;
  evaluator.run([&](auto& lock) {
    jsg::Lock& js = lock;

    // Deserialize the V8 data
    jsg::Deserializer deserializer(js, data, kj::none, kj::none, jsg::Deserializer::Options{});
    auto value = deserializer.readValue(js);

    // Convert to JSON string
    result = js.serializeJson(value);
  });

  return result;
}

KJ_TEST("Server: debug port RPC calls") {
  // This test connects to the debug port via Cap'n Proto RPC and makes actual RPC calls.
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2024-01-01",
          modules = [
            ( name = "worker.js",
              esModule =
                `export default {
                `  async fetch(request) {
                `    return new Response("Hello from hello service");
                `  }
                `}
            )
          ]
        )
      ),
      ( name = "world",
        worker = (
          compatibilityDate = "2024-01-01",
          modules = [
            ( name = "worker.js",
              esModule =
                `export default {
                `  async fetch(request) {
                `    return new Response("Hello from world service");
                `  }
                `}
            )
          ]
        )
      ),
      ( name = "named-entrypoint",
        worker = (
          compatibilityDate = "2024-01-01",
          modules = [
            ( name = "worker.js",
              esModule =
                `export let customHandler = {
                `  async fetch(request) {
                `    return new Response("Hello from custom entrypoint");
                `  }
                `}
                `export default {
                `  async fetch(request) {
                `    return new Response("Default handler");
                `  }
                `}
            )
          ]
        )
      ),
      ( name = "props-service",
        worker = (
          compatibilityDate = "2024-01-01",
          modules = [
            ( name = "worker.js",
              esModule =
                `export default {
                `  async fetch(request, env, ctx) {
                `    const greeting = ctx?.props?.greeting || "no greeting";
                `    const name = ctx?.props?.name || "no name";
                `    return new Response("Props: " + greeting + " " + name);
                `  }
                `}
            )
          ]
        )
      ),
      ( name = "actor-service",
        worker = (
          compatibilityDate = "2024-01-01",
          modules = [
            ( name = "worker.js",
              esModule =
                `export class MyActor {
                `  constructor(state, env) {
                `    this.state = state;
                `  }
                `  async fetch(request) {
                `    const url = new URL(request.url);
                `    if (url.pathname === "/increment") {
                `      let count = (await this.state.storage.get("count")) || 0;
                `      count++;
                `      await this.state.storage.put("count", count);
                `      return new Response("Count: " + count);
                `    }
                `    return new Response("Actor: " + this.state.id.toString());
                `  }
                `}
            )
          ],
          durableObjectNamespaces = [
            ( className = "MyActor", uniqueKey = "test-actor" )
          ],
          durableObjectStorage = ( inMemory = void )
        )
      ),
      ( name = "rpc-service",
        worker = (
          compatibilityDate = "2024-09-02",
          compatibilityFlags = ["experimental"],
          modules = [
            ( name = "worker.js",
              esModule =
                `import {WorkerEntrypoint} from "cloudflare:workers";
                `export default class extends WorkerEntrypoint {
                `  async add(a, b) {
                `    return a + b;
                `  }
                `  async multiply(x, y) {
                `    return x * y;
                `  }
                `  async greet(name) {
                `    return "Hello, " + name + "!";
                `  }
                `}
            )
          ]
        )
      )
    ],
    sockets = [
      ( name = "main", address = "test-addr", service = "hello" )
    ]
  ))"_kj);

  // Enable the debug port on a unique address
  test.server.enableDebugPort(kj::str("debug-addr"));

  // Allow experimental features for RPC service
  test.server.allowExperimental();

  test.start();

  // Connect to the debug port
  auto debugConn = test.connect("debug-addr");

  // Create a TwoPartyClient for Cap'n Proto RPC
  capnp::TwoPartyClient client(debugConn.getStream());

  // Get the debug port capability
  auto debugPort = client.bootstrap().castAs<rpc::WorkerdDebugPort>();

  // Set up HTTP-over-Cap'n-Proto factory to convert Cap'n Proto HttpService to KJ HttpService
  capnp::ByteStreamFactory byteStreamFactory;
  kj::HttpHeaderTable::Builder headerTableBuilder;
  capnp::HttpOverCapnpFactory httpOverCapnpFactory(
      byteStreamFactory, headerTableBuilder, capnp::HttpOverCapnpFactory::LEVEL_2);
  auto headerTable = headerTableBuilder.build();

  // Helper to get bootstrap from service and entrypoint
  auto getBootstrap = [&](kj::StringPtr service, kj::Maybe<kj::StringPtr> entrypoint,
                          auto&& propsBuilder) {
    auto req = debugPort.getEntrypointRequest();
    req.setService(service);
    KJ_IF_SOME(e, entrypoint) {
      req.setEntrypoint(e);
    }
    auto props = req.initProps();
    propsBuilder(props);
    auto resp = req.send().wait(test.ws);
    return resp.getEntrypoint();
  };

  // Helper to get a dispatcher from a bootstrap client
  auto getDispatcherFromBootstrap = [&](rpc::WorkerdBootstrap::Client bootstrap) {
    auto eventResp = bootstrap.startEventRequest().send().wait(test.ws);
    return eventResp.getDispatcher();
  };

  // Helper to get dispatcher from service and entrypoint (composes the two above)
  auto getDispatcher = [&](kj::StringPtr service, kj::Maybe<kj::StringPtr> entrypoint,
                           auto&& propsBuilder) {
    return getDispatcherFromBootstrap(getBootstrap(service, entrypoint, propsBuilder));
  };

  // Helper to make HTTP request from a dispatcher
  auto makeHttpRequestFromDispatcher = [&](rpc::EventDispatcher::Client dispatcher,
                                           kj::StringPtr path) -> kj::String {
    auto capnpHttpService = dispatcher.getHttpServiceRequest().send().wait(test.ws).getHttp();

    // Convert to KJ HttpService and make request
    auto kjHttpService = httpOverCapnpFactory.capnpToKj(kj::mv(capnpHttpService));
    auto httpClient = kj::newHttpClient(*kjHttpService);
    auto url = kj::str("http://test", path);
    auto httpResponse = httpClient->request(kj::HttpMethod::GET, url, kj::HttpHeaders(*headerTable))
                            .response.wait(test.ws);

    KJ_EXPECT(httpResponse.statusCode == 200);
    return httpResponse.body->readAllText().wait(test.ws);
  };

  // Helper to make HTTP request from a bootstrap client (works for both entrypoints and actors)
  auto makeHttpRequestFromBootstrap = [&](rpc::WorkerdBootstrap::Client bootstrap,
                                          kj::StringPtr path) -> kj::String {
    return makeHttpRequestFromDispatcher(getDispatcherFromBootstrap(kj::mv(bootstrap)), path);
  };

  // Helper to make HTTP request through an entrypoint with custom props
  auto makeHttpRequestImpl = [&](kj::StringPtr service, kj::Maybe<kj::StringPtr> entrypoint,
                                 auto&& propsBuilder) {
    return makeHttpRequestFromDispatcher(getDispatcher(service, entrypoint, propsBuilder), "/");
  };

  // Convenience wrapper with default empty props
  auto makeHttpRequest = [&](kj::StringPtr service, kj::Maybe<kj::StringPtr> entrypoint) {
    return makeHttpRequestImpl(service, entrypoint, [](auto& props) { props.setEmptyObject(); });
  };

  // Test 1: Request a non-existent service should fail
  KJ_EXPECT_THROW_MESSAGE("Worker \"nonexistent\" not found",
      getBootstrap("nonexistent", kj::none, [](auto& props) { props.setEmptyObject(); }));

  // Test 2: Get entrypoint for different services
  KJ_EXPECT(makeHttpRequest("hello", kj::none) == "Hello from hello service");
  KJ_EXPECT(makeHttpRequest("world", kj::none) == "Hello from world service");

  // Test 3: Named entrypoint works
  KJ_EXPECT(
      makeHttpRequest("named-entrypoint", "customHandler"_kjc) == "Hello from custom entrypoint");

  // Test 4: Passing props object works
  KJ_EXPECT(makeHttpRequestImpl("props-service", kj::none, [](auto& props) {
    props.setEmptyObject();
    auto properties = props.initProperties(2);
    properties[0].setName("greeting");
    properties[0].setJson("\"Hello\"");
    properties[1].setName("name");
    properties[1].setJson("\"World\"");
  }) == "Props: Hello World");

  // Test 5: Getting an actor works and we can call methods on it
  {
    // Create a deterministic actor ID
    kj::byte actorIdBytes[32] = {};
    for (size_t i = 0; i < sizeof(actorIdBytes); i++) {
      actorIdBytes[i] = static_cast<kj::byte>(i);
    }

    // Helper to make an HTTP request to the actor
    auto makeActorRequest = [&](kj::StringPtr path) -> kj::String {
      auto req = debugPort.getActorRequest();
      req.setService("actor-service");
      req.setEntrypoint("MyActor");
      // Convert actor ID bytes to hex string
      req.setActorId(kj::encodeHex(kj::arrayPtr(actorIdBytes, sizeof(actorIdBytes))));
      auto resp = req.send().wait(test.ws);
      return makeHttpRequestFromBootstrap(resp.getActor(), path);
    };

    // Make a first request to increment the counter
    {
      auto bodyText = makeActorRequest("/increment");
      KJ_EXPECT(bodyText == "Count: 1");
    }

    // Make a second request to increment again - verifies state persistence
    {
      auto bodyText = makeActorRequest("/increment");
      KJ_EXPECT(bodyText == "Count: 2");
    }

    // Make a request to verify the actor ID is correct
    {
      auto bodyText = makeActorRequest("/");

      // The actor should return its ID as a hex string
      // Convert our actor ID bytes to hex string to compare
      kj::String expectedId = kj::encodeHex(kj::arrayPtr(actorIdBytes, sizeof(actorIdBytes)));
      kj::String expectedResponse = kj::str("Actor: ", expectedId);
      KJ_EXPECT(bodyText == expectedResponse, bodyText, expectedResponse);
    }
  }

  // Test 6: Call RPC methods using jsRpcSession with V8-serialized arguments
  {
    // Get dispatcher and JS RPC session - use pipelining because jsRpcSession() doesn't return until session closes
    auto dispatcher =
        getDispatcher("rpc-service", kj::none, [](auto& props) { props.setEmptyObject(); });
    auto rpcSessionReq = dispatcher.jsRpcSessionRequest();
    auto sessionPromise = rpcSessionReq.send();
    auto rpcTarget = sessionPromise.getTopLevel();

    // Test calling add(5, 3) -> 8
    auto v8SerializedArgs = serializeJsArguments({[](jsg::Lock& js) {
      return jsg::JsValue(js.num(5));
    }, [](jsg::Lock& js) { return jsg::JsValue(js.num(3)); }});

    auto callReq = rpcTarget.callRequest();
    callReq.setMethodName("add");
    auto operation = callReq.initOperation();
    auto jsValue = operation.initCallWithArgs();
    jsValue.setV8Serialized(v8SerializedArgs);

    auto callResp = callReq.send().wait(test.ws);
    auto result = callResp.getResult();

    auto resultData = result.getV8Serialized();
    KJ_EXPECT(resultData.size() > 0, "Result should be non-empty");

    auto jsonResult = deserializeV8ToJson(resultData);
    KJ_EXPECT(jsonResult == "8", jsonResult, "Expected result to be 8");
  }
}

KJ_TEST("Server: workerdDebugPort binding current process test") {
  // This test verifies that a worker can use the workerdDebugPort binding to access other services
  // in the same process without opening a network connection.
  TestServer test(R"((
    services = [
      ( name = "target-service",
        worker = (
          compatibilityDate = "2024-01-01",
          modules = [
            ( name = "worker.js",
              esModule =
                `export default {
                `  async fetch(request) {
                `    return new Response("Hello from target!");
                `  }
                `}
                `export let namedHandler = {
                `  async fetch(request) {
                `    return new Response("Hello from named entrypoint!");
                `  }
                `}
            )
          ]
        )
      ),
      ( name = "test-service",
        worker = (
          compatibilityDate = "2024-01-01",
          compatibilityFlags = ["experimental"],
          modules = [
            ( name = "worker.js",
              esModule =
                `export default {
                `  async fetch(request, env, ctx) {
                 `    const client = env.debugPort.current();
                `
                `    // Test 1: Access the default entrypoint
                `    const defaultFetcher = client.getEntrypoint("target-service");
                `    const defaultResp = await defaultFetcher.fetch("http://fake-host/");
                `    const defaultText = await defaultResp.text();
                `    if (defaultText !== "Hello from target!") {
                `      throw new Error("Expected 'Hello from target!' but got: " + defaultText);
                `    }
                `
                `    // Test 2: Access a named entrypoint
                `    const namedFetcher = client.getEntrypoint("target-service", "namedHandler");
                `    const namedResp = await namedFetcher.fetch("http://fake-host/");
                `    const namedText = await namedResp.text();
                `    if (namedText !== "Hello from named entrypoint!") {
                `      throw new Error("Expected 'Hello from named entrypoint!' but got: " + namedText);
                `    }
                `
                `    return new Response("All tests passed!");
                `  }
                `}
            )
          ],
          bindings = [
            ( name = "debugPort",
              workerdDebugPort = void
            )
          ]
        )
      )
    ],
    sockets = [
      ( name = "main", address = "test-addr", service = "test-service" )
    ]
  ))"_kj);

  test.server.allowExperimental();

  test.start();

  // Run the test by invoking the fetch handler
  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "All tests passed!");
}

KJ_TEST("Server: workerdDebugPort binding with props") {
  // This test verifies that props can be passed through the workerdDebugPort binding.
  TestServer test(R"((
    services = [
      ( name = "target-service",
        worker = (
          compatibilityDate = "2024-01-01",
          compatibilityFlags = ["experimental"],
          modules = [
            ( name = "worker.js",
              esModule =
                `import {WorkerEntrypoint} from "cloudflare:workers";
                `export class PropsHandler extends WorkerEntrypoint {
                `  async fetch(request) {
                `    const props = this.ctx.props;
                `    return new Response(JSON.stringify(props));
                `  }
                `}
            )
          ]
        )
      ),
      ( name = "test-service",
        worker = (
          compatibilityDate = "2024-01-01",
          compatibilityFlags = ["experimental"],
          modules = [
            ( name = "worker.js",
              esModule =
                `export default {
                `  async fetch(request, env, ctx) {
                `    // Connect to the debug port
                `    const client = await env.debugPort.connect("debug-addr");
                `
                `    // Test passing props to the entrypoint
                `    const fetcher = client.getEntrypoint(
                `        "target-service", "PropsHandler", {foo: "bar", num: 42});
                `    const resp = await fetcher.fetch("http://fake-host/");
                `    const props = await resp.json();
                `
                `    if (props.foo !== "bar") {
                `      throw new Error("Expected props.foo to be 'bar' but got: " + props.foo);
                `    }
                `    if (props.num !== 42) {
                `      throw new Error("Expected props.num to be 42 but got: " + props.num);
                `    }
                `
                `    return new Response("Props test passed!");
                `  }
                `}
            )
          ],
          bindings = [
            ( name = "debugPort",
              workerdDebugPort = void
            )
          ]
        )
      )
    ],
    sockets = [
      ( name = "main", address = "test-addr", service = "test-service" )
    ]
  ))"_kj);

  test.server.enableDebugPort(kj::str("debug-addr"));
  test.server.allowExperimental();

  test.start();

  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "Props test passed!");
}

KJ_TEST("Server: workerdDebugPort binding getActor") {
  // This test verifies that getActor can be used to access Durable Objects via the debug port.
  TestServer test(R"((
    services = [
      ( name = "do-service",
        worker = (
          compatibilityDate = "2024-01-01",
          compatibilityFlags = ["experimental"],
          modules = [
            ( name = "worker.js",
              esModule =
                `import {DurableObject} from "cloudflare:workers";
                `export default {
                `  async fetch(request) {
                `    return new Response("DO service default handler");
                `  }
                `}
                `export class Counter extends DurableObject {
                `  counter = 0;
                `  async fetch(request) {
                `    this.counter++;
                `    return new Response("Counter: " + this.counter);
                `  }
                `}
            )
          ],
          durableObjectNamespaces = [
            ( className = "Counter",
              uniqueKey = "test-do-key"
            )
          ],
          durableObjectStorage = (inMemory = void)
        )
      ),
      ( name = "test-service",
        worker = (
          compatibilityDate = "2024-01-01",
          compatibilityFlags = ["experimental"],
          modules = [
            ( name = "worker.js",
              esModule =
                `export default {
                `  async fetch(request, env, ctx) {
                `    // Connect to the debug port
                `    const client = await env.debugPort.connect("debug-addr");
                `
                `    // Get the same actor twice using a fixed ID
                `    const actorId = "0".repeat(64);
                `
                `    const actor1 = client.getActor("do-service", "Counter", actorId);
                `    const resp1 = await actor1.fetch("http://fake-host/");
                `    const text1 = await resp1.text();
                `    if (text1 !== "Counter: 1") {
                `      throw new Error("Expected 'Counter: 1' but got: " + text1);
                `    }
                `
                `    // Second request to same actor should increment counter
                `    const actor2 = client.getActor("do-service", "Counter", actorId);
                `    const resp2 = await actor2.fetch("http://fake-host/");
                `    const text2 = await resp2.text();
                `    if (text2 !== "Counter: 2") {
                `      throw new Error("Expected 'Counter: 2' but got: " + text2);
                `    }
                `
                `    // Different actor ID should have independent state (counter starts at 1)
                `    const differentActorId = "1".repeat(64);
                `    const actor3 = client.getActor("do-service", "Counter", differentActorId);
                `    const resp3 = await actor3.fetch("http://fake-host/");
                `    const text3 = await resp3.text();
                `    if (text3 !== "Counter: 1") {
                `      throw new Error("Expected 'Counter: 1' for different actor but got: " + text3);
                `    }
                `
                `    return new Response("DO actor test passed!");
                `  }
                `}
            )
          ],
          bindings = [
            ( name = "debugPort",
              workerdDebugPort = void
            )
          ]
        )
      )
    ],
    sockets = [
      ( name = "main", address = "test-addr", service = "test-service" )
    ]
  ))"_kj);

  test.server.enableDebugPort(kj::str("debug-addr"));
  test.server.allowExperimental();

  test.start();

  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "DO actor test passed!");
}

KJ_TEST("Server: actor body over the debug port keeps its order when returned over JS RPC") {
  // A WorkerEntrypoint gets a streamed body from a Durable Object reached over a capnp connection
  // and returns it over JS RPC. Returning it pumps one ByteStream into another, which shortens the
  // path while the object's writes are still arriving; the bytes must still arrive in order.
  TestServer test(R"((
    services = [
      ( name = "main",
        worker = (
          compatibilityDate = "2024-01-01",
          compatibilityFlags = ["experimental"],
          modules = [
            ( name = "worker.js",
              esModule =
                `import {DurableObject, WorkerEntrypoint} from "cloudflare:workers";
                `
                `// 32-bit words that count up, so a misplaced chunk is easy to spot.
                `const words = new Uint32Array(128 * 1024);
                `for (let i = 0; i < words.length; i++) words[i] = i;
                `const bytes = new Uint8Array(words.buffer);
                `
                `export class Relay extends DurableObject {
                `  fetch(request) {
                `    const params = new URL(request.url).searchParams;
                `    const chunks = Number(params.get("chunks"));
                `    const size = Number(params.get("size"));
                `    const {readable, writable} = new IdentityTransformStream();
                `    const writer = writable.getWriter();
                `    this.ctx.waitUntil((async () => {
                `      const writes = [];
                `      for (let i = 0; i < chunks; i++) {
                `        writes.push(writer.write(bytes.subarray(i * size, (i + 1) * size)));
                `      }
                `      writes.push(writer.write(bytes.subarray(chunks * size)));
                `      await Promise.all(writes);
                `      await writer.close();
                `    })());
                `    return new Response(readable);
                `  }
                `}
                `
                `export class Noop extends WorkerEntrypoint {
                `  noop() {}
                `}
                `
                `export class Rpc extends WorkerEntrypoint {
                `  async relayBody(chunks, size, hops) {
                `    const client = await this.env.debugPort.connect("debug-addr");
                `    const actor = client.getActor("main", "Relay", "0".repeat(64));
                `    const response = await actor.fetch(
                `        `http://relay/?chunks=${chunks}&size=${size}`);
                `    for (let i = 0; i < hops; i++) await this.env.NOOP.noop();
                `    return new Response(response.body);
                `  }
                `}
                `
                `export default {
                `  async fetch(request, env) {
                `    const failures = [];
                `    for (const [chunks, size] of [[64, 4096], [512, 16]]) {
                `      for (let hops = 0; hops < 15; hops++) {
                `        const response = await env.RPC.relayBody(chunks, size, hops);
                `        const got = new Uint32Array(await response.arrayBuffer());
                `        const first = got.findIndex((word, i) => word !== i);
                `        if (got.length !== words.length || first !== -1) {
                `          failures.push(`size=${size} hops=${hops}: length ${got.length}, ` +
                `              `word ${first} is ${got[first]}`);
                `        }
                `      }
                `    }
                `    return new Response(failures.length ? failures.join("\n") : "in order");
                `  }
                `}
            )
          ],
          durableObjectNamespaces = [
            ( className = "Relay", uniqueKey = "relay-key" )
          ],
          durableObjectStorage = (inMemory = void),
          bindings = [
            ( name = "debugPort", workerdDebugPort = void ),
            ( name = "RPC", service = ( name = "main", entrypoint = "Rpc" ) ),
            ( name = "NOOP", service = ( name = "main", entrypoint = "Noop" ) )
          ]
        )
      )
    ],
    sockets = [
      ( name = "main", address = "test-addr", service = "main" )
    ]
  ))"_kj);

  test.server.enableDebugPort(kj::str("debug-addr"));
  test.server.allowExperimental();

  test.start();

  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "in order");
}

KJ_TEST("Server: workerdDebugPort WebSocket passthrough via WorkerEntrypoint") {
  // This test verifies that a WebSocket obtained via the debug port can be passed through
  // a service binding response (from a WorkerEntrypoint). This was previously broken because
  // the debug port connection was destroyed when the intermediate IoContext finished.
  TestServer test(R"((
    services = [
      ( name = "target-service",
        worker = (
          compatibilityDate = "2024-01-01",
          modules = [
            ( name = "worker.js",
              esModule =
                `export default {
                `  async fetch(request) {
                `    // Accept WebSocket upgrade and echo messages with a prefix
                `    const upgradeHeader = request.headers.get("Upgrade");
                `    if (upgradeHeader === "websocket") {
                `      const pair = new WebSocketPair();
                `      pair[1].accept();
                `      pair[1].addEventListener("message", (e) => {
                `        pair[1].send("echo:" + e.data);
                `      });
                `      return new Response(null, { status: 101, webSocket: pair[0] });
                `    }
                `    return new Response("Not a WebSocket request");
                `  }
                `}
            )
          ]
        )
      ),
      ( name = "proxy-service",
        worker = (
          compatibilityDate = "2024-01-01",
          compatibilityFlags = ["experimental"],
          modules = [
            ( name = "worker.js",
              esModule =
                `import {WorkerEntrypoint} from "cloudflare:workers";
                `
                `// This WorkerEntrypoint gets a WebSocket via debug port and passes it through
                `export class Proxy extends WorkerEntrypoint {
                `  async fetch(request) {
                `    const client = await this.env.debugPort.connect("debug-addr");
                `    const fetcher = client.getEntrypoint("target-service");
                `    const response = await fetcher.fetch(request);
                `    if (response.webSocket) {
                `      // Pass through the WebSocket from the debug port
                `      return new Response(null, { status: 101, webSocket: response.webSocket });
                `    }
                `    return response;
                `  }
                `}
                `
                `export default {
                `  async fetch(request, env) {
                `    // Route through the Proxy entrypoint to test WebSocket passthrough
                `    return env.proxy.fetch(request);
                `  }
                `}
            )
          ],
          bindings = [
            ( name = "debugPort", workerdDebugPort = void ),
            ( name = "proxy", service = (name = "proxy-service", entrypoint = "Proxy") )
          ]
        )
      )
    ],
    sockets = [
      ( name = "main", address = "test-addr", service = "proxy-service" )
    ]
  ))"_kj);

  test.server.enableDebugPort(kj::str("debug-addr"));
  test.server.allowExperimental();

  test.start();

  // Connect and upgrade to WebSocket
  auto wsConn = test.connect("test-addr");
  wsConn.upgradeToWebSocket();

  // Send a message and verify we get the echoed response
  // WebSocket frame: 0x81 = final frame + text, 0x05 = payload length 5
  constexpr kj::StringPtr testMessage = "hello"_kj;
  wsConn.send(kj::str("\x81\x05", testMessage));
  wsConn.recvWebSocket("echo:hello");

  // Send another message to verify the connection stays alive
  constexpr kj::StringPtr testMessage2 = "world"_kj;
  wsConn.send(kj::str("\x81\x05", testMessage2));
  wsConn.recvWebSocket("echo:world");
}

// Regression test for AUTOVULN-CLOUDFLARE-WORKERD-100: heap use-after-free in ActorContainer
// when a facet is aborted while a request is pending on the async startup callback. The
// constructor's .then([this]) continuation and the getActor() coroutine both hold references
// to the ForkHub independently of the ActorContainer refcount. Without kj::addRef(*this) in
// getActor()/startRequest(), aborting the facet + dropping JS references can free the
// ActorContainer while the coroutine is still suspended, leading to a UAF when the startup
// promise resolves. With the fix, the pending request rejects cleanly with the abort error.
KJ_TEST("Server: DO facet abort during pending startup") {
  kj::StringPtr config = R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2026-04-01",
          modules = [
            ( name = "main.js",
              esModule =
                `import { DurableObject } from "cloudflare:workers";
                `
                `let startupResolve;
                `
                `export default {
                `  async fetch(request, env, ctx) {
                `    let id = ctx.exports.Parent.idFromName("test");
                `    let actor = ctx.exports.Parent.get(id);
                `    return await actor.fetch(request);
                `  }
                `}
                `
                `export class Parent extends DurableObject {
                `  async fetch(request) {
                `    // Create a facet with a startup callback that we control.
                `    // The callback returns a promise that won't resolve until we say so.
                `    let startupPromise = new Promise(resolve => { startupResolve = resolve; });
                `
                `    let facet = this.ctx.facets.get("child", async () => {
                `      await startupPromise;
                `      return { class: this.ctx.exports.Child };
                `    });
                `
                `    // Send an RPC to the facet. This will suspend in getActor() waiting
                `    // for the startup callback to resolve.
                `    let rpcPromise = facet.ping().catch(err => "caught: " + err.message);
                `
                `    // Abort the facet while the RPC is pending. This drops one ref on the
                `    // ActorContainer (from the parent's facets map).
                `    this.ctx.facets.abort("child", new Error("aborted during startup"));
                `    facet = null;
                `    gc();
                `    // Now resolve the startup callback. Without the fix, the .then([this])
                `    // continuation would run on freed memory (UAF). With the fix, the
                `    // coroutine holds a self-ref so the container stays alive, and
                `    // requireNotBroken() after co_await rejects the request cleanly.
                `    startupResolve();
                `
                `    let result = await rpcPromise;
                `    return new Response(result);
                `  }
                `}
                `
                `export class Child extends DurableObject {
                `  ping() { return "pong"; }
                `}
            )
          ],
          durableObjectNamespaces = [
            ( className = "Parent",
              uniqueKey = "parentkey",
            )
          ],
          durableObjectStorage = (localDisk = "my-disk")
        )
      ),
      ( name = "my-disk",
        disk = (
          path = "../../do-storage",
          writable = true,
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj;

  TestServer test(config);
  test.root->openSubdir(kj::Path({"do-storage"_kj}), kj::WriteMode::CREATE);
  test.server.allowExperimental();
  test.start();

  auto conn = test.connect("test-addr");
  conn.sendHttpGet("/");

  // The response should contain the caught abort error message, proving the request
  // was rejected cleanly rather than crashing with a UAF.
  conn.recvHttp200("caught: aborted during startup");
}

KJ_TEST("Server: ctx.access from accessBlobHeader on Worker") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2025-08-01",
          accessBlobHeader = "MF-Access-Blob",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env, ctx) {
                `    if (!ctx.access) return new Response("no-access");
                `    const identity = await ctx.access.getIdentity();
                `    return new Response(JSON.stringify({
                `      aud: ctx.access.aud,
                `      identity: identity,
                `    }));
                `  }
                `}
            )
          ],
        )
      )
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello",
        http = ()
      )
    ]
  ))"_kj);

  test.server.allowExperimental();
  test.start();
  auto conn = test.connect("test-addr");

  // Request with access blob header — ctx.access should be populated.
  conn.send(R"(GET / HTTP/1.1
Host: foo
MF-Access-Blob: {"app_aud":"test-aud-12345","jwt_claims":{"email":"test@example.com"}}

)"_kj);
  conn.recvHttp200(R"({"aud":"test-aud-12345"})");

  // Request without the header — ctx.access should be undefined.
  conn.httpGet200("/", "no-access");
}

KJ_TEST("Server: ctx.access belongs to the request its ctx was created for") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2025-08-01",
          accessBlobHeader = "MF-Access-Blob",
          modules = [
            ( name = "main.js",
              esModule =
                `let stashed;
                `export default {
                `  async fetch(request, env, ctx) {
                `    if (new URL(request.url).pathname == "/stash") {
                `      stashed = ctx;
                `      return new Response("stashed");
                `    }
                `    let stashedAud;
                `    try {
                `      stashedAud = String(stashed.access?.aud);
                `    } catch (e) {
                `      stashedAud = e.message.startsWith(
                `          "Cannot perform I/O on behalf of a different request") ? "threw" : e.message;
                `    }
                `    return new Response(stashedAud + " " + ctx.access?.aud);
                `  }
                `}
            )
          ],
        )
      )
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello",
        http = ()
      )
    ]
  ))"_kj);

  test.server.allowExperimental();
  test.start();
  auto conn = test.connect("test-addr");

  // The stashed ctx's `access` is first read during the second request. It must still describe
  // the first request, so reading its audience throws rather than reporting the reader's.
  conn.send(R"(GET /stash HTTP/1.1
Host: foo
MF-Access-Blob: {"app_aud":"aud-a"}

)"_kj);
  conn.recvHttp200("stashed");
  conn.send(R"(GET /read HTTP/1.1
Host: foo
MF-Access-Blob: {"app_aud":"aud-b"}

)"_kj);
  conn.recvHttp200("threw aud-b");

  // A stashed ctx whose request had no Access stays without it, even when read from a request
  // that has Access.
  conn.httpGet200("/stash", "stashed");
  conn.send(R"(GET /read HTTP/1.1
Host: foo
MF-Access-Blob: {"app_aud":"aud-c"}

)"_kj);
  conn.recvHttp200("undefined aud-c");
}

KJ_TEST("Server: a ctx shared by every request has no ctx.access") {
  // Under nonclass_entrypoint_reuses_ctx_across_invocations every request gets the ctx created
  // when the Worker started, which belongs to no request, so it must not take on the Access
  // identity of whichever request reads it first.
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2025-08-01",
          compatibilityFlags = ["nonclass_entrypoint_reuses_ctx_across_invocations"],
          accessBlobHeader = "MF-Access-Blob",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env, ctx) {
                `    return new Response(String(ctx.access?.aud));
                `  }
                `}
            )
          ],
        )
      )
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello",
        http = ()
      )
    ]
  ))"_kj);

  test.server.allowExperimental();
  test.start();
  auto conn = test.connect("test-addr");

  conn.send(R"(GET / HTTP/1.1
Host: foo
MF-Access-Blob: {"app_aud":"aud-a"}

)"_kj);
  conn.recvHttp200("undefined");
  conn.send(R"(GET / HTTP/1.1
Host: foo
MF-Access-Blob: {"app_aud":"aud-b"}

)"_kj);
  conn.recvHttp200("undefined");
}

KJ_TEST("Server: ctx.access.getIdentity() dispatches to accessBindingService") {
  // Exercises the full channel-based identity dispatch path with two workers:
  //   - main-worker: has accessBlobHeader + accessBindingService configured
  //   - access-binding: implements getIdentity via WorkerEntrypoint, reads ctx.props
  //
  // The request flow is: AccessHeaderExtractor parses the blob header into BlobAccessInfo,
  // getIdentity() dispatches via Fetcher(channel), startSubrequest() intercepts the access
  // binding channel and injects per-request props via forProps({aud, jwtClaims}), and the
  // binding worker returns an identity object derived from ctx.props.
  TestServer test(R"((
    services = [
      ( name = "main-worker",
        worker = (
          compatibilityDate = "2025-08-01",
          compatibilityFlags = ["experimental"],
          accessBlobHeader = "MF-Access-Blob",
          accessBindingService = (name = "access-binding", entrypoint = "AccessBinding"),
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env, ctx) {
                `    if (!ctx.access) return new Response("no-access");
                `    const identity = await ctx.access.getIdentity();
                `    return new Response(JSON.stringify({
                `      aud: ctx.access.aud,
                `      identity: identity,
                `    }));
                `  }
                `}
            )
          ],
        )
      ),
      ( name = "access-binding",
        worker = (
          compatibilityDate = "2025-08-01",
          compatibilityFlags = ["experimental"],
          modules = [
            ( name = "main.js",
              esModule =
                `import {WorkerEntrypoint} from "cloudflare:workers";
                `export default {
                `  async fetch(request) {
                `    return new Response("not used");
                `  }
                `}
                `export class AccessBinding extends WorkerEntrypoint {
                `  async getIdentity() {
                `    return {
                `      email: this.ctx.props.jwtClaims?.email ?? "unknown",
                `      aud: this.ctx.props.aud,
                `    };
                `  }
                `}
            )
          ],
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "main-worker",
        http = ()
      )
    ]
  ))"_kj);

  test.server.allowExperimental();
  test.start();
  auto conn = test.connect("test-addr");

  // Request with access blob header + jwt_claims — getIdentity should return the identity.
  conn.send(R"(GET / HTTP/1.1
Host: foo
MF-Access-Blob: {"app_aud":"test-aud-99","jwt_claims":{"email":"user@example.com"}}

)"_kj);
  conn.recvHttp200(
      R"({"aud":"test-aud-99","identity":{"email":"user@example.com","aud":"test-aud-99"}})");

  // Request with access blob header but no jwt_claims — getIdentity should still work,
  // jwtClaims will be undefined in the binding worker's ctx.props.
  conn.send(R"(GET / HTTP/1.1
Host: foo
MF-Access-Blob: {"app_aud":"test-aud-42"}

)"_kj);
  conn.recvHttp200(R"({"aud":"test-aud-42","identity":{"email":"unknown","aud":"test-aud-42"}})");

  // Request without the header — ctx.access should be undefined.
  conn.httpGet200("/", "no-access");
}

KJ_TEST("Server: ctx.access is undefined without accessBlobHeader config") {
  TestServer test(singleWorker(R"((
    compatibilityDate = "2025-08-01",
    modules = [
      ( name = "main.js",
        esModule =
          `export default {
          `  async fetch(request, env, ctx) {
          `    return new Response(String(ctx.access));
          `  }
          `}
      )
    ],
  ))"_kj));

  test.start();
  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "undefined");
}

KJ_TEST("Server: accessBlobHeader rejects malformed blobs") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2025-08-01",
          accessBlobHeader = "MF-Access-Blob",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env, ctx) {
                `    return new Response("should not reach here");
                `  }
                `}
            )
          ],
        )
      )
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello",
        http = ()
      )
    ]
  ))"_kj);

  test.server.allowExperimental();
  test.start();

  // Each malformed blob should result in a 500 with Connection: close,
  // so a new connection is needed for each case.

  // Case 1: Invalid JSON syntax.
  {
    KJ_EXPECT_LOG(ERROR, "Uncaught exception");
    auto conn = test.connect("test-addr");
    conn.send(R"(GET / HTTP/1.1
Host: foo
MF-Access-Blob: not-valid-json

)"_kj);
    conn.recv(R"(
      HTTP/1.1 500 Internal Server Error
      Connection: close
      Content-Length: 21

      Internal Server Error)"_blockquote);
  }

  // Case 2: Valid JSON but not an object.
  {
    KJ_EXPECT_LOG(ERROR, "accessBlobHeader value must be a JSON object");
    auto conn = test.connect("test-addr");
    conn.send(R"(GET / HTTP/1.1
Host: foo
MF-Access-Blob: "just-a-string"

)"_kj);
    conn.recv(R"(
      HTTP/1.1 500 Internal Server Error
      Connection: close
      Content-Length: 21

      Internal Server Error)"_blockquote);
  }

  // Case 3: app_aud field is not a string.
  {
    KJ_EXPECT_LOG(ERROR, "access blob `app_aud` must be a string");
    auto conn = test.connect("test-addr");
    conn.send(R"(GET / HTTP/1.1
Host: foo
MF-Access-Blob: {"app_aud":123}

)"_kj);
    conn.recv(R"(
      HTTP/1.1 500 Internal Server Error
      Connection: close
      Content-Length: 21

      Internal Server Error)"_blockquote);
  }

  // Case 4: Missing app_aud field entirely.
  {
    KJ_EXPECT_LOG(ERROR, "accessBlobHeader JSON must contain an `app_aud` field");
    auto conn = test.connect("test-addr");
    conn.send(R"(GET / HTTP/1.1
Host: foo
MF-Access-Blob: {"jwt_claims":{"email":"test@example.com"}}

)"_kj);
    conn.recv(R"(
      HTTP/1.1 500 Internal Server Error
      Connection: close
      Content-Length: 21

      Internal Server Error)"_blockquote);
  }

  // Case 5: jwt_claims field is not an object.
  {
    KJ_EXPECT_LOG(ERROR, "access blob `jwt_claims` must be a JSON object");
    auto conn = test.connect("test-addr");
    conn.send(R"(GET / HTTP/1.1
Host: foo
MF-Access-Blob: {"app_aud":"valid-aud","jwt_claims":"not-an-object"}

)"_kj);
    conn.recv(R"(
      HTTP/1.1 500 Internal Server Error
      Connection: close
      Content-Length: 21

      Internal Server Error)"_blockquote);
  }
}

KJ_TEST("Server: handler validation does not evaluate unrelated getters") {
  TestServer test(singleWorker(R"((
    compatibilityDate = "2026-07-30",
    modules = [
      ( name = "main.js",
        esModule =
          `export default {
          `  fetch() {
          `    return new Response("ok");
          `  },
          `  get unrelated() {
          `    return NOT_DEFINED_ANYWHERE;
          `  }
          `}
      )
    ]
  ))"_kj));

  test.start();
  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "ok");
}

KJ_TEST("Server: a dynamic worker a Durable Object holds does not leak") {
  TestServer test(R"((
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2025-01-01",
          compatibilityFlags = ["experimental"],
          modules = [
            ( name = "main.js",
              esModule =
                `import {DurableObject} from "cloudflare:workers";
                `export class Holder extends DurableObject {
                `  async fetch(req) {
                `    this.worker = this.env.LOADER.load({
                `      compatibilityDate: "2025-01-01",
                `      mainModule: "main.js",
                `      modules: {
                `        "main.js": "export default { fetch() { return new Response('OK'); } }",
                `      },
                `    });
                `    return this.worker.getEntrypoint().fetch(req);
                `  }
                `}
                `export default {
                `  fetch(req, env) {
                `    return env.HOLDER.get(env.HOLDER.idFromName("holder")).fetch(req);
                `  }
                `}
            )
          ],
          bindings = [
            ( name = "LOADER", workerLoader = () ),
            ( name = "HOLDER", durableObjectNamespace = "Holder" ),
          ],
          durableObjectNamespaces = [( className = "Holder", uniqueKey = "holder" )],
          durableObjectStorage = (inMemory = void),
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  ))"_kj);

  test.server.allowExperimental();
  test.start();
  auto conn = test.connect("test-addr");
  conn.httpGet200("/", "OK");

  // The server's drop aborts the object, which drops its hold on the dynamic worker's stub, and
  // then clears the factory's tasks, the stub's unlink among them. `~TestServer` fails the case
  // if the worker still holds the factory.
}

KJ_TEST("Server: a service that fails to start does not leak the services before it") {
  TestServer test(R"((
    services = [
      ( name = "first",
        worker = (
          compatibilityDate = "2024-01-01",
          modules = [
            ( name = "main.js",
              esModule = `export class MyActor {}
            )
          ],
          durableObjectNamespaces = [( className = "MyActor", uniqueKey = "key" )],
          durableObjectStorage = (inMemory = void),
        )
      ),
      ( name = "second",
        worker = (
          compatibilityDate = "2024-01-01",
          modules = [
            ( name = "main.js",
              esModule = `export default {}
            )
          ],
          bindings = [( name = "param", parameter = (type = (text = void)) )],
        )
      ),
    ],
  ))"_kj);

  // `~TestServer` fails the case if "first" still holds the factory.
  KJ_EXPECT_THROW_MESSAGE(
      "TODO(beta): parameters", test.server.run(v8System, *test.config).wait(test.ws));
}

}  // namespace
}  // namespace workerd::server
