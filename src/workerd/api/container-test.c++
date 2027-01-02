// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "container.h"

#include <workerd/api/http.h>
#include <workerd/io/observer.h>
#include <workerd/io/worker-interface.h>
#include <workerd/jsg/script.h>
#include <workerd/tests/guarded-response.h>
#include <workerd/tests/test-fixture.h>
#include <workerd/util/stream-utils.h>

#include <capnp/compat/byte-stream.h>
#include <capnp/message.h>
#include <capnp/rpc-twoparty.h>
#include <kj/test.h>

namespace workerd::api {
namespace {

constexpr tracing::TraceId EXPECTED_TRACE_ID(0x0123456789abcdef, 0xfedcba9876543210);
constexpr tracing::SpanId EXPECTED_PARENT_SPAN_ID(0x123456789abcdef0);
constexpr tracing::TraceFlags EXPECTED_TRACE_FLAGS(0x01);

void expectSpanContext(rpc::SpanContext::Reader reader) {
  auto spanContext = tracing::SpanContext::fromCapnp(reader);
  KJ_EXPECT(spanContext.getTraceId() == EXPECTED_TRACE_ID);
  KJ_EXPECT(KJ_ASSERT_NONNULL(spanContext.getSpanId()) == EXPECTED_PARENT_SPAN_ID);
  KJ_EXPECT(KJ_ASSERT_NONNULL(spanContext.getTraceFlags()) == EXPECTED_TRACE_FLAGS);
}

class TracingRequestObserver final: public RequestObserver {
 public:
  SpanParent getSpan() override {
    return SpanParent::fromSpanContext(
        tracing::SpanContext(EXPECTED_TRACE_ID, EXPECTED_PARENT_SPAN_ID, EXPECTED_TRACE_FLAGS));
  }
};

struct CapturedInstance {
  bool isCustom = false;
  kj::String named;
  kj::String image;
  kj::String containerSnapshotId;
  double vcpu = 0;
  uint64_t memoryMib = 0;
  uint64_t diskMb = 0;
};

class MockContainerServer final: public rpc::Container::Server {
 public:
  explicit MockContainerServer(kj::Own<kj::PromiseFulfiller<CapturedInstance>> fulfiller)
      : startFulfiller(kj::mv(fulfiller)) {}
  MockContainerServer(bool& directoryCalled, bool& containerCalled)
      : directoryCalled(directoryCalled),
        containerCalled(containerCalled) {}

  kj::Promise<void> start(StartContext context) override {
    auto params = context.getParams();
    auto instance = params.getInstance();
    CapturedInstance captured;
    auto source = params.getSource();
    if (source.which() == rpc::Container::StartParams::Source::IMAGE) {
      captured.image = kj::str(source.getImage());
    } else if (source.which() == rpc::Container::StartParams::Source::CONTAINER_SNAPSHOT_ID) {
      captured.containerSnapshotId = kj::str(source.getContainerSnapshotId());
    }
    switch (instance.which()) {
      case rpc::Container::StartInstance::NAMED:
        captured.named = kj::str(instance.getNamed());
        break;
      case rpc::Container::StartInstance::CUSTOM: {
        auto custom = instance.getCustom();
        captured.isCustom = true;
        captured.vcpu = custom.getVcpu();
        captured.memoryMib = custom.getMemoryMib();
        captured.diskMb = custom.getDiskMb();
        break;
      }
    }
    KJ_REQUIRE_NONNULL(startFulfiller)->fulfill(kj::mv(captured));
    return kj::READY_NOW;
  }

  kj::Promise<void> monitor(MonitorContext context) override {
    return kj::NEVER_DONE;
  }

  kj::Promise<void> snapshotDirectory(SnapshotDirectoryContext context) override {
    auto params = context.getParams();
    KJ_EXPECT(params.hasSpanContext());
    expectSpanContext(params.getSpanContext());
    KJ_EXPECT(params.getDir() == "/data");
    KJ_EXPECT(params.getName() == "directory-snapshot");
    KJ_REQUIRE_NONNULL(directoryCalled) = true;

    auto snapshot = context.getResults().initSnapshot();
    snapshot.setId("directory-snapshot-id");
    snapshot.setSize(123);
    snapshot.setDir(params.getDir());
    snapshot.setName(params.getName());
    return kj::READY_NOW;
  }

  kj::Promise<void> snapshotContainer(SnapshotContainerContext context) override {
    auto params = context.getParams();
    KJ_EXPECT(params.hasSpanContext());
    expectSpanContext(params.getSpanContext());
    KJ_EXPECT(params.getName() == "container-snapshot");
    KJ_REQUIRE_NONNULL(containerCalled) = true;

    auto snapshot = context.getResults().initSnapshot();
    snapshot.setId("container-snapshot-id");
    snapshot.setSize(456);
    snapshot.setName(params.getName());
    return kj::READY_NOW;
  }

 private:
  kj::Maybe<kj::Own<kj::PromiseFulfiller<CapturedInstance>>> startFulfiller;
  kj::Maybe<bool&> directoryCalled;
  kj::Maybe<bool&> containerCalled;
};

class RestartContainerServer final: public rpc::Container::Server {
 public:
  kj::Promise<void> start(StartContext context) override {
    return kj::READY_NOW;
  }

  kj::Promise<void> monitor(MonitorContext context) override {
    if (++monitorCount > 1) {
      context.getResults().setExitCode(0);
      return kj::READY_NOW;
    }

    auto paf = kj::newPromiseAndFulfiller<void>();
    pendingMonitor = kj::mv(context);
    monitorFulfiller = kj::mv(paf.fulfiller);
    return kj::mv(paf.promise);
  }

  kj::Promise<void> destroy(DestroyContext context) override {
    KJ_REQUIRE(monitorCount == 1);
    KJ_REQUIRE_NONNULL(pendingMonitor).getResults().setExitCode(0);
    KJ_REQUIRE_NONNULL(monitorFulfiller)->fulfill();
    return kj::READY_NOW;
  }

 private:
  uint monitorCount = 0;
  kj::Maybe<MonitorContext> pendingMonitor;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> monitorFulfiller;
};

struct StartCancelObservations {
  uint startCount = 0;
  bool startInFlight = false;
  uint startCanceledCount = 0;
  uint startCompletedCount = 0;
  uint destroyCount = 0;
  bool startAlreadyCanceledOnDestroyEntry = false;
};

// Simulates a container runtime where destroy() queues behind an in-flight start() until start()
// either finishes or is canceled, then resolves monitor() with exit code 0.
class BlockedStartContainerServer final: public rpc::Container::Server {
 public:
  struct Options {
    kj::Maybe<kj::Promise<void>> firstStartGate = kj::none;
    kj::Maybe<kj::Promise<void>> firstMonitorGate = kj::none;
    bool resolveMonitorAfterRestart = false;
  };

  BlockedStartContainerServer(StartCancelObservations& observations, Options options)
      : observations(observations),
        nextStartGate(kj::mv(options.firstStartGate)),
        resolveMonitorAfterRestart(options.resolveMonitorAfterRestart),
        nextMonitorGate(kj::mv(options.firstMonitorGate)) {}

  kj::Promise<void> start(StartContext context) override {
    ++observations.startCount;
    KJ_IF_SOME(gate, nextStartGate) {
      auto wait = kj::mv(gate);
      nextStartGate = kj::none;
      auto unblocked = kj::newPromiseAndFulfiller<void>();
      startUnblocked = unblocked.promise.fork();
      observations.startInFlight = true;
      auto onExit =
          kj::defer([&obs = observations, fulfiller = kj::mv(unblocked.fulfiller)]() mutable {
        if (obs.startInFlight) {
          obs.startInFlight = false;
          ++obs.startCanceledCount;
        }
        fulfiller->fulfill();
      });
      try {
        co_await wait;
      } catch (...) {
        observations.startInFlight = false;
        throw;
      }
      observations.startInFlight = false;
      ++observations.startCompletedCount;
      co_return;
    }
    ++observations.startCompletedCount;
  }

  kj::Promise<void> monitor(MonitorContext context) override {
    KJ_IF_SOME(gate, nextMonitorGate) {
      auto wait = kj::mv(gate);
      nextMonitorGate = kj::none;
      co_await wait;
      context.getResults().setExitCode(0);
      co_return;
    }
    if (resolveMonitorAfterRestart && observations.startCount > 1) {
      context.getResults().setExitCode(0);
      co_return;
    }
    auto paf = kj::newPromiseAndFulfiller<void>();
    pendingMonitor = kj::mv(context);
    monitorFulfiller = kj::mv(paf.fulfiller);
    co_await paf.promise;
  }

  kj::Promise<void> destroy(DestroyContext context) override {
    if (!observations.startInFlight) {
      observations.startAlreadyCanceledOnDestroyEntry = true;
    }
    KJ_IF_SOME(unblocked, startUnblocked) {
      co_await unblocked.addBranch();
    }
    ++observations.destroyCount;
    KJ_IF_SOME(m, pendingMonitor) {
      m.getResults().setExitCode(0);
      pendingMonitor = kj::none;
    }
    KJ_IF_SOME(f, monitorFulfiller) {
      f->fulfill();
      monitorFulfiller = kj::none;
    }
  }

 private:
  StartCancelObservations& observations;
  kj::Maybe<kj::Promise<void>> nextStartGate;
  bool resolveMonitorAfterRestart;
  kj::Maybe<kj::Promise<void>> nextMonitorGate;
  kj::Maybe<kj::ForkedPromise<void>> startUnblocked;
  kj::Maybe<MonitorContext> pendingMonitor;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> monitorFulfiller;
};

// Records the arguments passed to exec()/resize() so tests can assert the pty option is piped
// through correctly.
struct ExecObservations {
  bool execCalled = false;
  bool hadPty = false;
  uint initialCols = 0;
  uint initialRows = 0;
  uint resizeCols = 0;
  uint resizeRows = 0;
  kj::Vector<int> killSignals;
};

class MockExecProcessHandle final: public rpc::Container::ProcessHandle::Server {
 public:
  MockExecProcessHandle(capnp::ByteStreamFactory& byteStreamFactory,
      ExecObservations& observations,
      kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> resizeFulfiller,
      kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> failWait)
      : byteStreamFactory(byteStreamFactory),
        observations(observations),
        resizeFulfiller(kj::mv(resizeFulfiller)),
        failWait(kj::mv(failWait)) {}

  kj::Promise<void> wait(WaitContext context) override {
    KJ_IF_SOME(fulfiller, failWait) {
      fulfiller->fulfill();
      return KJ_EXCEPTION(DISCONNECTED, "container went away");
    }
    context.getResults().setExitCode(0);
    return kj::READY_NOW;
  }

  kj::Promise<void> stdinWriter(StdinWriterContext context) override {
    context.getResults().setWriter(byteStreamFactory.kjToCapnp(
        capnp::ExplicitEndOutputStream::wrap(newNullOutputStream(), []() {})));
    return kj::READY_NOW;
  }

  kj::Promise<void> kill(KillContext context) override {
    observations.killSignals.add(context.getParams().getSigno());
    return kj::READY_NOW;
  }

  kj::Promise<void> resize(ResizeContext context) override {
    observations.resizeCols = context.getParams().getCols();
    observations.resizeRows = context.getParams().getRows();
    KJ_IF_SOME(fulfiller, resizeFulfiller) {
      fulfiller->fulfill();
    }
    return kj::READY_NOW;
  }

 private:
  capnp::ByteStreamFactory& byteStreamFactory;
  ExecObservations& observations;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> resizeFulfiller;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> failWait;
};

class MockExecContainerServer final: public rpc::Container::Server {
 public:
  // If `spawned` is set, exec() returns the process only once it resolves. With `failWait`, the
  // process's wait() fails and stderr is written only after that. With `stdoutText`, that is written
  // to stdout and stderr stays open.
  MockExecContainerServer(capnp::ByteStreamFactory& byteStreamFactory,
      ExecObservations& observations,
      kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> resizeFulfiller,
      kj::Maybe<kj::Promise<void>> spawned = kj::none,
      kj::StringPtr stderrText = nullptr,
      bool failWait = false,
      kj::StringPtr stdoutText = nullptr)
      : byteStreamFactory(byteStreamFactory),
        observations(observations),
        resizeFulfiller(kj::mv(resizeFulfiller)),
        spawned(kj::mv(spawned)),
        stderrText(stderrText),
        failWait(failWait),
        stdoutText(stdoutText) {}

  kj::Promise<void> monitor(MonitorContext context) override {
    return kj::NEVER_DONE;
  }

  kj::Promise<void> exec(ExecContext context) override {
    observations.execCalled = true;
    auto params = context.getParams().getParams();
    observations.hadPty = params.hasPty();
    if (params.hasPty()) {
      observations.initialCols = params.getPty().getCols();
      observations.initialRows = params.getPty().getRows();
    }

    KJ_IF_SOME(promise, spawned) {
      auto wait = kj::mv(promise);
      spawned = kj::none;
      co_await wait;
    }

    if (stderrText != nullptr && context.getParams().hasStdoutWriter()) {
      // Never written or ended, so stdout stays open.
      openStdout = byteStreamFactory.capnpToKjExplicitEnd(context.getParams().getStdoutWriter());
    }

    kj::Promise<void> beforeStderr = kj::READY_NOW;
    kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> waitFailed;
    if (failWait) {
      auto paf = kj::newPromiseAndFulfiller<void>();
      beforeStderr = kj::mv(paf.promise);
      waitFailed = kj::mv(paf.fulfiller);
    }

    if (stdoutText != nullptr) {
      openStderr = byteStreamFactory.capnpToKjExplicitEnd(context.getParams().getStderrWriter());
      auto out = byteStreamFactory.capnpToKjExplicitEnd(context.getParams().getStdoutWriter());
      auto& ref = *out;
      stdoutWrite = ref.write(stdoutText.asBytes())
                        .then([&ref]() { return ref.end(); })
                        .attach(kj::mv(out))
                        .eagerlyEvaluate([](kj::Exception&&) {});
    } else if (context.getParams().hasStderrWriter()) {
      auto out = byteStreamFactory.capnpToKjExplicitEnd(context.getParams().getStderrWriter());
      auto& ref = *out;
      // Not awaited: nothing reads the pipe until exec() has returned.
      stderrWrite = beforeStderr.then([this, &ref]() { return ref.write(stderrText.asBytes()); })
                        .then([&ref]() { return ref.end(); })
                        .attach(kj::mv(out))
                        .eagerlyEvaluate([](kj::Exception&&) {});
    }

    auto process = context.getResults().initProcess();
    process.setPid(4321);
    process.setHandle(kj::heap<MockExecProcessHandle>(
        byteStreamFactory, observations, kj::mv(resizeFulfiller), kj::mv(waitFailed)));
  }

 private:
  capnp::ByteStreamFactory& byteStreamFactory;
  ExecObservations& observations;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> resizeFulfiller;
  kj::Maybe<kj::Promise<void>> spawned;
  kj::StringPtr stderrText;
  bool failWait;
  kj::StringPtr stdoutText;
  kj::Promise<void> stderrWrite = nullptr;
  kj::Promise<void> stdoutWrite = nullptr;
  kj::Maybe<kj::Own<capnp::ExplicitEndOutputStream>> openStdout;
  kj::Maybe<kj::Own<capnp::ExplicitEndOutputStream>> openStderr;
};

struct CapturedDirectorySnapshot {
  bool hasSnapshotId = false;
  kj::String snapshotId;
  kj::String restorePath;
};

// Captures the directorySnapshots forwarded by Container::start() so tests can assert how each
// DirectorySnapshotRestoreParams is translated into the RPC request.
class DirectorySnapshotStartServer final: public rpc::Container::Server {
 public:
  explicit DirectorySnapshotStartServer(kj::Vector<CapturedDirectorySnapshot>& captured)
      : captured(captured) {}

  kj::Promise<void> start(StartContext context) override {
    for (auto entry: context.getParams().getDirectorySnapshots()) {
      captured.add(CapturedDirectorySnapshot{
        .hasSnapshotId = entry.hasSnapshotId(),
        .snapshotId = kj::str(entry.getSnapshotId()),
        .restorePath = kj::str(entry.getRestorePath()),
      });
    }
    return kj::READY_NOW;
  }

  kj::Promise<void> monitor(MonitorContext context) override {
    return kj::NEVER_DONE;
  }

 private:
  kj::Vector<CapturedDirectorySnapshot>& captured;
};

Container::DirectorySnapshot makeDirectorySnapshot(kj::StringPtr id, kj::StringPtr dir) {
  return Container::DirectorySnapshot{
    .id = kj::str(id),
    .size = 0,
    .dir = kj::str(dir),
    .name = kj::none,
  };
}

// A Container pools tunnels for at most this many distinct ports (MAX_CACHED_TCP_PORTS in
// container.c++); any further port gets a fresh tunnel per request.
constexpr int MAX_POOLED_PORTS = 4;

enum class PortPooling { POOLED, UNPOOLED };

// With PortPooling::UNPOOLED, fills the Container's tunnel pool with other ports, so that ports
// requested afterwards take the non-pooled path.
void setUpPortPooling(jsg::Lock& js, Container& container, PortPooling pooling) {
  if (pooling == PortPooling::UNPOOLED) {
    for (int i = 0; i < MAX_POOLED_PORTS; i++) {
      container.getTcpPort(js, 9000 + i);
    }
  }
}

enum class ResponseMode {
  KEEP_ALIVE,
  CLOSE_AFTER_RESPONSE,
  CLOSE_DELIMITED,
  CONNECTION_CLOSE,
  MALFORMED_KEEP_OPEN,
  TRUNCATED_DISCONNECT,
  CONNECT_FAILURE,
  UPSTREAM_FAILURE,
  UPSTREAM_END_FAILURE,
  // Port.connect() hands out a SubstreamFailingUp as `up` before it returns, then fails.
  PIPELINED_CONNECT_FAILURE,
  // Port.connect() drops `down`, then fails.
  DOWN_DROPPED_CONNECT_FAILURE,
};

enum class WaitForClose { NO, YES };

class FailingOutput final: public kj::AsyncOutputStream {
 public:
  kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buffer) override {
    return JSG_KJ_EXCEPTION(DISCONNECTED, Error, "Upstream write failed");
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    return JSG_KJ_EXCEPTION(DISCONNECTED, Error, "Upstream write failed");
  }

  kj::Promise<void> whenWriteDisconnected() override {
    return kj::NEVER_DONE;
  }
};

class FailingEndOutput final: public capnp::ExplicitEndOutputStream {
 public:
  kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buffer) override {
    return kj::READY_NOW;
  }

  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
    return kj::READY_NOW;
  }

  kj::Promise<void> whenWriteDisconnected() override {
    return kj::NEVER_DONE;
  }

  kj::Promise<void> end() override {
    return JSG_KJ_EXCEPTION(DISCONNECTED, Error, "Upstream end failed");
  }
};

// The `up` of a tunnel that fails to open: writes are accepted while the tunnel is set up, and
// getSubstream() fails with an error other than Port.connect()'s.
class SubstreamFailingUp final: public capnp::ByteStream::Server {
 public:
  explicit SubstreamFailingUp(bool& substreamRequested): substreamRequested(substreamRequested) {}

  kj::Promise<void> write(WriteContext context) override {
    return kj::READY_NOW;
  }

  kj::Promise<void> end(EndContext context) override {
    return kj::READY_NOW;
  }

  kj::Promise<void> getSubstream(GetSubstreamContext context) override {
    substreamRequested = true;
    return JSG_KJ_EXCEPTION(FAILED, Error, "Testing getSubstream() error");
  }

 private:
  bool& substreamRequested;
};

// Forwards to `inner`, recording whether getSubstream() was called.
class RecordingStream final: public capnp::ByteStream::Server {
 public:
  RecordingStream(capnp::ByteStream::Client inner, bool& substreamRequested)
      : inner(kj::mv(inner)),
        substreamRequested(substreamRequested) {}

  kj::Promise<void> write(WriteContext context) override {
    auto params = context.getParams();
    auto req = inner.writeRequest(params.totalSize());
    req.setBytes(params.getBytes());
    return req.send();
  }

  kj::Promise<void> end(EndContext context) override {
    return context.tailCall(inner.endRequest(capnp::MessageSize{2, 0}));
  }

  kj::Promise<void> getSubstream(GetSubstreamContext context) override {
    substreamRequested = true;
    auto params = context.getParams();
    auto req = inner.getSubstreamRequest(params.totalSize());
    req.setCallback(params.getCallback());
    req.setLimit(params.getLimit());
    return context.tailCall(kj::mv(req));
  }

 private:
  capnp::ByteStream::Client inner;
  bool& substreamRequested;
};

// Reports a length, so that the HTTP client sends Content-Length and passes the body's pump through
// to the connection.
class KnownLengthInput final: public kj::AsyncInputStream {
 public:
  KnownLengthInput(kj::AsyncInputStream& inner, uint64_t length): inner(inner), length(length) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    return inner.tryRead(buffer, minBytes, maxBytes);
  }

  kj::Maybe<size_t> tryReadSync(kj::ArrayPtr<kj::byte> buffer, size_t minBytes) override {
    return inner.tryReadSync(buffer, minBytes);
  }

  kj::Maybe<uint64_t> tryGetLength() override {
    return length;
  }

  kj::Promise<uint64_t> pumpTo(
      kj::AsyncOutputStream& output, uint64_t amount = kj::maxValue) override {
    return inner.pumpTo(output, amount);
  }

 private:
  kj::AsyncInputStream& inner;
  uint64_t length;
};

// What a TestPort saw on `up`.
struct UpRecording {
  bool substreamRequested = false;
  // The body of each request read from `up`.
  kj::Vector<kj::String> requestBodies;
};

class TestPort final: public rpc::Container::Port::Server, private kj::TaskSet::ErrorHandler {
 public:
  TestPort(capnp::ByteStreamFactory& byteStreamFactory,
      ResponseMode mode,
      size_t& connectCount,
      kj::Maybe<kj::PromiseFulfiller<void>&> closeFulfiller,
      kj::Maybe<bool&> upEndedUncleanly = kj::none,
      bool deferConnect = false,
      kj::Maybe<UpRecording&> upRecording = kj::none)
      : byteStreamFactory(byteStreamFactory),
        mode(mode),
        connectCount(connectCount),
        closeFulfiller(closeFulfiller),
        upEndedUncleanly(upEndedUncleanly),
        deferConnect(deferConnect),
        upRecording(upRecording),
        tasks(*this) {}

  kj::Promise<void> connect(ConnectContext context) override {
    ++connectCount;
    if (mode == ResponseMode::CONNECT_FAILURE) {
      return JSG_KJ_EXCEPTION(FAILED, Error, "Testing error path");
    }
    if (mode == ResponseMode::PIPELINED_CONNECT_FAILURE) {
      heldDown = byteStreamFactory.capnpToKjExplicitEnd(context.getParams().getDown());
      capnp::PipelineBuilder<ConnectResults> pipeline;
      pipeline.setUp(capnp::ByteStream::Client(
          kj::heap<SubstreamFailingUp>(KJ_REQUIRE_NONNULL(upRecording).substreamRequested)));
      context.setPipeline(pipeline.build());
      // Fail once the caller has done all it does before connect() returns.
      return kj::yieldUntilQueueEmpty().then([]() -> kj::Promise<void> {
        return JSG_KJ_EXCEPTION(FAILED, Error, "Testing error path");
      });
    }
    if (mode == ResponseMode::DOWN_DROPPED_CONNECT_FAILURE) {
      // Drop `down` once the caller has done all it does before connect() returns, and fail once
      // that has reached the caller.
      return kj::yieldUntilQueueEmpty()
          .then([context]() mutable {
        context.releaseParams();
        return kj::yieldUntilQueueEmpty();
      }).then([]() -> kj::Promise<void> {
        return JSG_KJ_EXCEPTION(FAILED, Error, "Testing error path");
      });
    }
    if (mode == ResponseMode::UPSTREAM_FAILURE) {
      heldDown = byteStreamFactory.capnpToKjExplicitEnd(context.getParams().getDown());
      context.getResults().setUp(byteStreamFactory.kjToCapnp(kj::heap<FailingOutput>()));
      return kj::READY_NOW;
    }
    if (mode == ResponseMode::UPSTREAM_END_FAILURE) {
      heldDown = byteStreamFactory.capnpToKjExplicitEnd(context.getParams().getDown());
      context.getResults().setUp(byteStreamFactory.kjToCapnp(kj::heap<FailingEndOutput>()));
      return kj::READY_NOW;
    }
    auto upPipe = kj::newOneWayPipe();
    kj::Own<kj::AsyncOutputStream> up = kj::mv(upPipe.out);
    KJ_IF_SOME(flag, upEndedUncleanly) {
      // Wrap the receive end so that a clean end() vs. an unclean capability drop becomes
      // observable: the callback fires only if the up stream is destroyed without end().
      up = capnp::ExplicitEndOutputStream::wrap(kj::mv(up), [&flag]() { flag = true; });
    }
    capnp::ByteStream::Client upCap = byteStreamFactory.kjToCapnp(kj::mv(up));
    KJ_IF_SOME(recording, upRecording) {
      upCap = capnp::ByteStream::Client(
          kj::heap<RecordingStream>(kj::mv(upCap), recording.substreamRequested));
    }
    auto down = byteStreamFactory.capnpToKjExplicitEnd(context.getParams().getDown());
    if (deferConnect) {
      // `up` is delivered early via promise pipelining (context.setPipeline), so the caller can
      // use the tunnel before connect() returns. Returning the serve() promise directly (rather
      // than backgrounding it via tasks and resolving now) keeps the call outstanding for the
      // connection's lifetime, so code under test must hand back a usable stream without waiting
      // for this RPC to complete; otherwise it deadlocks.
      capnp::PipelineBuilder<ConnectResults> pipeline;
      pipeline.setUp(upCap);
      context.setPipeline(pipeline.build());
      context.getResults().setUp(kj::mv(upCap));
      return serve(kj::mv(upPipe.in), kj::mv(down));
    }
    context.getResults().setUp(kj::mv(upCap));
    tasks.add(serve(kj::mv(upPipe.in), kj::mv(down)));
    return kj::READY_NOW;
  }

 private:
  capnp::ByteStreamFactory& byteStreamFactory;
  ResponseMode mode;
  size_t& connectCount;
  kj::Maybe<kj::PromiseFulfiller<void>&> closeFulfiller;
  kj::Maybe<bool&> upEndedUncleanly;
  bool deferConnect;
  kj::Maybe<UpRecording&> upRecording;
  kj::TaskSet tasks;
  kj::Maybe<kj::Own<capnp::ExplicitEndOutputStream>> heldDown;

  void notifyClose() {
    KJ_IF_SOME(fulfiller, closeFulfiller) {
      fulfiller.fulfill();
    }
  }

  // Reads a request: its \r\n\r\n-delimited header block, then a body of Content-Length bytes,
  // which is empty without that header. Resolves to the body, or to none if the client cleanly
  // closed the connection first. A client close is a normal end-of-connection for a keep-alive
  // server, not an error, so it must not throw (see taskFailed).
  kj::Promise<kj::Maybe<kj::String>> readRequest(kj::AsyncInputStream& input) {
    kj::Vector<char> header;
    while (!header.asPtr().endsWith("\r\n\r\n"_kj)) {
      char c;
      if (co_await input.tryRead(&c, 1, 1) == 0) co_return kj::none;
      header.add(c);
    }

    auto headerText = kj::heapString(header.asPtr());
    constexpr auto CONTENT_LENGTH = "\r\nContent-Length: "_kj;
    size_t length = 0;
    KJ_IF_SOME(start, kj::StringPtr(headerText).find(CONTENT_LENGTH)) {
      auto value = headerText.slice(start + CONTENT_LENGTH.size());
      length = kj::str(value.first(KJ_ASSERT_NONNULL(value.findFirst('\r')))).parseAs<size_t>();
    }
    auto body = kj::heapString(length);
    if (length > 0) {
      co_await input.read(body.asBytes());
    }
    co_return kj::mv(body);
  }

  kj::Promise<void> serve(
      kj::Own<kj::AsyncInputStream> input, kj::Own<capnp::ExplicitEndOutputStream> down) {
    for (;;) {
      auto request = co_await readRequest(*input);
      KJ_IF_SOME(body, request) {
        KJ_IF_SOME(recording, upRecording) {
          recording.requestBodies.add(kj::mv(body));
        }
      } else {
        co_return;
      }
      switch (mode) {
        case ResponseMode::KEEP_ALIVE:
          co_await down->write("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nOK"_kjb);
          break;
        case ResponseMode::CLOSE_AFTER_RESPONSE:
          co_await down->write("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nOK"_kjb);
          co_await down->end();
          notifyClose();
          co_return;
        case ResponseMode::CLOSE_DELIMITED:
          co_await down->write("HTTP/1.1 200 OK\r\n\r\nOK"_kjb);
          co_await down->end();
          notifyClose();
          co_return;
        case ResponseMode::CONNECTION_CLOSE:
          co_await down->write(
              "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nOK"_kjb);
          co_await down->end();
          notifyClose();
          co_return;
        case ResponseMode::TRUNCATED_DISCONNECT:
          co_await down->write("HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nshort"_kjb);
          notifyClose();
          // Intentionally omit end() to simulate an unclean capability drop.
          co_return;
        case ResponseMode::CONNECT_FAILURE:
        case ResponseMode::UPSTREAM_FAILURE:
        case ResponseMode::UPSTREAM_END_FAILURE:
        case ResponseMode::PIPELINED_CONNECT_FAILURE:
        case ResponseMode::DOWN_DROPPED_CONNECT_FAILURE:
          KJ_UNREACHABLE;
        case ResponseMode::MALFORMED_KEEP_OPEN:
          co_await down->write("not an HTTP response\r\n\r\n"_kjb);
          co_await kj::Promise<void>(kj::NEVER_DONE);
      }
    }
  }

  void taskFailed(kj::Exception&& exception) override {
    // serve() exits cleanly when the client closes the connection (see readRequest), so a failure
    // reaching here is not part of normal teardown. Tolerate the benign DISCONNECTED/OVERLOADED
    // exceptions that a teardown race on the write half can still surface, but log anything else as
    // an ERROR -- which fails the test -- so unexpected mock or code-under-test breakage does not
    // pass silently. (This is the same benign/interesting split as util::isInterestingException,
    // inlined to keep the test free of that dependency.)
    if (exception.getType() == kj::Exception::Type::DISCONNECTED ||
        exception.getType() == kj::Exception::Type::OVERLOADED) {
      return;
    }
    KJ_LOG(ERROR, "unexpected container mock serve() failure", exception);
  }
};

class TestContainerServer final: public rpc::Container::Server {
 public:
  TestContainerServer(capnp::ByteStreamFactory& byteStreamFactory,
      ResponseMode mode,
      size_t& connectCount,
      kj::Maybe<kj::PromiseFulfiller<void>&> closeFulfiller = kj::none,
      kj::Maybe<bool&> upEndedUncleanly = kj::none,
      bool deferConnect = false,
      kj::Maybe<UpRecording&> upRecording = kj::none)
      : byteStreamFactory(byteStreamFactory),
        mode(mode),
        connectCount(connectCount),
        closeFulfiller(closeFulfiller),
        upEndedUncleanly(upEndedUncleanly),
        deferConnect(deferConnect),
        upRecording(upRecording) {}

  kj::Promise<void> start(StartContext context) override {
    return kj::READY_NOW;
  }

  kj::Promise<void> monitor(MonitorContext context) override {
    return kj::NEVER_DONE;
  }

  kj::Promise<void> getTcpPort(GetTcpPortContext context) override {
    context.getResults().setPort(kj::heap<TestPort>(byteStreamFactory, mode, connectCount,
        closeFulfiller, upEndedUncleanly, deferConnect, upRecording));
    return kj::READY_NOW;
  }

 private:
  capnp::ByteStreamFactory& byteStreamFactory;
  ResponseMode mode;
  size_t& connectCount;
  kj::Maybe<kj::PromiseFulfiller<void>&> closeFulfiller;
  kj::Maybe<bool&> upEndedUncleanly;
  bool deferConnect;
  kj::Maybe<UpRecording&> upRecording;
};

class TestResponse final: public kj::HttpService::Response {
 public:
  kj::Own<kj::AsyncOutputStream> send(uint statusCode,
      kj::StringPtr statusText,
      const kj::HttpHeaders& headers,
      kj::Maybe<uint64_t> expectedBodySize) override {
    this->statusCode = statusCode;
    return kj::heap<kj::NullStream>();
  }

  kj::Own<kj::WebSocket> acceptWebSocket(const kj::HttpHeaders& headers) override {
    KJ_UNREACHABLE;
  }

  uint statusCode = 0;
};

class TestConnectResponse final: public kj::HttpService::ConnectResponse {
 public:
  void accept(uint statusCode, kj::StringPtr statusText, const kj::HttpHeaders& headers) override {
    accepted = true;
  }

  kj::Own<kj::AsyncOutputStream> reject(uint statusCode,
      kj::StringPtr statusText,
      const kj::HttpHeaders& headers,
      kj::Maybe<uint64_t> expectedBodySize) override {
    KJ_UNREACHABLE;
  }

  bool accepted = false;
};

kj::Promise<void> makeTestRequest(WorkerInterface& client, const kj::HttpHeaderTable& headerTable) {
  kj::HttpHeaders headers(headerTable);
  kj::NullStream requestBody;
  TestResponse response;
  co_await client.request(
      kj::HttpMethod::GET, "http://container/"_kj, headers, requestBody, response);
  KJ_EXPECT(response.statusCode == 200);
}

kj::Promise<void> makeTwoTestRequests(WorkerInterface& first,
    WorkerInterface& second,
    const kj::HttpHeaderTable& headerTable,
    kj::Promise<void> beforeSecond) {
  co_await makeTestRequest(first, headerTable);
  co_await beforeSecond;
  co_await makeTestRequest(second, headerTable);
}

TestFixture makeFixture();

void runTunnelTest(ResponseMode mode,
    size_t expectedConnectCount,
    PortPooling pooling = PortPooling::POOLED,
    WaitForClose waitForClose = WaitForClose::NO) {
  auto fixture = makeFixture();
  capnp::ByteStreamFactory byteStreamFactory;
  size_t connectCount = 0;
  kj::Promise<void> beforeSecond = kj::READY_NOW;
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> closeFulfiller;
  if (waitForClose == WaitForClose::YES) {
    auto paf = kj::newPromiseAndFulfiller<void>();
    beforeSecond = kj::mv(paf.promise);
    closeFulfiller = kj::mv(paf.fulfiller);
  }

  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto container = env.js.alloc<Container>(
        rpc::Container::Client(kj::heap<TestContainerServer>(byteStreamFactory, mode, connectCount,
            closeFulfiller.map([](kj::Own<kj::PromiseFulfiller<void>>& fulfiller)
                                   -> kj::PromiseFulfiller<void>& { return *fulfiller; }))),
        true);
    setUpPortPooling(env.js, *container, pooling);
    auto firstFetcher = container->getTcpPort(env.js, 8080);
    auto secondFetcher = container->getTcpPort(env.js, 8080);
    auto first = firstFetcher.getServiceTarget().getClient(env.context, kj::none, "container"_kjc);
    auto second =
        secondFetcher.getServiceTarget().getClient(env.context, kj::none, "container"_kjc);
    auto& headerTable = env.context.getHeaderTable();
    return makeTwoTestRequests(*first, *second, headerTable, kj::mv(beforeSecond))
        .attach(kj::mv(first), kj::mv(second), kj::mv(firstFetcher), kj::mv(secondFetcher),
            kj::mv(container));
  });

  KJ_EXPECT(connectCount == expectedConnectCount);
}

TestFixture makeFixture() {
  return TestFixture(TestFixture::SetupParams{
    .useRealTimers = false,
    .requestObserverFactory = kj::Function<kj::Own<RequestObserver>()>(
        []() -> kj::Own<RequestObserver> { return kj::refcounted<TracingRequestObserver>(); }),
  });
}

KJ_TEST("Container::start monitors a container that exits immediately") {
  class ImmediateExitContainerServer final: public rpc::Container::Server {
   public:
    kj::Promise<void> start(StartContext context) override {
      started = true;
      return kj::READY_NOW;
    }

    kj::Promise<void> monitor(MonitorContext context) override {
      KJ_EXPECT(started);
      context.getResults().setExitCode(0);
      return kj::READY_NOW;
    }

    bool started = false;
  };

  auto fixture = makeFixture();
  fixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto weakContext = env.context.getWeakRef();
    auto container =
        kj::rc<Container>(rpc::Container::Client(kj::heap<ImmediateExitContainerServer>()), false);

    container->start(env.js, kj::none);
    KJ_EXPECT(container->getRunning());

    // Give the queued start and monitor RPCs bounded time to run.
    for (auto i = 0; i < 10; ++i) {
      co_await kj::evalLater([]() {});
    }

    auto& context = KJ_ASSERT_NONNULL(weakContext->tryGet());
    co_await context.run([container = kj::mv(container)](
                             Worker::Lock&) mutable { KJ_EXPECT(!container->getRunning()); });
  });
}

KJ_TEST("Container::images returns configured images without exposing mutable state") {
  auto fixture = makeFixture();
  fixture.runInIoContext([](const TestFixture::Environment& env) {
    auto images = kj::heapArrayBuilder<jsg::Dict<kj::String>::Field>(2);
    images.add(jsg::Dict<kj::String>::Field{
      .name = kj::str("api"),
      .value = kj::str("registry.example.com/api@sha256:111"),
    });
    images.add(jsg::Dict<kj::String>::Field{
      .name = kj::str("worker"),
      .value = kj::str("registry.example.com/worker@sha256:222"),
    });

    auto container =
        env.js.alloc<Container>(rpc::Container::Client(kj::heap<RestartContainerServer>()), false,
            jsg::Dict<kj::String>{.fields = images.finish()});

    auto first = container->getImages();
    KJ_EXPECT(first.fields.size() == 2);
    KJ_EXPECT(first.fields[0].name == "api");
    KJ_EXPECT(first.fields[0].value == "registry.example.com/api@sha256:111");
    KJ_EXPECT(first.fields[1].name == "worker");
    KJ_EXPECT(first.fields[1].value == "registry.example.com/worker@sha256:222");

    first.fields[0].value = kj::str("changed");
    auto second = container->getImages();
    KJ_EXPECT(second.fields[0].value == "registry.example.com/api@sha256:111");
  });
}

KJ_TEST("Container::images is empty when no images are configured") {
  auto fixture = makeFixture();
  fixture.runInIoContext([](const TestFixture::Environment& env) {
    auto container =
        env.js.alloc<Container>(rpc::Container::Client(kj::heap<RestartContainerServer>()), false);
    KJ_EXPECT(container->getImages().fields.size() == 0);
  });
}

KJ_TEST("Container::destroy updates running before restart and clears the old reason") {
  auto fixture = makeFixture();
  fixture.runInIoContext([](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container =
        env.js.alloc<Container>(rpc::Container::Client(kj::heap<RestartContainerServer>()), false);
    container->start(env.js, kj::none);

    auto lifecycle =
        container->destroy(env.js, jsg::Value(env.js.v8Isolate, env.js.error("first lifecycle")))
            .then(env.js, [container = container.addRef()](jsg::Lock& js) mutable {
      KJ_EXPECT(!container->getRunning());
      container->start(js, kj::none);
      KJ_EXPECT(container->getRunning());
      return container->monitor(js);
    });

    return env.context.awaitJs(env.js, kj::mv(lifecycle));
  });
}

jsg::V8Ref<v8::Promise> stashPromise(
    const TestFixture::Environment& env, jsg::Promise<void> promise) {
  promise.markAsHandled(env.js);
  return {env.isolate, promise.consumeHandle(env.js)};
}

kj::Rc<Container> makeBlockedStartContainer(
    StartCancelObservations& observations, BlockedStartContainerServer::Options options) {
  return kj::rc<Container>(
      rpc::Container::Client(kj::heap<BlockedStartContainerServer>(observations, kj::mv(options))),
      false);
}

void verifyDestroyCancelsStartOverTwoParty(
    TestFixture& fixture, IoContext::IncomingRequest& request) {
  StartCancelObservations observations;
  auto startGate = kj::newPromiseAndFulfiller<void>();
  auto pipe = kj::newTwoWayPipe();
  capnp::TwoPartyServer server(kj::heap<BlockedStartContainerServer>(observations,
      BlockedStartContainerServer::Options{.firstStartGate = kj::mv(startGate.promise)}));
  auto serverTask = server.accept(*pipe.ends[0]).eagerlyEvaluate(nullptr);
  capnp::TwoPartyClient client(*pipe.ends[1]);
  kj::Maybe<kj::Rc<Container>> container;
  kj::Maybe<jsg::V8Ref<v8::Promise>> monitorPromise;
  kj::Maybe<jsg::V8Ref<v8::Promise>> destroyPromise;

  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    container = kj::rc<Container>(client.bootstrap().castAs<rpc::Container>(), false);
    KJ_ASSERT_NONNULL(container)->start(env.js, kj::none);
    monitorPromise = stashPromise(env, KJ_ASSERT_NONNULL(container)->monitor(env.js));
  });
  fixture.pollEventLoop();

  KJ_EXPECT(observations.startCount == 1);
  KJ_EXPECT(observations.startInFlight);
  KJ_EXPECT(observations.startCanceledCount == 0);

  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    KJ_EXPECT(KJ_ASSERT_NONNULL(container)->getRunning());
    KJ_EXPECT(
        KJ_ASSERT_NONNULL(monitorPromise).getHandle(env.js)->State() == v8::Promise::kPending);
    destroyPromise = stashPromise(env, KJ_ASSERT_NONNULL(container)->destroy(env.js, kj::none));
  });
  fixture.pollEventLoop();

  KJ_EXPECT(observations.startAlreadyCanceledOnDestroyEntry);
  KJ_EXPECT(observations.startCanceledCount == 1);
  KJ_EXPECT(!observations.startInFlight);
  KJ_EXPECT(observations.startCompletedCount == 0);
  KJ_EXPECT(observations.destroyCount == 1);

  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    KJ_EXPECT(
        KJ_ASSERT_NONNULL(destroyPromise).getHandle(env.js)->State() == v8::Promise::kFulfilled);
    KJ_EXPECT(
        KJ_ASSERT_NONNULL(monitorPromise).getHandle(env.js)->State() == v8::Promise::kFulfilled);
    KJ_EXPECT(!KJ_ASSERT_NONNULL(container)->getRunning());
    destroyPromise = kj::none;
    monitorPromise = kj::none;
    container = kj::none;
  });
  if (observations.startInFlight) {
    startGate.fulfiller->fulfill();
  }
  fixture.pollEventLoop();
}

void verifyDestroyErrorPropagatesWhenCancelingStart(
    TestFixture& fixture, IoContext::IncomingRequest& request) {
  StartCancelObservations observations;
  auto startGate = kj::newPromiseAndFulfiller<void>();
  kj::Maybe<kj::Rc<Container>> container;
  kj::Maybe<jsg::Value> destroyError;
  kj::Maybe<jsg::V8Ref<v8::Promise>> monitorPromise;
  kj::Maybe<jsg::V8Ref<v8::Promise>> destroyPromise;

  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    container =
        makeBlockedStartContainer(observations, {.firstStartGate = kj::mv(startGate.promise)});
    KJ_ASSERT_NONNULL(container)->start(env.js, kj::none);
    monitorPromise = stashPromise(env, KJ_ASSERT_NONNULL(container)->monitor(env.js));
  });
  fixture.pollEventLoop();
  KJ_EXPECT(observations.startInFlight);

  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    auto err = env.js.error("aborted start");
    destroyError.emplace(env.js.v8Isolate, err);
    destroyPromise = stashPromise(
        env, KJ_ASSERT_NONNULL(container)->destroy(env.js, jsg::Value(env.js.v8Isolate, err)));
  });
  fixture.pollEventLoop();

  KJ_EXPECT(observations.startCanceledCount == 1);
  KJ_EXPECT(!observations.startInFlight);
  KJ_EXPECT(observations.destroyCount == 1);

  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    KJ_EXPECT(
        KJ_ASSERT_NONNULL(destroyPromise).getHandle(env.js)->State() == v8::Promise::kFulfilled);
    auto monitor = KJ_ASSERT_NONNULL(monitorPromise).getHandle(env.js);
    KJ_ASSERT(monitor->State() == v8::Promise::kRejected);
    KJ_EXPECT(monitor->Result()->StrictEquals(KJ_ASSERT_NONNULL(destroyError).getHandle(env.js)));
    KJ_EXPECT(!KJ_ASSERT_NONNULL(container)->getRunning());
    destroyPromise = kj::none;
    monitorPromise = kj::none;
    destroyError = kj::none;
    container = kj::none;
  });
  if (observations.startInFlight) {
    startGate.fulfiller->fulfill();
  }
  fixture.pollEventLoop();
}

void verifyConcurrentDestroyAndRestartAfterCancel(
    TestFixture& fixture, IoContext::IncomingRequest& request) {
  StartCancelObservations observations;
  auto startGate = kj::newPromiseAndFulfiller<void>();
  kj::Maybe<kj::Rc<Container>> container;
  kj::Maybe<jsg::Value> firstError;
  kj::Maybe<jsg::V8Ref<v8::Promise>> firstMonitor;
  kj::Maybe<jsg::V8Ref<v8::Promise>> firstDestroy;
  kj::Maybe<jsg::V8Ref<v8::Promise>> secondDestroy;
  kj::Maybe<jsg::V8Ref<v8::Promise>> secondMonitor;

  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    container = makeBlockedStartContainer(observations,
        {.firstStartGate = kj::mv(startGate.promise), .resolveMonitorAfterRestart = true});
    KJ_ASSERT_NONNULL(container)->start(env.js, kj::none);
    firstMonitor = stashPromise(env, KJ_ASSERT_NONNULL(container)->monitor(env.js));
  });
  fixture.pollEventLoop();
  KJ_EXPECT(observations.startInFlight);

  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    auto err1 = env.js.error("first destroy");
    firstError.emplace(env.js.v8Isolate, err1);
    firstDestroy = stashPromise(
        env, KJ_ASSERT_NONNULL(container)->destroy(env.js, jsg::Value(env.js.v8Isolate, err1)));
    secondDestroy = stashPromise(env,
        KJ_ASSERT_NONNULL(container)->destroy(
            env.js, jsg::Value(env.js.v8Isolate, env.js.error("second destroy"))));
  });
  fixture.pollEventLoop();

  KJ_EXPECT(observations.startCanceledCount == 1);
  KJ_EXPECT(!observations.startInFlight);
  KJ_EXPECT(observations.destroyCount == 2);

  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    KJ_EXPECT(
        KJ_ASSERT_NONNULL(firstDestroy).getHandle(env.js)->State() == v8::Promise::kFulfilled);
    KJ_EXPECT(
        KJ_ASSERT_NONNULL(secondDestroy).getHandle(env.js)->State() == v8::Promise::kFulfilled);
    auto monitor1 = KJ_ASSERT_NONNULL(firstMonitor).getHandle(env.js);
    KJ_ASSERT(monitor1->State() == v8::Promise::kRejected);
    KJ_EXPECT(monitor1->Result()->StrictEquals(KJ_ASSERT_NONNULL(firstError).getHandle(env.js)));
    KJ_EXPECT(!KJ_ASSERT_NONNULL(container)->getRunning());

    KJ_ASSERT_NONNULL(container)->start(env.js, kj::none);
    KJ_EXPECT(KJ_ASSERT_NONNULL(container)->getRunning());
    secondMonitor = stashPromise(env, KJ_ASSERT_NONNULL(container)->monitor(env.js));
  });
  fixture.pollEventLoop();

  KJ_EXPECT(observations.startCount == 2);
  KJ_EXPECT(observations.startCompletedCount == 1);
  KJ_EXPECT(observations.startCanceledCount == 1);

  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    KJ_EXPECT(
        KJ_ASSERT_NONNULL(secondMonitor).getHandle(env.js)->State() == v8::Promise::kFulfilled);
    KJ_EXPECT(!KJ_ASSERT_NONNULL(container)->getRunning());
    firstDestroy = kj::none;
    secondDestroy = kj::none;
    firstMonitor = kj::none;
    secondMonitor = kj::none;
    firstError = kj::none;
    container = kj::none;
  });
  if (observations.startInFlight) {
    startGate.fulfiller->fulfill();
  }
  fixture.pollEventLoop();
}

void verifyDestroyAfterStartFinishes(TestFixture& fixture, IoContext::IncomingRequest& request) {
  StartCancelObservations observations;
  auto startGate = kj::newPromiseAndFulfiller<void>();
  kj::Maybe<kj::Rc<Container>> container;
  kj::Maybe<jsg::V8Ref<v8::Promise>> monitorPromise;
  kj::Maybe<jsg::V8Ref<v8::Promise>> destroyPromise;

  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    container =
        makeBlockedStartContainer(observations, {.firstStartGate = kj::mv(startGate.promise)});
    KJ_ASSERT_NONNULL(container)->start(env.js, kj::none);
    monitorPromise = stashPromise(env, KJ_ASSERT_NONNULL(container)->monitor(env.js));
  });
  fixture.pollEventLoop();
  KJ_EXPECT(observations.startInFlight);

  startGate.fulfiller->fulfill();
  fixture.pollEventLoop();
  KJ_EXPECT(!observations.startInFlight);
  KJ_EXPECT(observations.startCompletedCount == 1);
  KJ_EXPECT(observations.startCanceledCount == 0);

  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    KJ_EXPECT(KJ_ASSERT_NONNULL(container)->getRunning());
    destroyPromise = stashPromise(env, KJ_ASSERT_NONNULL(container)->destroy(env.js, kj::none));
  });
  fixture.pollEventLoop();

  KJ_EXPECT(observations.startCanceledCount == 0);
  KJ_EXPECT(observations.destroyCount == 1);

  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    KJ_EXPECT(
        KJ_ASSERT_NONNULL(destroyPromise).getHandle(env.js)->State() == v8::Promise::kFulfilled);
    KJ_EXPECT(
        KJ_ASSERT_NONNULL(monitorPromise).getHandle(env.js)->State() == v8::Promise::kFulfilled);
    KJ_EXPECT(!KJ_ASSERT_NONNULL(container)->getRunning());
    destroyPromise = kj::none;
    monitorPromise = kj::none;
    container = kj::none;
  });
  fixture.pollEventLoop();
}

void verifyDroppingContainerKeepsStartAlive(
    TestFixture& fixture, IoContext::IncomingRequest& request) {
  StartCancelObservations observations;
  auto startGate = kj::newPromiseAndFulfiller<void>();
  kj::Maybe<kj::Rc<Container>> container;

  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    container =
        makeBlockedStartContainer(observations, {.firstStartGate = kj::mv(startGate.promise)});
    KJ_ASSERT_NONNULL(container)->start(env.js, kj::none);
  });
  fixture.pollEventLoop();
  KJ_EXPECT(observations.startInFlight);

  fixture.enterContext(request, [&](const TestFixture::Environment&) { container = kj::none; });
  fixture.pollEventLoop();
  KJ_EXPECT(observations.startInFlight);
  KJ_EXPECT(observations.startCanceledCount == 0);

  startGate.fulfiller->fulfill();
  fixture.pollEventLoop();
  KJ_EXPECT(observations.startCompletedCount == 1);
  KJ_EXPECT(observations.startCanceledCount == 0);
}

void verifyUncanceledStartFailurePropagates(
    TestFixture& fixture, IoContext::IncomingRequest& request) {
  StartCancelObservations observations;
  auto startGate = kj::newPromiseAndFulfiller<void>();
  kj::Maybe<kj::Rc<Container>> container;

  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    container =
        makeBlockedStartContainer(observations, {.firstStartGate = kj::mv(startGate.promise)});
    KJ_ASSERT_NONNULL(container)->start(env.js, kj::none);
  });
  fixture.pollEventLoop();
  KJ_EXPECT(observations.startInFlight);

  {
    KJ_EXPECT_LOG(ERROR, "start boom");
    startGate.fulfiller->reject(KJ_EXCEPTION(FAILED, "start boom"));
    fixture.pollEventLoop();
  }

  KJ_EXPECT(!observations.startInFlight);
  KJ_EXPECT(observations.startCanceledCount == 0);
  KJ_EXPECT(observations.startCompletedCount == 0);

  fixture.enterContext(request, [&](const TestFixture::Environment&) { container = kj::none; });
  fixture.pollEventLoop();
}

void verifyEarlyMonitorExitThenDestroy(TestFixture& fixture, IoContext::IncomingRequest& request) {
  StartCancelObservations observations;
  auto startGate = kj::newPromiseAndFulfiller<void>();
  auto monitorGate = kj::newPromiseAndFulfiller<void>();
  kj::Maybe<kj::Rc<Container>> container;
  kj::Maybe<jsg::V8Ref<v8::Promise>> destroyPromise;

  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    container = makeBlockedStartContainer(observations,
        {.firstStartGate = kj::mv(startGate.promise),
          .firstMonitorGate = kj::mv(monitorGate.promise)});
    KJ_ASSERT_NONNULL(container)->start(env.js, kj::none);
  });
  fixture.pollEventLoop();
  KJ_EXPECT(observations.startInFlight);

  monitorGate.fulfiller->fulfill();
  fixture.pollEventLoop();

  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    KJ_EXPECT(!KJ_ASSERT_NONNULL(container)->getRunning());
    destroyPromise = stashPromise(env, KJ_ASSERT_NONNULL(container)->destroy(env.js, kj::none));
  });
  fixture.pollEventLoop();

  KJ_EXPECT(observations.startCanceledCount == 1);
  KJ_EXPECT(!observations.startInFlight);
  KJ_EXPECT(observations.destroyCount == 0);

  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    KJ_EXPECT(
        KJ_ASSERT_NONNULL(destroyPromise).getHandle(env.js)->State() == v8::Promise::kFulfilled);
    destroyPromise = kj::none;
    container = kj::none;
  });
  if (observations.startInFlight) {
    startGate.fulfiller->fulfill();
  }
  fixture.pollEventLoop();
}

void verifyEarlyMonitorExitThenRestart(TestFixture& fixture, IoContext::IncomingRequest& request) {
  StartCancelObservations observations;
  auto startGate = kj::newPromiseAndFulfiller<void>();
  auto monitorGate = kj::newPromiseAndFulfiller<void>();
  kj::Maybe<kj::Rc<Container>> container;
  kj::Maybe<jsg::V8Ref<v8::Promise>> secondMonitor;

  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    container = makeBlockedStartContainer(observations,
        {.firstStartGate = kj::mv(startGate.promise),
          .firstMonitorGate = kj::mv(monitorGate.promise),
          .resolveMonitorAfterRestart = true});
    KJ_ASSERT_NONNULL(container)->start(env.js, kj::none);
  });
  fixture.pollEventLoop();
  KJ_EXPECT(observations.startInFlight);

  monitorGate.fulfiller->fulfill();
  fixture.pollEventLoop();

  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    KJ_EXPECT(!KJ_ASSERT_NONNULL(container)->getRunning());
    KJ_ASSERT_NONNULL(container)->start(env.js, kj::none);
    KJ_EXPECT(KJ_ASSERT_NONNULL(container)->getRunning());
    secondMonitor = stashPromise(env, KJ_ASSERT_NONNULL(container)->monitor(env.js));
  });
  fixture.pollEventLoop();

  KJ_EXPECT(observations.startCanceledCount == 1);
  KJ_EXPECT(observations.startCount == 2);
  KJ_EXPECT(observations.startCompletedCount == 1);
  KJ_EXPECT(!observations.startInFlight);

  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    KJ_EXPECT(
        KJ_ASSERT_NONNULL(secondMonitor).getHandle(env.js)->State() == v8::Promise::kFulfilled);
    KJ_EXPECT(!KJ_ASSERT_NONNULL(container)->getRunning());
    secondMonitor = kj::none;
    container = kj::none;
  });
  if (observations.startInFlight) {
    startGate.fulfiller->fulfill();
  }
  fixture.pollEventLoop();
}

KJ_TEST("Container::destroy cancels an in-flight start RPC before Destroy arrives") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("container-destroy-cancels-start"))});
  auto request = fixture.newIncomingRequest();
  verifyDestroyCancelsStartOverTwoParty(fixture, *request);
  verifyDestroyErrorPropagatesWhenCancelingStart(fixture, *request);
  verifyConcurrentDestroyAndRestartAfterCancel(fixture, *request);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("Container start cancellation edge cases") {
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("container-start-cancel-edges"))});
  auto request = fixture.newIncomingRequest();
  verifyDestroyAfterStartFinishes(fixture, *request);
  verifyDroppingContainerKeepsStartAlive(fixture, *request);
  verifyUncanceledStartFailurePropagates(fixture, *request);
  verifyEarlyMonitorExitThenDestroy(fixture, *request);
  verifyEarlyMonitorExitThenRestart(fixture, *request);
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("Container::start forwards a named instance type") {
  auto fixture = makeFixture();
  auto paf = kj::newPromiseAndFulfiller<CapturedInstance>();
  auto promise = kj::mv(paf.promise);

  fixture.runInIoContext([promise = kj::mv(promise), fulfiller = kj::mv(paf.fulfiller)](
                             const TestFixture::Environment& env) mutable {
    auto container = kj::rc<Container>(
        rpc::Container::Client(kj::heap<MockContainerServer>(kj::mv(fulfiller))), false);
    container->start(env.js,
        Container::StartupOptions{
          .instance = kj::str("standard-1"),
        });
    return kj::mv(promise)
        .then([](CapturedInstance captured) {
      KJ_EXPECT(!captured.isCustom);
      KJ_EXPECT(captured.named == "standard-1");
    }).attach(kj::mv(container));
  });
}

KJ_TEST("Container::start forwards custom instance resources") {
  auto fixture = makeFixture();
  auto paf = kj::newPromiseAndFulfiller<CapturedInstance>();
  auto promise = kj::mv(paf.promise);

  fixture.runInIoContext([promise = kj::mv(promise), fulfiller = kj::mv(paf.fulfiller)](
                             const TestFixture::Environment& env) mutable {
    auto container = kj::rc<Container>(
        rpc::Container::Client(kj::heap<MockContainerServer>(kj::mv(fulfiller))), false);
    container->start(env.js,
        Container::StartupOptions{
          .instance =
              Container::StartResources{
                .vcpu = 0.5,
                .memoryMib = 4096,
                .diskMb = 20000,
              },
        });
    return kj::mv(promise)
        .then([](CapturedInstance captured) {
      KJ_EXPECT(captured.isCustom);
      KJ_EXPECT(captured.vcpu == 0.5);
      KJ_EXPECT(captured.memoryMib == 4096);
      KJ_EXPECT(captured.diskMb == 20000);
    }).attach(kj::mv(container));
  });
}

KJ_TEST("Container::start forwards an image") {
  auto fixture = makeFixture();
  auto paf = kj::newPromiseAndFulfiller<CapturedInstance>();
  auto promise = kj::mv(paf.promise);

  fixture.runInIoContext([promise = kj::mv(promise), fulfiller = kj::mv(paf.fulfiller)](
                             const TestFixture::Environment& env) mutable {
    auto container = kj::rc<Container>(
        rpc::Container::Client(kj::heap<MockContainerServer>(kj::mv(fulfiller))), false);
    container->start(env.js,
        Container::StartupOptions{
          .image = kj::str("registry.example.com/image:tag"),
        });
    return kj::mv(promise)
        .then([](CapturedInstance captured) {
      KJ_EXPECT(captured.image == "registry.example.com/image:tag");
    }).attach(kj::mv(container));
  });
}

KJ_TEST("Container::start forwards a container snapshot") {
  auto fixture = makeFixture();
  auto paf = kj::newPromiseAndFulfiller<CapturedInstance>();
  auto promise = kj::mv(paf.promise);

  fixture.runInIoContext([promise = kj::mv(promise), fulfiller = kj::mv(paf.fulfiller)](
                             const TestFixture::Environment& env) mutable {
    auto container = kj::rc<Container>(
        rpc::Container::Client(kj::heap<MockContainerServer>(kj::mv(fulfiller))), false);
    container->start(env.js,
        Container::StartupOptions{
          .containerSnapshot = Container::SnapshotRestoreParams{.id = kj::str("snapshot-id")},
        });
    return kj::mv(promise)
        .then([](CapturedInstance captured) {
      KJ_EXPECT(captured.containerSnapshotId == "snapshot-id");
    }).attach(kj::mv(container));
  });
}

KJ_TEST("Container::snapshotDirectory propagates the current span context") {
  bool directoryCalled = false;
  bool containerCalled = false;
  auto fixture = makeFixture();

  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto container = kj::rc<Container>(
        rpc::Container::Client(kj::heap<MockContainerServer>(directoryCalled, containerCalled)),
        true);
    auto promise = container->snapshotDirectory(env.js,
        Container::DirectorySnapshotOptions{
          .dir = kj::str("/data"),
          .name = kj::str("directory-snapshot"),
        });
    return env.context.awaitJs(env.js, kj::mv(promise)).attach(kj::mv(container));
  });

  KJ_EXPECT(directoryCalled);
  KJ_EXPECT(!containerCalled);
}

KJ_TEST("Container::snapshotContainer propagates the current span context") {
  bool directoryCalled = false;
  bool containerCalled = false;
  auto fixture = makeFixture();

  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto container = kj::rc<Container>(
        rpc::Container::Client(kj::heap<MockContainerServer>(directoryCalled, containerCalled)),
        true);
    auto promise = container->snapshotContainer(env.js,
        Container::SnapshotOptions{
          .name = kj::str("container-snapshot"),
        });
    return env.context.awaitJs(env.js, kj::mv(promise)).attach(kj::mv(container));
  });

  KJ_EXPECT(!directoryCalled);
  KJ_EXPECT(containerCalled);
}

KJ_TEST("Container::start restores a directory snapshot using the snapshot's own dir") {
  kj::Vector<CapturedDirectorySnapshot> captured;
  auto fixture = makeFixture();

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container = kj::rc<Container>(
        rpc::Container::Client(kj::heap<DirectorySnapshotStartServer>(captured)), false);

    auto snapshots = kj::heapArrayBuilder<Container::DirectorySnapshotRestoreParams>(1);
    snapshots.add(Container::DirectorySnapshotRestoreParams{
      .snapshot = makeDirectorySnapshot("snap-id"_kj, "/data"_kj),
      .mountPoint = kj::none,
    });
    container->start(env.js,
        Container::StartupOptions{
          .directorySnapshots = snapshots.finish(),
        });

    // Give the queued start RPC bounded time to run.
    for (auto i = 0; i < 10; ++i) {
      co_await kj::yield();
    }
  });

  KJ_ASSERT(captured.size() == 1);
  KJ_EXPECT(captured[0].hasSnapshotId);
  KJ_EXPECT(captured[0].snapshotId == "snap-id");
  KJ_EXPECT(captured[0].restorePath == "/data");
}

KJ_TEST("Container::start lets mountPoint override the snapshot's dir as the restore path") {
  kj::Vector<CapturedDirectorySnapshot> captured;
  auto fixture = makeFixture();

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container = kj::rc<Container>(
        rpc::Container::Client(kj::heap<DirectorySnapshotStartServer>(captured)), false);

    auto snapshots = kj::heapArrayBuilder<Container::DirectorySnapshotRestoreParams>(1);
    snapshots.add(Container::DirectorySnapshotRestoreParams{
      .snapshot = makeDirectorySnapshot("snap-id"_kj, "/data"_kj),
      .mountPoint = kj::str("/mnt/elsewhere"),
    });
    container->start(env.js,
        Container::StartupOptions{
          .directorySnapshots = snapshots.finish(),
        });

    for (auto i = 0; i < 10; ++i) {
      co_await kj::evalLater([]() {});
    }
  });

  KJ_ASSERT(captured.size() == 1);
  KJ_EXPECT(captured[0].hasSnapshotId);
  KJ_EXPECT(captured[0].snapshotId == "snap-id");
  KJ_EXPECT(captured[0].restorePath == "/mnt/elsewhere");
}

KJ_TEST("Container::start restores to mountPoint when no snapshot is given") {
  kj::Vector<CapturedDirectorySnapshot> captured;
  auto fixture = makeFixture();

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container = kj::rc<Container>(
        rpc::Container::Client(kj::heap<DirectorySnapshotStartServer>(captured)), false);

    auto snapshots = kj::heapArrayBuilder<Container::DirectorySnapshotRestoreParams>(1);
    snapshots.add(Container::DirectorySnapshotRestoreParams{
      .snapshot = kj::none,
      .mountPoint = kj::str("/mnt/data"),
    });
    container->start(env.js,
        Container::StartupOptions{
          .directorySnapshots = snapshots.finish(),
        });

    for (auto i = 0; i < 10; ++i) {
      co_await kj::evalLater([]() {});
    }
  });

  KJ_ASSERT(captured.size() == 1);
  KJ_EXPECT(!captured[0].hasSnapshotId);
  KJ_EXPECT(captured[0].snapshotId == "");
  KJ_EXPECT(captured[0].restorePath == "/mnt/data");
}

KJ_TEST("Container::start requires mountPoint when no snapshot is given") {
  kj::Vector<CapturedDirectorySnapshot> captured;
  auto fixture = makeFixture();

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container = kj::rc<Container>(
        rpc::Container::Client(kj::heap<DirectorySnapshotStartServer>(captured)), false);

    auto snapshots = kj::heapArrayBuilder<Container::DirectorySnapshotRestoreParams>(1);
    snapshots.add(Container::DirectorySnapshotRestoreParams{
      .snapshot = kj::none,
      .mountPoint = kj::none,
    });

    bool threw = false;
    JSG_TRY(env.js) {
      container->start(env.js,
          Container::StartupOptions{
            .directorySnapshots = snapshots.finish(),
          });
    }
    JSG_CATCH(exception KJ_UNUSED) {
      threw = true;
    }
    KJ_EXPECT(threw, "start() should throw when neither snapshot nor mountPoint is given");

    return kj::READY_NOW;
  });

  KJ_EXPECT(captured.size() == 0);
}

KJ_TEST("Container::exec forwards pty options and resize() sends a resize RPC") {
  ExecObservations observations;
  auto fixture = makeFixture();

  auto paf = kj::newPromiseAndFulfiller<void>();

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container = kj::rc<Container>(
        rpc::Container::Client(kj::heap<MockExecContainerServer>(
            env.context.getByteStreamFactory(), observations, kj::mv(paf.fulfiller))),
        true);

    ExecOptions options;
    options.pty = kj::OneOf<bool, ExecPtyOptions>(
        ExecPtyOptions{.cols = static_cast<uint16_t>(120), .rows = static_cast<uint16_t>(40)});

    auto jsPromise = container->exec(env.js, kj::arr(kj::str("/bin/sh")), kj::mv(options))
                         .then(env.js, [](jsg::Lock& js, jsg::Ref<ExecProcess> process) {
      KJ_EXPECT(process->getIsPty());
      process->resize(js, 100, 50);
    });

    return env.context.awaitJs(env.js, kj::mv(jsPromise))
        .then([promise = kj::mv(paf.promise)]() mutable {
      return kj::mv(promise);
    }).attach(kj::mv(container));
  });

  KJ_EXPECT(observations.execCalled);
  KJ_EXPECT(observations.hadPty);
  KJ_EXPECT(observations.initialCols == 120);
  KJ_EXPECT(observations.initialRows == 40);
  KJ_EXPECT(observations.resizeCols == 100);
  KJ_EXPECT(observations.resizeRows == 50);
}

KJ_TEST("Container::exec output() applies the buffering limit to stderr while stdout is open") {
  ExecObservations observations;
  TestFixture fixture({.bufferingLimit = 8});

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container = kj::rc<Container>(
        rpc::Container::Client(kj::heap<MockExecContainerServer>(env.context.getByteStreamFactory(),
            observations, kj::none, kj::none, "more than eight bytes"_kj)),
        true);

    auto jsPromise = container->exec(env.js, kj::arr(kj::str("/bin/sh")), ExecOptions())
                         .then(env.js, [](jsg::Lock& js, jsg::Ref<ExecProcess> process) {
      return process->output(js)
          .then(js, [](jsg::Lock&, jsg::Ref<ExecOutput>) {
        KJ_FAIL_EXPECT("output() should reject stderr over the limit");
      }, [](jsg::Lock& js, jsg::Value error) {
        auto message = kj::str(jsg::JsValue(error.getHandle(js)));
        KJ_EXPECT(message.contains("Memory limit exceeded before EOF."), message);
      }).whenResolved(js);
    });

    return env.context.awaitJs(env.js, kj::mv(jsPromise)).attach(kj::mv(container));
  });

  KJ_EXPECT(observations.execCalled);
}

KJ_TEST("Container::exec output() applies the buffering limit to stdout while stderr is open") {
  ExecObservations observations;
  TestFixture fixture({.bufferingLimit = 8});

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container = kj::rc<Container>(
        rpc::Container::Client(kj::heap<MockExecContainerServer>(env.context.getByteStreamFactory(),
            observations, kj::none, kj::none, nullptr, false, "more than eight bytes"_kj)),
        true);

    auto jsPromise = container->exec(env.js, kj::arr(kj::str("/bin/sh")), ExecOptions())
                         .then(env.js, [](jsg::Lock& js, jsg::Ref<ExecProcess> process) {
      return process->output(js)
          .then(js, [](jsg::Lock&, jsg::Ref<ExecOutput>) {
        KJ_FAIL_EXPECT("output() should reject stdout over the limit");
      }, [](jsg::Lock& js, jsg::Value error) {
        auto message = kj::str(jsg::JsValue(error.getHandle(js)));
        KJ_EXPECT(message.contains("Memory limit exceeded before EOF."), message);
      }).whenResolved(js);
    });

    return env.context.awaitJs(env.js, kj::mv(jsPromise)).attach(kj::mv(container));
  });

  KJ_EXPECT(observations.execCalled);
}

KJ_TEST("Container::exec output() leaves no unhandled rejection when wait() also fails") {
  ExecObservations observations;
  TestFixture fixture({
    .mainModuleSource = R"JS(
      globalThis.unhandledRejectionCount = 0;
      addEventListener("unhandledrejection", () => ++globalThis.unhandledRejectionCount);
      export default {};
    )JS"_kj,
    .bufferingLimit = 8,
  });

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container = kj::rc<Container>(
        rpc::Container::Client(kj::heap<MockExecContainerServer>(env.context.getByteStreamFactory(),
            observations, kj::none, kj::none, "more than eight bytes"_kj, true)),
        true);

    auto jsPromise = container->exec(env.js, kj::arr(kj::str("/bin/sh")), ExecOptions())
                         .then(env.js, [](jsg::Lock& js, jsg::Ref<ExecProcess> process) {
      return process->output(js)
          .then(js, [](jsg::Lock&, jsg::Ref<ExecOutput>) {
        KJ_FAIL_EXPECT("output() should reject stderr over the limit");
      }, [](jsg::Lock& js, jsg::Value error) {
        auto message = kj::str(jsg::JsValue(error.getHandle(js)));
        KJ_EXPECT(message.contains("Memory limit exceeded before EOF."), message);
      }).whenResolved(js);
    });

    return env.context.awaitJs(env.js, kj::mv(jsPromise)).attach(kj::mv(container));
  });

  fixture.pollEventLoop();
  fixture.runInIoContext([](const TestFixture::Environment& env) {
    auto count = env.js.global().get(env.js, "unhandledRejectionCount"_kj);
    KJ_EXPECT(count.strictEquals(env.js.num(0)), count.toString(env.js));
  });
}

KJ_TEST("Container::exec output() returns stderr under the buffering limit") {
  ExecObservations observations;
  TestFixture fixture({.bufferingLimit = 8});

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container = kj::rc<Container>(
        rpc::Container::Client(kj::heap<MockExecContainerServer>(
            env.context.getByteStreamFactory(), observations, kj::none, kj::none, "short"_kj)),
        true);

    ExecOptions options;
    options.$stdout = kj::str("ignore");

    auto jsPromise = container->exec(env.js, kj::arr(kj::str("/bin/sh")), kj::mv(options))
                         .then(env.js, [](jsg::Lock& js, jsg::Ref<ExecProcess> process) {
      return process->output(js)
          .then(js, [](jsg::Lock& js, jsg::Ref<ExecOutput> output) {
        KJ_EXPECT(output->getStderr(js).size() == 5);
      }).whenResolved(js);
    });

    return env.context.awaitJs(env.js, kj::mv(jsPromise)).attach(kj::mv(container));
  });
}

KJ_TEST("Container::exec without pty leaves the process non-pty and rejects resize()") {
  ExecObservations observations;
  auto fixture = makeFixture();

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container =
        kj::rc<Container>(rpc::Container::Client(kj::heap<MockExecContainerServer>(
                              env.context.getByteStreamFactory(), observations, kj::none)),
            true);

    auto jsPromise = container->exec(env.js, kj::arr(kj::str("/bin/sh")), kj::none)
                         .then(env.js, [](jsg::Lock& js, jsg::Ref<ExecProcess> process) {
      KJ_EXPECT(!process->getIsPty());

      bool threw = false;
      JSG_TRY(js) {
        process->resize(js, 80, 24);
      }
      JSG_CATCH(exception KJ_UNUSED) {
        threw = true;
      }
      KJ_EXPECT(threw, "resize() should throw when the process is not a PTY");
    });

    return env.context.awaitJs(env.js, kj::mv(jsPromise)).attach(kj::mv(container));
  });

  KJ_EXPECT(observations.execCalled);
  KJ_EXPECT(!observations.hadPty);
}

KJ_TEST("Container::exec with pty: true boolean shorthand enables PTY with default dimensions") {
  ExecObservations observations;
  auto fixture = makeFixture();

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container =
        kj::rc<Container>(rpc::Container::Client(kj::heap<MockExecContainerServer>(
                              env.context.getByteStreamFactory(), observations, kj::none)),
            true);

    ExecOptions options;
    options.pty = kj::OneOf<bool, ExecPtyOptions>(true);

    auto jsPromise = container->exec(env.js, kj::arr(kj::str("/bin/sh")), kj::mv(options))
                         .then(env.js, [](jsg::Lock& js, jsg::Ref<ExecProcess> process) {
      KJ_EXPECT(process->getIsPty());
    });

    return env.context.awaitJs(env.js, kj::mv(jsPromise)).attach(kj::mv(container));
  });

  KJ_EXPECT(observations.execCalled);
  KJ_EXPECT(observations.hadPty);
  // Boolean shorthand sends no dimensions; the server uses its defaults.
  KJ_EXPECT(observations.initialCols == 0);
  KJ_EXPECT(observations.initialRows == 0);
}

KJ_TEST("Container::exec with pty: {} empty object enables PTY with server defaults") {
  ExecObservations observations;
  auto fixture = makeFixture();

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container =
        kj::rc<Container>(rpc::Container::Client(kj::heap<MockExecContainerServer>(
                              env.context.getByteStreamFactory(), observations, kj::none)),
            true);

    ExecOptions options;
    options.pty = kj::OneOf<bool, ExecPtyOptions>(ExecPtyOptions{});

    auto jsPromise = container->exec(env.js, kj::arr(kj::str("/bin/sh")), kj::mv(options))
                         .then(env.js, [](jsg::Lock& js, jsg::Ref<ExecProcess> process) {
      KJ_EXPECT(process->getIsPty());
    });

    return env.context.awaitJs(env.js, kj::mv(jsPromise)).attach(kj::mv(container));
  });

  KJ_EXPECT(observations.execCalled);
  KJ_EXPECT(observations.hadPty);
  // An object with no dimensions sends no dimensions; the server uses its defaults.
  KJ_EXPECT(observations.initialCols == 0);
  KJ_EXPECT(observations.initialRows == 0);
}

KJ_TEST("Container::exec with pty rejects explicit stderr: \"pipe\"") {
  ExecObservations observations;
  auto fixture = makeFixture();

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container =
        kj::rc<Container>(rpc::Container::Client(kj::heap<MockExecContainerServer>(
                              env.context.getByteStreamFactory(), observations, kj::none)),
            true);

    ExecOptions options;
    options.pty = kj::OneOf<bool, ExecPtyOptions>(true);
    options.$stderr.emplace(kj::str("pipe"));

    bool threw = false;
    JSG_TRY(env.js) {
      container->exec(env.js, kj::arr(kj::str("/bin/sh")), kj::mv(options));
    }
    JSG_CATCH(exception KJ_UNUSED) {
      threw = true;
    }
    KJ_EXPECT(threw, "exec() should throw when stderr is \"pipe\" with PTY enabled");

    return kj::READY_NOW;
  });
}

KJ_TEST("Container::exec resize() rejects zero dimensions") {
  ExecObservations observations;
  auto fixture = makeFixture();

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container =
        kj::rc<Container>(rpc::Container::Client(kj::heap<MockExecContainerServer>(
                              env.context.getByteStreamFactory(), observations, kj::none)),
            true);

    ExecOptions options;
    options.pty = kj::OneOf<bool, ExecPtyOptions>(true);

    auto jsPromise = container->exec(env.js, kj::arr(kj::str("/bin/sh")), kj::mv(options))
                         .then(env.js, [](jsg::Lock& js, jsg::Ref<ExecProcess> process) {
      // Zero cols should throw
      bool threw = false;
      JSG_TRY(js) {
        process->resize(js, 0, 24);
      }
      JSG_CATCH(exception KJ_UNUSED) {
        threw = true;
      }
      KJ_EXPECT(threw, "resize() should reject zero cols");

      // Zero rows should throw
      threw = false;
      JSG_TRY(js) {
        process->resize(js, 80, 0);
      }
      JSG_CATCH(exception KJ_UNUSED) {
        threw = true;
      }
      KJ_EXPECT(threw, "resize() should reject zero rows");
    });

    return env.context.awaitJs(env.js, kj::mv(jsPromise)).attach(kj::mv(container));
  });
}

KJ_TEST("Container::exec resize() rejects out-of-range dimensions") {
  ExecObservations observations;
  auto fixture = makeFixture();

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container =
        kj::rc<Container>(rpc::Container::Client(kj::heap<MockExecContainerServer>(
                              env.context.getByteStreamFactory(), observations, kj::none)),
            true);

    ExecOptions options;
    options.pty = kj::OneOf<bool, ExecPtyOptions>(true);

    auto jsPromise = container->exec(env.js, kj::arr(kj::str("/bin/sh")), kj::mv(options))
                         .then(env.js, [](jsg::Lock& js, jsg::Ref<ExecProcess> process) {
      // Cols > 65535 should throw
      bool threw = false;
      JSG_TRY(js) {
        process->resize(js, 65536, 24);
      }
      JSG_CATCH(exception KJ_UNUSED) {
        threw = true;
      }
      KJ_EXPECT(threw, "resize() should reject cols > 65535");

      // Negative cols should throw
      threw = false;
      JSG_TRY(js) {
        process->resize(js, -1, 24);
      }
      JSG_CATCH(exception KJ_UNUSED) {
        threw = true;
      }
      KJ_EXPECT(threw, "resize() should reject negative cols");
    });

    return env.context.awaitJs(env.js, kj::mv(jsPromise)).attach(kj::mv(container));
  });
}

KJ_TEST("Container::exec process outlives the IoContext its abort action was registered in") {
  // An ExecProcess is a jsg::Object, so GC or isolate teardown destroys it — potentially long
  // after the IoContext that was current when exec() registered its kill-on-abort action on the
  // signal. Releasing that registration therefore has to stay safe once that context is gone.
  ExecObservations observations;
  auto fixture = makeFixture();

  kj::Maybe<jsg::Ref<ExecProcess>> survivor;

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container =
        kj::rc<Container>(rpc::Container::Client(kj::heap<MockExecContainerServer>(
                              env.context.getByteStreamFactory(), observations, kj::none)),
            true);

    ExecOptions options;
    options.signal = JsAbortSignal::create(env.js);

    auto jsPromise = container->exec(env.js, kj::arr(kj::str("/bin/sh")), kj::mv(options))
                         .then(env.js, [&survivor](jsg::Lock& js, jsg::Ref<ExecProcess> process) {
      // Stands in for a Worker stashing the process somewhere that outlives the request.
      survivor = kj::mv(process);
    });

    return env.context.awaitJs(env.js, kj::mv(jsPromise)).attach(kj::mv(container));
  });

  KJ_EXPECT(observations.execCalled);
  KJ_EXPECT(survivor != kj::none);

  // Drop the process from a later request's context, which is where a stashed one would
  // ordinarily be collected.
  fixture.runInIoContext([&](const TestFixture::Environment&) { survivor = kj::none; });
}

KJ_TEST("Container::exec rejects when its signal aborts before the process starts") {
  ExecObservations observations;
  // An actor runs the exec RPC as a waitUntil task, as in production.
  TestFixture fixture({.actorId = Worker::Actor::Id(kj::str("container-exec-abort"))});
  auto request = fixture.newIncomingRequest();
  auto spawned = kj::newPromiseAndFulfiller<void>();
  kj::Maybe<kj::Rc<Container>> container;
  kj::Maybe<JsAbortSignal> signal;
  kj::Maybe<jsg::V8Ref<v8::Promise>> result;

  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    container = kj::rc<Container>(
        rpc::Container::Client(kj::heap<MockExecContainerServer>(
            env.context.getByteStreamFactory(), observations, kj::none, kj::mv(spawned.promise))),
        true);
    signal = JsAbortSignal::create(env.js);
    ExecOptions options;
    options.signal = KJ_ASSERT_NONNULL(signal).addRef(env.js);

    auto promise =
        KJ_ASSERT_NONNULL(container)->exec(env.js, kj::arr(kj::str("/bin/sh")), kj::mv(options));
    promise.markAsHandled(env.js);
    result.emplace(env.isolate, promise.consumeHandle(env.js));
  });
  fixture.pollEventLoop();
  KJ_EXPECT(observations.execCalled);

  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    KJ_EXPECT(KJ_ASSERT_NONNULL(result).getHandle(env.js)->State() == v8::Promise::kPending);
    KJ_ASSERT_NONNULL(signal).triggerAbort(env.js, jsg::JsValue(env.js.str("stop"_kj)));
  });
  fixture.pollEventLoop();

  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto promise = KJ_ASSERT_NONNULL(result).getHandle(env.js);
    KJ_ASSERT(promise->State() == v8::Promise::kRejected);
    KJ_EXPECT(promise->Result()->StrictEquals(KJ_ASSERT_NONNULL(signal).getReason(env.js)));
  });
  KJ_EXPECT(observations.killSignals.size() == 0);

  fixture.enterContext(*request, [&](const TestFixture::Environment&) {
    result = kj::none;
    signal = kj::none;
  });

  // The process starts after the abort, so it is killed at once.
  spawned.fulfiller->fulfill();
  fixture.drainAndDestroy(kj::mv(request));
  KJ_EXPECT(observations.killSignals.size() == 1);
  KJ_EXPECT(observations.killSignals[0] == 9);
}

KJ_TEST("Container reuses a healthy HTTP tunnel") {
  runTunnelTest(ResponseMode::KEEP_ALIVE, 1);
}

KJ_TEST("Container discards a tunnel closed after a complete response") {
  runTunnelTest(ResponseMode::CLOSE_AFTER_RESPONSE, 2, PortPooling::POOLED, WaitForClose::YES);
}

KJ_TEST("Container propagates clean EOF for a close-delimited response") {
  runTunnelTest(ResponseMode::CLOSE_DELIMITED, 2, PortPooling::POOLED, WaitForClose::YES);
}

KJ_TEST("Container fetch completes when Port.connect() stays outstanding") {
  // Port.connect() returns only once the container has accepted the connection, but the request
  // can be written on the pipelined `up` before then, so the tunnel must be usable as soon as the
  // `up`/`down` streams exist. `deferConnect` resolves `up` with setPipeline() and keeps connect()
  // outstanding for the whole request; a fetcher that awaited connect() before returning the
  // stream would hang here.
  auto fixture = makeFixture();
  capnp::ByteStreamFactory byteStreamFactory;
  size_t connectCount = 0;

  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto container = env.js.alloc<Container>(
        rpc::Container::Client(kj::heap<TestContainerServer>(byteStreamFactory,
            ResponseMode::KEEP_ALIVE, connectCount, kj::none, kj::none, /*deferConnect=*/true)),
        true);
    auto fetcher = container->getTcpPort(env.js, 8080);
    auto client = fetcher.getServiceTarget().getClient(env.context, kj::none, "container"_kjc);
    auto& headerTable = env.context.getHeaderTable();
    return makeTestRequest(*client, headerTable)
        .attach(kj::mv(client), kj::mv(fetcher), kj::mv(container));
  });

  KJ_EXPECT(connectCount == 1);
}

void runFetchFailureTest(ResponseMode mode,
    PortPooling pooling,
    kj::Maybe<kj::StringPtr> expectedDescription = kj::none) {
  auto fixture = makeFixture();
  capnp::ByteStreamFactory byteStreamFactory;
  size_t connectCount = 0;

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container = env.js.alloc<Container>(rpc::Container::Client(kj::heap<TestContainerServer>(
                                                 byteStreamFactory, mode, connectCount)),
        true);
    setUpPortPooling(env.js, *container, pooling);
    auto fetcher = container->getTcpPort(env.js, 8080);
    auto client = fetcher.getServiceTarget().getClient(env.context, kj::none, "container"_kjc);
    auto& headerTable = env.context.getHeaderTable();

    kj::HttpHeaders headers(headerTable);
    kj::NullStream requestBody;
    TestResponse response;
    bool threw = false;
    try {
      co_await client->request(
          kj::HttpMethod::GET, "http://container/"_kj, headers, requestBody, response);
    } catch (...) {
      KJ_IF_SOME(description, expectedDescription) {
        auto exception = kj::getCaughtExceptionAsKj();
        KJ_EXPECT(exception.getDescription() == description, exception);
      }
      threw = true;
    }
    KJ_EXPECT(threw, "expected container fetch to fail");
  });

  KJ_EXPECT(connectCount == 1);
}

KJ_TEST("Container fails a fetch when a pooled tunnel disconnects uncleanly") {
  runFetchFailureTest(ResponseMode::TRUNCATED_DISCONNECT, PortPooling::POOLED);
}

KJ_TEST("Container fails a fetch when a non-pooled tunnel disconnects uncleanly") {
  runFetchFailureTest(ResponseMode::TRUNCATED_DISCONNECT, PortPooling::UNPOOLED);
}

KJ_TEST("Container preserves pooled Port.connect() errors") {
  runFetchFailureTest(
      ResponseMode::CONNECT_FAILURE, PortPooling::POOLED, "jsg.Error: Testing error path"_kj);
}

KJ_TEST("Container preserves non-pooled Port.connect() errors") {
  runFetchFailureTest(
      ResponseMode::CONNECT_FAILURE, PortPooling::UNPOOLED, "jsg.Error: Testing error path"_kj);
}

KJ_TEST("Container preserves pooled Port.connect() errors when down is dropped first") {
  runFetchFailureTest(ResponseMode::DOWN_DROPPED_CONNECT_FAILURE, PortPooling::POOLED,
      "jsg.Error: Testing error path"_kj);
}

KJ_TEST("Container preserves non-pooled Port.connect() errors when down is dropped first") {
  runFetchFailureTest(ResponseMode::DOWN_DROPPED_CONNECT_FAILURE, PortPooling::UNPOOLED,
      "jsg.Error: Testing error path"_kj);
}

KJ_TEST("Container propagates pooled upstream pump failures") {
  runFetchFailureTest(
      ResponseMode::UPSTREAM_FAILURE, PortPooling::POOLED, "jsg.Error: Upstream write failed"_kj);
}

KJ_TEST("Container propagates non-pooled upstream pump failures") {
  runFetchFailureTest(
      ResponseMode::UPSTREAM_FAILURE, PortPooling::UNPOOLED, "jsg.Error: Upstream write failed"_kj);
}

KJ_TEST("Container preserves Port.connect() errors when a request body is pumped") {
  // The request body comes from a capnp ByteStream, which a pump into `up` would redirect with
  // getSubstream(). While Port.connect() is outstanding the body must be written instead, so that
  // the fetch fails with connect()'s error.
  auto fixture = makeFixture();
  capnp::ByteStreamFactory byteStreamFactory;
  size_t connectCount = 0;
  UpRecording recording;

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container = env.js.alloc<Container>(
        rpc::Container::Client(kj::heap<TestContainerServer>(byteStreamFactory,
            ResponseMode::PIPELINED_CONNECT_FAILURE, connectCount, kj::none, kj::none,
            /*deferConnect=*/false, recording)),
        true);
    auto fetcher = container->getTcpPort(env.js, 8080);
    auto client = fetcher.getServiceTarget().getClient(env.context, kj::none, "container"_kjc);

    auto bodyPipe = kj::newOneWayPipe();
    auto bodyStream = byteStreamFactory.kjToCapnp(kj::mv(bodyPipe.out));
    KnownLengthInput requestBody(*bodyPipe.in, 4);
    kj::HttpHeaders headers(env.context.getHeaderTable());
    TestResponse response;
    bool threw = false;
    try {
      co_await client->request(
          kj::HttpMethod::POST, "http://container/"_kj, headers, requestBody, response);
    } catch (...) {
      auto exception = kj::getCaughtExceptionAsKj();
      KJ_EXPECT(exception.getDescription() == "jsg.Error: Testing error path", exception);
      threw = true;
    }
    KJ_EXPECT(threw, "expected container fetch to fail");
  });

  KJ_EXPECT(connectCount == 1);
  KJ_EXPECT(!recording.substreamRequested);
}

KJ_TEST("Container redirects a pumped request body to `up` once Port.connect() has returned") {
  auto fixture = makeFixture();
  capnp::ByteStreamFactory byteStreamFactory;
  size_t connectCount = 0;
  UpRecording recording;

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container = env.js.alloc<Container>(
        rpc::Container::Client(
            kj::heap<TestContainerServer>(byteStreamFactory, ResponseMode::KEEP_ALIVE, connectCount,
                kj::none, kj::none, /*deferConnect=*/false, recording)),
        true);
    auto firstFetcher = container->getTcpPort(env.js, 8080);
    auto secondFetcher = container->getTcpPort(env.js, 8080);
    auto first = firstFetcher.getServiceTarget().getClient(env.context, kj::none, "container"_kjc);
    auto second =
        secondFetcher.getServiceTarget().getClient(env.context, kj::none, "container"_kjc);
    auto& headerTable = env.context.getHeaderTable();

    // Opens the tunnel that the second request reuses.
    co_await makeTestRequest(*first, headerTable);

    auto bodyPipe = kj::newOneWayPipe();
    auto bodyStream = byteStreamFactory.kjToCapnp(kj::mv(bodyPipe.out));
    auto bodyWriter = byteStreamFactory.capnpToKjExplicitEnd(bodyStream);
    KnownLengthInput requestBody(*bodyPipe.in, 4);
    kj::HttpHeaders headers(headerTable);
    TestResponse response;
    co_await kj::joinPromisesFailFast(
        kj::arr(second->request(
                    kj::HttpMethod::POST, "http://container/"_kj, headers, requestBody, response),
            bodyWriter->write("body"_kjb).then([&bodyWriter]() { return bodyWriter->end(); })));
    KJ_EXPECT(response.statusCode == 200);
  });

  KJ_EXPECT(connectCount == 1);
  KJ_EXPECT(recording.substreamRequested);
  KJ_ASSERT(recording.requestBodies.size() == 2);
  KJ_EXPECT(recording.requestBodies[1] == "body");
}

KJ_TEST("Container fails a raw connect() when the tunnel disconnects uncleanly") {
  auto fixture = makeFixture();
  capnp::ByteStreamFactory byteStreamFactory;
  size_t connectCount = 0;

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container = env.js.alloc<Container>(
        rpc::Container::Client(kj::heap<TestContainerServer>(
            byteStreamFactory, ResponseMode::TRUNCATED_DISCONNECT, connectCount)),
        true);
    auto fetcher = container->getTcpPort(env.js, 8080);
    auto client = fetcher.getServiceTarget().getClient(env.context, kj::none, "container"_kjc);
    auto& headerTable = env.context.getHeaderTable();

    auto pipe = kj::newTwoWayPipe();
    TestConnectResponse response;
    kj::NullStream discard;
    kj::HttpHeaders headers(headerTable);
    kj::HttpConnectSettings settings{.useTls = false};

    auto connectPromise =
        client->connect("container"_kjc, headers, *pipe.ends[0], response, settings);

    // Drive both directions because the pipe is unbuffered.
    auto driveRequest =
        pipe.ends[1]->write("GET / HTTP/1.1\r\n\r\n"_kjb).then([]() -> kj::Promise<void> {
      return kj::NEVER_DONE;
    });
    auto drainResponse = pipe.ends[1]->pumpTo(discard).then(
        [](uint64_t) -> kj::Promise<void> { return kj::NEVER_DONE; });

    bool threw = false;
    try {
      co_await connectPromise.exclusiveJoin(kj::mv(driveRequest))
          .exclusiveJoin(kj::mv(drainResponse));
    } catch (...) {
      threw = true;
    }
    KJ_EXPECT(response.accepted);
    KJ_EXPECT(threw, "expected the truncated tunnel to fail connect()");
  });

  KJ_EXPECT(connectCount == 1);
}

KJ_TEST("Container aborts the up tunnel when a connect() is torn down mid-request") {
  // When the tunnel is torn down before the client has finished writing its request (so no clean
  // half-close/end() has happened), the up direction must be dropped uncleanly -- i.e. reported to
  // the container as an abort, not as a completed request. This matches the pre-tunnel-reuse
  // behavior, where the up ExplicitEndOutputStream was simply destroyed without end() on any
  // abnormal teardown.
  auto fixture = makeFixture();
  capnp::ByteStreamFactory byteStreamFactory;
  size_t connectCount = 0;
  bool upEndedUncleanly = false;

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container = env.js.alloc<Container>(
        rpc::Container::Client(kj::heap<TestContainerServer>(byteStreamFactory,
            ResponseMode::TRUNCATED_DISCONNECT, connectCount, kj::none, upEndedUncleanly)),
        true);
    auto fetcher = container->getTcpPort(env.js, 8080);
    auto client = fetcher.getServiceTarget().getClient(env.context, kj::none, "container"_kjc);
    auto& headerTable = env.context.getHeaderTable();

    auto pipe = kj::newTwoWayPipe();
    TestConnectResponse response;
    kj::NullStream discard;
    kj::HttpHeaders headers(headerTable);
    kj::HttpConnectSettings settings{.useTls = false};

    auto connectPromise =
        client->connect("container"_kjc, headers, *pipe.ends[0], response, settings);

    // Write a partial request and then leave the write half open (NEVER_DONE), so the up pump
    // never sees EOF and never performs a clean end(). The container-side truncated disconnect is
    // what tears the tunnel down.
    auto driveRequest =
        pipe.ends[1]->write("GET / HTTP/1.1\r\n\r\n"_kjb).then([]() -> kj::Promise<void> {
      return kj::NEVER_DONE;
    });
    auto drainResponse = pipe.ends[1]->pumpTo(discard).then(
        [](uint64_t) -> kj::Promise<void> { return kj::NEVER_DONE; });

    try {
      co_await connectPromise.exclusiveJoin(kj::mv(driveRequest))
          .exclusiveJoin(kj::mv(drainResponse));
    } catch (...) {
      // Expected: the truncated tunnel fails the connect().
    }

    // Let the aborted up capability's drop propagate back to the container-side receiver.
    for (auto i = 0; i < 20 && !upEndedUncleanly; ++i) {
      co_await kj::evalLater([]() {});
    }
  });

  KJ_EXPECT(connectCount == 1);
  KJ_EXPECT(upEndedUncleanly, "up tunnel should be aborted, not cleanly ended, on teardown");
}

KJ_TEST("Container fails a raw connect() when the upstream half-close fails") {
  auto fixture = makeFixture();
  capnp::ByteStreamFactory byteStreamFactory;
  size_t connectCount = 0;

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container = env.js.alloc<Container>(
        rpc::Container::Client(kj::heap<TestContainerServer>(
            byteStreamFactory, ResponseMode::UPSTREAM_END_FAILURE, connectCount)),
        true);
    auto fetcher = container->getTcpPort(env.js, 8080);
    auto client = fetcher.getServiceTarget().getClient(env.context, kj::none, "container"_kjc);
    auto& headerTable = env.context.getHeaderTable();

    auto pipe = kj::newTwoWayPipe();
    TestConnectResponse response;
    kj::HttpHeaders headers(headerTable);
    kj::HttpConnectSettings settings{.useTls = false};

    auto connectPromise =
        client->connect("container"_kjc, headers, *pipe.ends[0], response, settings);
    auto closeWrite = pipe.ends[1]->write("request"_kjb).then([&pipe]() -> kj::Promise<void> {
      pipe.ends[1]->shutdownWrite();
      return kj::NEVER_DONE;
    });

    bool threw = false;
    try {
      co_await connectPromise.exclusiveJoin(kj::mv(closeWrite));
    } catch (...) {
      auto exception = kj::getCaughtExceptionAsKj();
      KJ_EXPECT(exception.getDescription() == "jsg.Error: Upstream end failed", exception);
      threw = true;
    }
    KJ_EXPECT(response.accepted);
    KJ_EXPECT(threw, "expected the upstream half-close to fail connect()");
  });

  KJ_EXPECT(connectCount == 1);
}

KJ_TEST("Container redirects `down` when a raw connect() is pumped into a capnp ByteStream") {
  auto fixture = makeFixture();
  capnp::ByteStreamFactory byteStreamFactory;
  size_t connectCount = 0;
  bool substreamRequested = false;

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container =
        env.js.alloc<Container>(rpc::Container::Client(kj::heap<TestContainerServer>(
                                    byteStreamFactory, ResponseMode::KEEP_ALIVE, connectCount)),
            true);
    auto fetcher = container->getTcpPort(env.js, 8080);
    auto client = fetcher.getServiceTarget().getClient(env.context, kj::none, "container"_kjc);

    auto pipe = kj::newTwoWayPipe();
    auto responsePipe = kj::newOneWayPipe();
    auto destination =
        byteStreamFactory.capnpToKjExplicitEnd(capnp::ByteStream::Client(kj::heap<RecordingStream>(
            byteStreamFactory.kjToCapnp(kj::mv(responsePipe.out)), substreamRequested)));
    TestConnectResponse response;
    kj::HttpHeaders headers(env.context.getHeaderTable());
    kj::HttpConnectSettings settings{.useTls = false};

    auto connectPromise =
        client->connect("container"_kjc, headers, *pipe.ends[0], response, settings);
    // Like a native pump of the socket's readable into a stream that is sent over RPC.
    auto pumpResponse = pipe.ends[1]->pumpTo(*destination).then([](uint64_t) -> kj::Promise<void> {
      return kj::NEVER_DONE;
    });
    constexpr auto EXPECTED_RESPONSE = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nOK"_kj;
    auto received = kj::heapString(EXPECTED_RESPONSE.size());
    auto exchange =
        pipe.ends[1]->write("GET / HTTP/1.1\r\n\r\n"_kjb).then([&responsePipe, &received]() {
      return responsePipe.in->read(received.asBytes());
    });
    co_await connectPromise.exclusiveJoin(kj::mv(pumpResponse)).exclusiveJoin(kj::mv(exchange));
    KJ_EXPECT(received == EXPECTED_RESPONSE);
    KJ_EXPECT(response.accepted);
  });

  KJ_EXPECT(connectCount == 1);
  KJ_EXPECT(substreamRequested);
}

KJ_TEST("Container preserves Port.connect() errors when `down` is redirected") {
  // Dropping `down` after it has been redirected fails the pump with a generic error before
  // Port.connect() fails.
  auto fixture = makeFixture();
  capnp::ByteStreamFactory byteStreamFactory;
  size_t connectCount = 0;
  bool substreamRequested = false;

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container = env.js.alloc<Container>(
        rpc::Container::Client(kj::heap<TestContainerServer>(
            byteStreamFactory, ResponseMode::DOWN_DROPPED_CONNECT_FAILURE, connectCount)),
        true);
    auto fetcher = container->getTcpPort(env.js, 8080);
    auto client = fetcher.getServiceTarget().getClient(env.context, kj::none, "container"_kjc);

    auto pipe = kj::newTwoWayPipe();
    auto destination =
        byteStreamFactory.capnpToKjExplicitEnd(capnp::ByteStream::Client(kj::heap<RecordingStream>(
            byteStreamFactory.kjToCapnp(kj::heap<kj::NullStream>()), substreamRequested)));
    TestConnectResponse response;
    kj::HttpHeaders headers(env.context.getHeaderTable());
    kj::HttpConnectSettings settings{.useTls = false};

    auto connectPromise =
        client->connect("container"_kjc, headers, *pipe.ends[0], response, settings);
    // Only connect()'s outcome is checked here, not the pump's.
    auto pumpResponse = pipe.ends[1]->pumpTo(*destination).then([](uint64_t) -> kj::Promise<void> {
      return kj::NEVER_DONE;
    }, [](kj::Exception&&) -> kj::Promise<void> { return kj::NEVER_DONE; });

    bool threw = false;
    try {
      co_await connectPromise.exclusiveJoin(kj::mv(pumpResponse));
    } catch (...) {
      auto exception = kj::getCaughtExceptionAsKj();
      KJ_EXPECT(exception.getDescription() == "jsg.Error: Testing error path", exception);
      threw = true;
    }
    KJ_EXPECT(threw, "expected connect() to fail");
  });

  KJ_EXPECT(connectCount == 1);
  KJ_EXPECT(substreamRequested);
}

KJ_TEST("Container reads data and clean EOF from a raw connect()") {
  auto fixture = makeFixture();
  capnp::ByteStreamFactory byteStreamFactory;
  size_t connectCount = 0;

  fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto container = env.js.alloc<Container>(
        rpc::Container::Client(kj::heap<TestContainerServer>(
            byteStreamFactory, ResponseMode::CLOSE_AFTER_RESPONSE, connectCount)),
        true);
    auto fetcher = container->getTcpPort(env.js, 8080);
    auto client =
        asHttpClient(fetcher.getServiceTarget().getClient(env.context, kj::none, "container"_kjc));
    kj::HttpHeaders headers(env.context.getHeaderTable());
    auto request = client->connect("container"_kj, headers, {.useTls = false});
    auto status = co_await request.status;
    KJ_EXPECT(status.statusCode == 200);

    co_await request.connection->write("GET / HTTP/1.1\r\n\r\n"_kjb);

    constexpr auto EXPECTED_RESPONSE = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nOK"_kj;
    kj::Vector<char> received;
    char buf[64]{};
    for (;;) {
      auto n = co_await request.connection->tryRead(buf, 1, sizeof(buf));
      if (n == 0) break;
      received.addAll(kj::arrayPtr(buf, n));
    }
    KJ_EXPECT(kj::heapString(received.asPtr()) == EXPECTED_RESPONSE);
  });

  KJ_EXPECT(connectCount == 1);
}

KJ_TEST("Container does not reuse tunnels for ports beyond the pool limit") {
  runTunnelTest(ResponseMode::KEEP_ALIVE, 2, PortPooling::UNPOOLED);
}

KJ_TEST("Container start invalidates pooled tunnels") {
  auto fixture = makeFixture();
  capnp::ByteStreamFactory byteStreamFactory;
  size_t connectCount = 0;
  auto ioContext = fixture.newIoContext();
  auto request = fixture.newIncomingRequest(*ioContext);
  jsg::Ref<Container> container = nullptr;
  kj::Own<WorkerInterface> first;
  kj::Own<WorkerInterface> second;

  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    container =
        env.js.alloc<Container>(rpc::Container::Client(kj::heap<TestContainerServer>(
                                    byteStreamFactory, ResponseMode::KEEP_ALIVE, connectCount)),
            false);
    auto fetcher = container->getTcpPort(env.js, 8080);
    first = fetcher.getServiceTarget().getClient(env.context, kj::none, "container"_kjc);
  });
  makeTestRequest(*first, ioContext->getHeaderTable()).wait(fixture.getWaitScope());

  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    container->start(env.js, kj::none);
    auto fetcher = container->getTcpPort(env.js, 8080);
    second = fetcher.getServiceTarget().getClient(env.context, kj::none, "container"_kjc);
  });
  makeTestRequest(*second, ioContext->getHeaderTable()).wait(fixture.getWaitScope());

  KJ_EXPECT(connectCount == 2);
}

KJ_TEST("Container TCP port fetcher keeps pooled state alive") {
  auto fixture = makeFixture();
  capnp::ByteStreamFactory byteStreamFactory;
  size_t connectCount = 0;

  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto container =
        kj::rc<Container>(rpc::Container::Client(kj::heap<TestContainerServer>(
                              byteStreamFactory, ResponseMode::KEEP_ALIVE, connectCount)),
            true);
    auto fetcher = container->getTcpPort(env.js, 8080);
    container = nullptr;
    auto client = fetcher.getServiceTarget().getClient(env.context, kj::none, "container"_kjc);
    return makeTestRequest(*client, env.context.getHeaderTable())
        .attach(kj::mv(client), kj::mv(fetcher));
  });

  KJ_EXPECT(connectCount == 1);
}

KJ_TEST("Container request errors do not wait for open tunnel pumps") {
  auto fixture = makeFixture();
  capnp::ByteStreamFactory byteStreamFactory;
  size_t connectCount = 0;
  bool rejected = false;

  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto container = env.js.alloc<Container>(
        rpc::Container::Client(kj::heap<TestContainerServer>(
            byteStreamFactory, ResponseMode::MALFORMED_KEEP_OPEN, connectCount)),
        true);
    auto fetcher = container->getTcpPort(env.js, 8080);
    auto client = fetcher.getServiceTarget().getClient(env.context, kj::none, "container"_kjc);
    auto& headerTable = env.context.getHeaderTable();
    return makeTestRequest(*client, headerTable)
        .then([]() { KJ_FAIL_EXPECT("malformed response should fail"); },
            [&rejected](kj::Exception&& exception) {
      rejected = true;
    }).attach(kj::mv(client), kj::mv(fetcher), kj::mv(container));
  });

  KJ_EXPECT(rejected);
  KJ_EXPECT(connectCount == 1);
}

KJ_TEST("Container::exec does not leave pipe streams on the V8 heap when IoContext ends") {
  ExecObservations observations;
  auto fixture = makeFixture();
  auto context = fixture.newStatelessIoContext();
  auto request = fixture.newIncomingRequest(*context);
  auto spawned = kj::newPromiseAndFulfiller<void>();
  kj::Maybe<rpc::Container::Client> retainedServer;

  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    rpc::Container::Client client = kj::heap<MockExecContainerServer>(
        env.context.getByteStreamFactory(), observations, kj::none, kj::mv(spawned.promise));
    retainedServer = client;
    auto container = kj::rc<Container>(kj::mv(client), true);
    auto promise = container->exec(env.js, kj::arr(kj::str("/bin/sh")), kj::none);
    promise.markAsHandled(env.js);
  });
  fixture.pollEventLoop();
  KJ_EXPECT(observations.execCalled);

  context->abort(KJ_EXCEPTION(FAILED, "context aborted before exec resolved"));
  request = nullptr;
  context = nullptr;
  retainedServer = kj::none;
  fixture.pollEventLoop();

  fixture.expectNoKjIoOnV8Heap();
}

class GatedSnapshotContainerServer final: public rpc::Container::Server {
 public:
  GatedSnapshotContainerServer(kj::Own<kj::PromiseFulfiller<void>> started, kj::Promise<void> gate)
      : started(kj::mv(started)),
        gate(kj::mv(gate)) {}

  kj::Promise<void> monitor(MonitorContext) override {
    return kj::NEVER_DONE;
  }

  kj::Promise<void> snapshotDirectory(SnapshotDirectoryContext context) override {
    started->fulfill();
    return gate.then([context]() mutable {
      auto snap = context.getResults().initSnapshot();
      snap.setId("dir-snap-1");
      snap.setSize(42);
      snap.setDir("/data");
    });
  }

  kj::Promise<void> snapshotContainer(SnapshotContainerContext context) override {
    started->fulfill();
    return gate.then([context]() mutable {
      auto snap = context.getResults().initSnapshot();
      snap.setId("ctr-snap-1");
      snap.setSize(42);
    });
  }

 private:
  kj::Own<kj::PromiseFulfiller<void>> started;
  kj::Promise<void> gate;
};

template <typename StartCall>
void expectContainerSnapshotNotStrandedOnV8Heap(StartCall&& startCall) {
  auto fixture = makeFixture();
  auto context = fixture.newStatelessIoContext();
  auto request = fixture.newIncomingRequest(*context);

  auto started = kj::newPromiseAndFulfiller<void>();
  auto gate = kj::newPromiseAndFulfiller<void>();
  bool startedCalled = false;
  auto watchStarted =
      started.promise.then([&]() { startedCalled = true; }).eagerlyEvaluate(nullptr);

  TerminationTrigger termination;
  auto responseState = kj::rc<test::GuardedResponseState>();
  auto guardedClient = test::wrapWithAsyncGuardedResponses<rpc::Container>(
      kj::heap<GatedSnapshotContainerServer>(kj::mv(started.fulfiller), kj::mv(gate.promise)),
      responseState.addRef());

  kj::Maybe<kj::Rc<Container>> retainedContainer;

  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    termination.prepareTerminatingMicrotask(env.js);

    auto container = kj::rc<Container>(kj::mv(guardedClient), true);
    startCall(env.js, *container);
    retainedContainer = kj::mv(container);
  });

  fixture.pollEventLoop();
  KJ_EXPECT(startedCalled);

  termination.enqueuePreparedMicrotask();

  gate.fulfiller->fulfill();
  fixture.pollEventLoop();

  KJ_EXPECT(termination.wasCalled());
  context->abort(KJ_EXCEPTION(FAILED, "terminated"));
  request = nullptr;
  context = nullptr;
  retainedContainer = kj::none;
  fixture.pollEventLoop();

  KJ_EXPECT(responseState->created);
  KJ_EXPECT(responseState->destroyed);

  fixture.expectNoKjIoOnV8Heap(termination);
}

KJ_TEST("Container::snapshotDirectory does not strand capnp::Response on V8 heap on termination") {
  expectContainerSnapshotNotStrandedOnV8Heap([](jsg::Lock& js, Container& container) {
    auto promise = container.snapshotDirectory(
        js, Container::DirectorySnapshotOptions{.dir = kj::str("/data"), .name = kj::none});
    promise.markAsHandled(js);
  });
}

KJ_TEST("Container::snapshotContainer does not strand capnp::Response on V8 heap on termination") {
  expectContainerSnapshotNotStrandedOnV8Heap([](jsg::Lock& js, Container& container) {
    auto promise = container.snapshotContainer(js, kj::none);
    promise.markAsHandled(js);
  });
}

}  // namespace
}  // namespace workerd::api
