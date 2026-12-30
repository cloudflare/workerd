// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Pins what a script sees of the C++ ctx.container (api::Container) and the RPCs it makes, for
// the methods a port of it covers: what each method throws, returns, resolves or rejects with, for
// each kind of argument; the order it reads a startup option's properties in; `running` and
// `images`; the options exec() sends and the process it resolves with; how monitor(), destroy()
// and signal() settle against each other; and each RPC's parameters. Each case runs with each
// binding in `BINDINGS`, under each set of flags in `CONFIGS`, against a container server whose
// behavior depends only on the RPCs it gets. The C++ Container's result must be the case's
// expectation, and every other binding's must be the C++ Container's. A port of ctx.container adds
// its binding to `BINDINGS`.

#include <workerd/api/container.h>
#include <workerd/io/observer.h>
#include <workerd/io/worker-interface.h>
#include <workerd/jsg/script.h>
#include <workerd/tests/test-fixture.h>

#include <capnp/message.h>
#include <capnp/serialize-text.h>
#include <kj/test.h>

namespace workerd::api {
namespace {

// The span every request in these tests is in, which start() forwards.
class TracingRequestObserver final: public RequestObserver {
 public:
  SpanParent getSpan() override {
    return SpanParent::fromSpanContext(
        tracing::SpanContext(tracing::TraceId(0x0123456789abcdef, 0xfedcba9876543210),
            tracing::SpanId(0x123456789abcdef0), tracing::TraceFlags(0x01)));
  }
};

// The request's span, as start() sends it, in Cap'n Proto text.
constexpr kj::StringPtr EXPECTED_SPAN =
    "(traceId = (high = 18364758544493064720, low = 81985529216486895), "
    "info = (spanId = 1311768467463790320), traceFlags = (value = (set = 1)))"_kj;

// What a container server got, and the state of its container.
struct Recording {
  explicit Recording(bool running, kj::String expectedFlags)
      : running(running),
        expectedFlags(kj::mv(expectedFlags)) {}

  // Each RPC, as its name and its parameters in Cap'n Proto text, in the order they arrived.
  kj::Vector<kj::String> calls;
  bool running;
  // The compatibility flags start() should send, in Cap'n Proto text. A start() that sends others
  // is recorded with "; other compatibilityFlags", and its flags are otherwise left out, as is a
  // span context that is the request's.
  kj::String expectedFlags;
  // Resolves with the exit code of the container running now, if it is.
  kj::Maybe<kj::Own<kj::PromiseFulfiller<int32_t>>> exit;
  kj::Maybe<kj::ForkedPromise<int32_t>> exited;
  // The image and labels of the last start().
  kj::String image;
  kj::Vector<std::pair<kj::String, kj::String>> labels;

  void stop(int32_t exitCode) {
    running = false;
    KJ_IF_SOME(fulfiller, exit) {
      fulfiller->fulfill(kj::cp(exitCode));
    }
    exit = kj::none;
  }
};

// A start() of this image fails its monitor() RPC.
constexpr kj::StringPtr MONITOR_FAILS = "monitor/fails"_kj;
// A snapshot of this name is larger than Number.MAX_SAFE_INTEGER.
constexpr kj::StringPtr HUGE_SNAPSHOT = "huge"_kj;
// A signal() of this number doesn't stop the container; any other stops it with 128 + the number.
constexpr uint32_t IGNORED_SIGNAL = 10;

template <typename Reader>
kj::String encode(Reader reader) {
  capnp::TextCodec codec;
  return codec.encode(reader);
}

// A process that exec() started, which records the calls on its handle. It exits with 3, and has
// no stdin to write to.
class RecordingProcessHandle final: public rpc::Container::ProcessHandle::Server {
 public:
  explicit RecordingProcessHandle(Recording& recording): recording(recording) {}

  kj::Promise<void> wait(WaitContext context) override {
    recording.calls.add(kj::str("wait"));
    context.getResults().setExitCode(3);
    return kj::READY_NOW;
  }

  kj::Promise<void> stdinWriter(StdinWriterContext context) override {
    recording.calls.add(kj::str("stdinWriter"));
    return KJ_EXCEPTION(FAILED, "jsg.Error: no stdin");
  }

  kj::Promise<void> kill(KillContext context) override {
    recording.calls.add(kj::str("kill", encode(context.getParams())));
    return kj::READY_NOW;
  }

  kj::Promise<void> resize(ResizeContext context) override {
    recording.calls.add(kj::str("resize", encode(context.getParams())));
    return kj::READY_NOW;
  }

 private:
  Recording& recording;
};

class RecordingContainerServer final: public rpc::Container::Server {
 public:
  explicit RecordingContainerServer(Recording& recording): recording(recording) {
    if (recording.running) run();
  }

  kj::Promise<void> start(StartContext context) override {
    auto params = context.getParams();
    capnp::MallocMessageBuilder message;
    message.setRoot(params);
    auto copy = message.getRoot<rpc::Container::StartParams>();
    auto flags = encode(copy.getCompatibilityFlags().asReader());
    copy.disownCompatibilityFlags();
    auto span = encode(copy.getSpanContext().asReader());
    copy.disownSpanContext();
    // An image of more than a few bytes is recorded as its size.
    if (params.getSource().isImage() && params.getSource().getImage().size() > 64) {
      copy.getSource().setImage(kj::str("<", params.getSource().getImage().size(), " bytes>"));
    }
    recording.calls.add(kj::str("start", encode(copy.asReader()),
        flags == recording.expectedFlags ? ""_kj : "; other compatibilityFlags"_kj,
        span == EXPECTED_SPAN ? ""_kj : kj::str("; spanContext = ", span)));
    recording.image =
        params.getSource().isImage() ? kj::str(params.getSource().getImage()) : kj::str();
    recording.labels.clear();
    for (auto label: params.getLabels()) {
      recording.labels.add(kj::str(label.getName()), kj::str(label.getValue()));
    }
    run();
    return kj::READY_NOW;
  }

  kj::Promise<void> monitor(MonitorContext context) override {
    recording.calls.add(kj::str("monitor"));
    if (recording.image == MONITOR_FAILS) {
      recording.running = false;
      return KJ_EXCEPTION(FAILED, "jsg.Error: monitor failed");
    }
    KJ_IF_SOME(exited, recording.exited) {
      return exited.addBranch().then(
          [context](int32_t exitCode) mutable { context.getResults().setExitCode(exitCode); });
    }
    return kj::READY_NOW;
  }

  kj::Promise<void> destroy(DestroyContext context) override {
    recording.calls.add(kj::str("destroy"));
    recording.stop(0);
    return kj::READY_NOW;
  }

  kj::Promise<void> signal(SignalContext context) override {
    auto signo = context.getParams().getSigno();
    recording.calls.add(kj::str("signal", encode(context.getParams())));
    if (signo != IGNORED_SIGNAL) {
      recording.stop(128 + signo);
    }
    return kj::READY_NOW;
  }

  kj::Promise<void> setInactivityTimeout(SetInactivityTimeoutContext context) override {
    recording.calls.add(kj::str("setInactivityTimeout", encode(context.getParams())));
    return kj::READY_NOW;
  }

  kj::Promise<void> inspect(InspectContext context) override {
    recording.calls.add(kj::str("inspect"));
    auto info = context.getResults().initInfo();
    if (!recording.running) {
      info.setNone();
      return kj::READY_NOW;
    }
    auto started = info.initStarted();
    started.setImage(recording.image);
    auto labels = started.initLabels(recording.labels.size());
    for (auto i: kj::indices(recording.labels)) {
      labels[i].setName(recording.labels[i].first);
      labels[i].setValue(recording.labels[i].second);
    }
    return kj::READY_NOW;
  }

  // Starts process 7, whose handle records the calls on it, and records the command, which writers
  // it got and the options, whose span context is left out if it is the request's.
  kj::Promise<void> exec(ExecContext context) override {
    auto params = context.getParams();
    capnp::MallocMessageBuilder message;
    message.setRoot(params.getParams());
    auto copy = message.getRoot<rpc::Container::ExecOptions>();
    auto span = encode(copy.getSpanContext().asReader());
    copy.disownSpanContext();
    recording.calls.add(kj::str("exec", encode(params.getCmd()), " ", encode(copy.asReader()),
        params.hasStdoutWriter() ? "; stdoutWriter"_kj : ""_kj,
        params.hasStderrWriter() ? "; stderrWriter"_kj : ""_kj,
        span == EXPECTED_SPAN ? ""_kj : kj::str("; spanContext = ", span)));
    auto process = context.getResults().initProcess();
    process.setPid(7);
    process.setHandle(kj::heap<RecordingProcessHandle>(recording));
    return kj::READY_NOW;
  }

  kj::Promise<void> getTcpPort(GetTcpPortContext context) override {
    recording.calls.add(kj::str("getTcpPort"));
    return KJ_EXCEPTION(FAILED, "no ports");
  }

  kj::Promise<void> setLabels(SetLabelsContext context) override {
    recording.calls.add(kj::str("setLabels", encode(context.getParams())));
    recording.labels.clear();
    for (auto label: context.getParams().getLabels()) {
      recording.labels.add(kj::str(label.getName()), kj::str(label.getValue()));
    }
    return kj::READY_NOW;
  }

  kj::Promise<void> snapshotDirectory(SnapshotDirectoryContext context) override {
    auto params = context.getParams();
    recordWithSpan("snapshotDirectory", params);
    auto snapshot = context.getResults().initSnapshot();
    snapshot.setId("dir-1");
    snapshot.setSize(snapshotSize(params.getName()));
    snapshot.setDir(params.getDir());
    snapshot.setName(params.getName());
    return kj::READY_NOW;
  }

  kj::Promise<void> snapshotContainer(SnapshotContainerContext context) override {
    auto params = context.getParams();
    recordWithSpan("snapshotContainer", params);
    auto snapshot = context.getResults().initSnapshot();
    snapshot.setId("container-1");
    snapshot.setSize(snapshotSize(params.getName()));
    snapshot.setName(params.getName());
    return kj::READY_NOW;
  }

 private:
  Recording& recording;

  // A snapshot named HUGE_SNAPSHOT is larger than Number.MAX_SAFE_INTEGER.
  static uint64_t snapshotSize(kj::StringPtr name) {
    return name == HUGE_SNAPSHOT ? static_cast<uint64_t>(1) << 60 : 42;
  }

  // Records the call `method` with `params`, whose span context is left out if it is the
  // request's.
  template <typename Reader>
  void recordWithSpan(kj::StringPtr method, Reader params) {
    capnp::MallocMessageBuilder message;
    message.setRoot(params);
    auto copy = message.getRoot<capnp::FromReader<Reader>>();
    auto span = encode(copy.getSpanContext().asReader());
    copy.disownSpanContext();
    recording.calls.add(kj::str(method, encode(copy.asReader()),
        span == EXPECTED_SPAN ? ""_kj : kj::str("; spanContext = ", span)));
  }

  // Starts a container, which runs until destroyed or signaled.
  void run() {
    auto paf = kj::newPromiseAndFulfiller<int32_t>();
    recording.running = true;
    recording.exit = kj::mv(paf.fulfiller);
    recording.exited = paf.promise.fork();
  }
};

// `text` with each byte other than printable ASCII and newline as \xNN, as an RPC parameter that
// isn't valid UTF-8 can be.
kj::String escapeNonPrintable(kj::StringPtr text) {
  kj::Vector<char> result(text.size() + 1);
  for (char c: text) {
    auto byte = static_cast<kj::byte>(c);
    if (c == '\n' || (byte >= 0x20 && byte < 0x7f)) {
      result.add(c);
    } else {
      static constexpr char HEX[] = "0123456789abcdef";
      result.addAll(kj::StringPtr("\\x"));
      result.add(HEX[byte >> 4]);
      result.add(HEX[byte & 0xf]);
    }
  }
  result.add('\0');
  return kj::String(result.releaseAsArray());
}

// Makes a ctx.container over `client`, running or not, with `images`.
using MakeBinding = jsg::JsValue (*)(
    jsg::Lock& js, rpc::Container::Client client, bool running, jsg::Dict<kj::String> images);

// The C++ Container.
jsg::JsValue cppContainer(
    jsg::Lock& js, rpc::Container::Client client, bool running, jsg::Dict<kj::String> images) {
  auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<Container>>());
  return jsg::JsValue(
      handler.wrap(js, js.alloc<Container>(kj::mv(client), running, kj::mv(images))));
}

struct Binding {
  kj::StringPtr name;
  MakeBinding make;
  // It is a whole ctx.container: it has every method of the C++ Container, and its prototype has
  // the C++ Container's keys, attributes and lengths.
  bool whole;
};

// The C++ Container first: the others are checked against it.
constexpr Binding BINDINGS[] = {
  {"C++"_kj, cppContainer, true},
};

// The flags of a fixture. Each set but the first differs from the first in one flag.
struct Config {
  kj::StringPtr name;
  bool captureThrows = false;
  bool workerdExperimental = false;
  bool fastJsgStruct = false;
  bool specCompliant = false;
};

constexpr Config CONFIGS[] = {
  {.name = "default"_kj},
  {.name = "capture_async_api_throws"_kj, .captureThrows = true},
  {.name = "experimental"_kj, .workerdExperimental = true},
  {.name = "fast_jsg_struct"_kj, .fastJsgStruct = true},
  {.name = "spec_compliant_property_attributes"_kj, .specCompliant = true},
};

struct Flags {
  explicit Flags(const Config& config) {
    auto flags = message.initRoot<CompatibilityFlags>();
    flags.setCaptureThrowsAsRejections(config.captureThrows);
    flags.setWorkerdExperimental(config.workerdExperimental);
    flags.setFastJsgStruct(config.fastJsgStruct);
    flags.setSpecCompliantPropertyAttributes(config.specCompliant);
  }
  CompatibilityFlags::Reader get() {
    return message.getRoot<CompatibilityFlags>().asReader();
  }
  capnp::MallocMessageBuilder message;
};

TestFixture makeFixture(CompatibilityFlags::Reader flags) {
  return TestFixture(TestFixture::SetupParams{
    .featureFlags = flags,
    .requestObserverFactory = kj::Function<kj::Own<RequestObserver>()>(
        []() -> kj::Own<RequestObserver> { return kj::refcounted<TracingRequestObserver>(); }),
  });
}

// `operation`, an async function of a container `c`, `call` and `started`, as a script whose result
// is what `call` logged. `call(label, f)` calls `f` and logs what it threw or returned; if that is
// a promise, it logs what the promise resolved or rejected with once it settles, and returns a
// promise that resolves then. `started()` resolves once the RPCs sent so far have arrived, as an
// inspect() after them has: a start() RPC can then no longer be canceled before it arrives, which
// a destroy() or start() in the same turn as it does.
kj::String script(kj::StringPtr operation) {
  return kj::str(R"js(
    (async (c) => {
      const out = [];
      // An internal error's reference is random, so it is left out.
      const error = (e) => String(e).replace(/reference = \w+/, "reference") +
          (e?.exitCode === undefined ? "" : `; exitCode: ${e.exitCode}`);
      const show = (v) => {
        if (v === undefined) return "undefined";
        if (typeof v === "object" && v !== null && !Array.isArray(v) &&
            Object.getPrototypeOf(v) !== Object.prototype) {
          return `[object ${v.constructor?.name}]`;
        }
        return JSON.stringify(v);
      };
      const call = (label, f) => {
        let result;
        try {
          result = f();
        } catch (e) {
          out.push(`${label} threw ${error(e)}`);
          return Promise.resolve();
        }
        if (result instanceof Promise) {
          return result.then((v) => { out.push(`${label} resolved ${show(v)}`); },
              (e) => { out.push(`${label} rejected ${error(e)}`); });
        }
        out.push(`${label} returned ${show(result)}`);
        return Promise.resolve();
      };
      const started = () => c.inspect().then(() => {});
      await ()js",
      operation, R"js()(c, call, started);
      // Characters other than printable ASCII are shown as \u{...}: a NUL would end the string
      // C++ reads the result as.
      return out.join("\n").replace(/[^\n\x20-\x7e]/gu,
          (ch) => `\\u{${ch.codePointAt(0).toString(16)}}`);
    })
  )js");
}

struct Case {
  kj::StringPtr operation;
  // What the script resolves to with the C++ Container under the default flags, then the RPCs it
  // makes, one per line.
  kj::StringPtr expected;
  // The container is running when the binding is made.
  bool running = false;
  // What it resolves to under capture_async_api_throws, under workerd_experimental and under
  // spec_compliant_property_attributes, if not `expected`.
  kj::StringPtr captureThrows = nullptr;
  kj::StringPtr experimental = nullptr;
  kj::StringPtr specCompliant = nullptr;
  // It looks at the shape of the prototype or calls exec() or an interceptOutbound*() method, which
  // only a `whole` binding shares.
  bool whole = false;
  // It calls methods that C++ has only under workerd_experimental, so it runs only then.
  bool experimentalOnly = false;
};

kj::StringPtr expectation(const Case& c, const Config& config) {
  if (config.captureThrows && c.captureThrows != nullptr) return c.captureThrows;
  if (config.workerdExperimental && c.experimental != nullptr) return c.experimental;
  if (config.specCompliant && c.specCompliant != nullptr) return c.specCompliant;
  return c.expected;
}

// Runs `c.operation` with the container `makeBinding` makes, in a request of `fixture`, and returns
// what its script resolves to, then the RPCs the container server got, one per line.
kj::String run(TestFixture& fixture, const Case& c, MakeBinding makeBinding, kj::StringPtr flags) {
  Recording recording(c.running, kj::str(flags));
  auto result =
      fixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<kj::String> {
    auto& js = env.js;
    auto function = KJ_ASSERT_NONNULL(jsg::NonModuleScript::compile(js, script(c.operation))
                                          .runAndReturn(js)
                                          .tryCast<jsg::JsFunction>());
    jsg::Dict<kj::String> images;
    images.fields =
        kj::arr(jsg::Dict<kj::String>::Field{kj::str("app"), kj::str("registry/app:1")});
    auto binding =
        makeBinding(js, rpc::Container::Client(kj::heap<RecordingContainerServer>(recording)),
            c.running, kj::mv(images));
    auto promise = function.callNoReceiver(js, binding);
    return env.context
        .awaitJs(js, js.toPromise(promise).then(js, [](jsg::Lock& js, jsg::Value value) {
      return jsg::JsValue(value.getHandle(js)).toString(js);
    })).then([](kj::String result) {
      // Lets the RPCs the script sent last arrive before the request ends and cancels them.
      return kj::evalLast([result = kj::mv(result)]() mutable { return kj::mv(result); });
    });
  });
  return kj::str(result, "\n--\n", escapeNonPrintable(kj::strArray(recording.calls, "\n")));
}

// Argument conversion and validation of each method, and `running` and `images`.
const Case ARGUMENT_CASES[] = {
  {.operation = R"js(async (c, call) => {
    await call("running", () => c.running);
    await call("images", () => c.images);
    const images = c.images;
    images.app = "changed";
    await call("images after a change", () => c.images);
    await call("same images", () => c.images === c.images);
  })js"_kj,
    .expected = R"txt(running returned false
images returned {"app":"registry/app:1"}
images after a change returned {"app":"registry/app:1"}
same images returned false
--
)txt"_kj},
  {.operation = R"js(async (c, call) => {
    await call("running", () => c.running);
  })js"_kj,
    .expected = R"txt(running returned true
--
monitor)txt"_kj,
    .running = true},
  {.operation = R"js(async (c, call) => {
    const proto = Object.getPrototypeOf(c);
    await call("names", () => Object.getOwnPropertyNames(proto));
    await call("tag", () => Object.prototype.toString.call(c));
    await call("lengths", () => Object.getOwnPropertyNames(proto)
        .filter((name) => !["running", "images", "constructor"].includes(name))
        .map((name) => `${name}:${proto[name].length}`));
    await call("methods", () => Object.getOwnPropertyNames(proto)
        .filter((name) => !["running", "images"].includes(name))
        .map((name) => {
          const d = Object.getOwnPropertyDescriptor(proto, name);
          return `${name}:${d.writable}/${d.enumerable}/${d.configurable}/${"prototype" in d.value}`;
        }));
    await call("running", () => {
      const d = Object.getOwnPropertyDescriptor(proto, "running");
      return [typeof d.get, d.set, d.enumerable, d.configurable, d.get.name, d.get.length,
          "prototype" in d.get];
    });
    await call("images", () => {
      const d = Object.getOwnPropertyDescriptor(proto, "images");
      return [typeof d.get, d.set, d.enumerable, d.configurable, d.get.name];
    });
    await call("constructor", () => {
      try {
        new proto.constructor();
        return "constructed";
      } catch (e) {
        return String(e);
      }
    });
    await call("own keys", () => Reflect.ownKeys(c));
    await call("structuredClone", () => structuredClone(c));
  })js"_kj,
    .expected =
        R"txt(names returned ["running","images","start","monitor","destroy","signal","getTcpPort","setInactivityTimeout","interceptOutboundHttp","interceptAllOutboundHttp","snapshotContainer","interceptOutboundHttps","exec","inspect","constructor"]
tag returned "[object Object]"
lengths returned ["start:0","monitor:0","destroy:0","signal:0","getTcpPort:0","setInactivityTimeout:0","interceptOutboundHttp:0","interceptAllOutboundHttp:0","snapshotContainer:0","interceptOutboundHttps:0","exec:0","inspect:0"]
methods returned ["start:true/true/true/false","monitor:true/true/true/false","destroy:true/true/true/false","signal:true/true/true/false","getTcpPort:true/true/true/false","setInactivityTimeout:true/true/true/false","interceptOutboundHttp:true/true/true/false","interceptAllOutboundHttp:true/true/true/false","snapshotContainer:true/true/true/false","interceptOutboundHttps:true/true/true/false","exec:true/true/true/false","inspect:true/true/true/false","constructor:true/false/true/true"]
running returned ["function",null,true,true,"",0,true]
images returned ["function",null,true,true,""]
constructor returned "TypeError: Illegal constructor"
own keys returned []
structuredClone threw DataCloneError: Could not serialize object of type "Container". This type does not support serialization.
--
)txt"_kj,
    .experimental =
        R"txt(names returned ["running","images","start","monitor","destroy","signal","getTcpPort","setInactivityTimeout","interceptOutboundHttp","interceptAllOutboundHttp","snapshotContainer","interceptOutboundHttps","exec","inspect","interceptOutboundTcp","snapshotDirectory","setLabels","constructor"]
tag returned "[object Object]"
lengths returned ["start:0","monitor:0","destroy:0","signal:0","getTcpPort:0","setInactivityTimeout:0","interceptOutboundHttp:0","interceptAllOutboundHttp:0","snapshotContainer:0","interceptOutboundHttps:0","exec:0","inspect:0","interceptOutboundTcp:0","snapshotDirectory:0","setLabels:0"]
methods returned ["start:true/true/true/false","monitor:true/true/true/false","destroy:true/true/true/false","signal:true/true/true/false","getTcpPort:true/true/true/false","setInactivityTimeout:true/true/true/false","interceptOutboundHttp:true/true/true/false","interceptAllOutboundHttp:true/true/true/false","snapshotContainer:true/true/true/false","interceptOutboundHttps:true/true/true/false","exec:true/true/true/false","inspect:true/true/true/false","interceptOutboundTcp:true/true/true/false","snapshotDirectory:true/true/true/false","setLabels:true/true/true/false","constructor:true/false/true/true"]
running returned ["function",null,true,true,"",0,true]
images returned ["function",null,true,true,""]
constructor returned "TypeError: Illegal constructor"
own keys returned []
structuredClone threw DataCloneError: Could not serialize object of type "Container". This type does not support serialization.
--
)txt"_kj,
    .specCompliant =
        R"txt(names returned ["running","images","start","monitor","destroy","signal","getTcpPort","setInactivityTimeout","interceptOutboundHttp","interceptAllOutboundHttp","snapshotContainer","interceptOutboundHttps","exec","inspect","constructor"]
tag returned "[object Object]"
lengths returned ["start:0","monitor:0","destroy:0","signal:1","getTcpPort:1","setInactivityTimeout:1","interceptOutboundHttp:2","interceptAllOutboundHttp:1","snapshotContainer:0","interceptOutboundHttps:2","exec:1","inspect:0"]
methods returned ["start:true/true/true/false","monitor:true/true/true/false","destroy:true/true/true/false","signal:true/true/true/false","getTcpPort:true/true/true/false","setInactivityTimeout:true/true/true/false","interceptOutboundHttp:true/true/true/false","interceptAllOutboundHttp:true/true/true/false","snapshotContainer:true/true/true/false","interceptOutboundHttps:true/true/true/false","exec:true/true/true/false","inspect:true/true/true/false","constructor:true/false/true/true"]
running returned ["function",null,true,true,"get running",0,true]
images returned ["function",null,true,true,"get images"]
constructor returned "TypeError: Illegal constructor"
own keys returned []
structuredClone threw DataCloneError: Could not serialize object of type "Container". This type does not support serialization.
--
)txt"_kj,
    .whole = true},
  // exec() and the interceptOutbound*() methods, while the container isn't running and while it is.
  {.operation = R"js(async (c, call) => {
    const proto = Object.getPrototypeOf(c);
    await call("exec, receiver", () => proto.exec.call({}, ["ls"]));
    await call("http, receiver", () => proto.interceptOutboundHttp.call({}, "1.2.3.4", 42));
    await call("not running, number", () => c.exec(42));
    await call("not running, empty", () => c.exec([]));
    await call("not running", () => c.exec(["ls"]));
    await call("none", () => c.exec());
    await call("http, none", () => c.interceptOutboundHttp());
    await call("http, number", () => c.interceptOutboundHttp("1.2.3.4", 42));
    await call("all http, number", () => c.interceptAllOutboundHttp(42));
    await call("https, number", () => c.interceptOutboundHttps("1.2.3.4", 42));
    c.start();
    await started();
    await call("running, empty", () => c.exec([]));
    await call("running, options", () => c.exec(["ls"], 42));
    await c.destroy();
    await call("destroyed", () => c.exec(["ls"]));
  })js"_kj,
    .expected =
        R"txt(exec, receiver threw TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.
http, receiver threw TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.
not running, number threw TypeError: Failed to execute 'exec' on 'Container': parameter 1 is not of type 'Array'.
not running, empty threw Error: exec() cannot be called on a container that is not running.
not running threw Error: exec() cannot be called on a container that is not running.
none threw TypeError: Failed to execute 'exec' on 'Container': parameter 1 is not of type 'Array'.
http, none threw TypeError: Failed to execute 'interceptOutboundHttp' on 'Container': parameter 1 is not of type 'string'.
http, number threw TypeError: Failed to execute 'interceptOutboundHttp' on 'Container': parameter 2 is not of type 'Fetcher'.
all http, number threw TypeError: Failed to execute 'interceptAllOutboundHttp' on 'Container': parameter 1 is not of type 'Fetcher'.
https, number threw TypeError: Failed to execute 'interceptOutboundHttps' on 'Container': parameter 2 is not of type 'Fetcher'.
running, empty threw TypeError: exec() requires a non-empty command array.
running, options threw TypeError: Failed to execute 'exec' on 'Container': parameter 2 is not of type 'ExecOptions'.
destroyed threw Error: exec() cannot be called on a container that is not running.
--
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor
inspect
destroy)txt"_kj,
    .captureThrows =
        R"txt(exec, receiver threw TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.
http, receiver threw TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.
not running, number rejected TypeError: Failed to execute 'exec' on 'Container': parameter 1 is not of type 'Array'.
not running, empty rejected Error: exec() cannot be called on a container that is not running.
not running rejected Error: exec() cannot be called on a container that is not running.
none rejected TypeError: Failed to execute 'exec' on 'Container': parameter 1 is not of type 'Array'.
http, none rejected TypeError: Failed to execute 'interceptOutboundHttp' on 'Container': parameter 1 is not of type 'string'.
http, number rejected TypeError: Failed to execute 'interceptOutboundHttp' on 'Container': parameter 2 is not of type 'Fetcher'.
all http, number rejected TypeError: Failed to execute 'interceptAllOutboundHttp' on 'Container': parameter 1 is not of type 'Fetcher'.
https, number rejected TypeError: Failed to execute 'interceptOutboundHttps' on 'Container': parameter 2 is not of type 'Fetcher'.
running, empty rejected TypeError: exec() requires a non-empty command array.
running, options rejected TypeError: Failed to execute 'exec' on 'Container': parameter 2 is not of type 'ExecOptions'.
destroyed rejected Error: exec() cannot be called on a container that is not running.
--
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor
inspect
destroy)txt"_kj,
    .whole = true},
  // A receiver that isn't a container.
  {.operation = R"js(async (c, call) => {
    const proto = Object.getPrototypeOf(c);
    await call("start", () => proto.start.call({}));
    await call("monitor", () => proto.monitor.call({}));
    await call("destroy", () => proto.destroy.call({}));
    await call("signal", () => proto.signal.call({}, 9));
    await call("getTcpPort", () => proto.getTcpPort.call({}, 80));
    await call("running", () => Reflect.get(proto, "running", {}));
    await call("images", () => Reflect.get(proto, "images", {}));
    await call("inspect", () => proto.inspect.call({}));
    await call("snapshotContainer", () => proto.snapshotContainer.call({}));
  })js"_kj,
    .expected =
        R"txt(start threw TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.
monitor threw TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.
destroy threw TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.
signal threw TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.
getTcpPort threw TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.
running threw TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.
images threw TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.
inspect threw TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.
snapshotContainer threw TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.
--
)txt"_kj},
  {.operation = R"js(async (c, call) => {
    await call("start", () => c.start());
    await call("running", () => c.running);
    await call("start again", () => c.start());
  })js"_kj,
    .expected = R"txt(start returned undefined
running returned true
start again threw Error: start() cannot be called on a container that is already running.
--
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor)txt"_kj},
  {.operation = R"js(async (c, call) => {
    await call("start", () => c.start({}));
  })js"_kj,
    .expected =
        R"txt(start threw Error: start() cannot be called on a container that is already running.
--
monitor)txt"_kj,
    .running = true},
  {.operation = R"js(async (c, call) => {
    await call("start", () => c.start(1));
    await call("start null", () => c.start(null));
    await call("running", () => c.running);
  })js"_kj,
    .expected =
        R"txt(start threw TypeError: Failed to execute 'start' on 'Container': parameter 1 is not of type 'StartupOptions'.
start null returned undefined
running returned true
--
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor)txt"_kj},
  // Each option, with a value of the type it takes.
  {.operation = R"js(async (c, call) => {
    await call("start", () => c.start({
      entrypoint: ["sh", "-c", "exit"],
      enableInternet: true,
      env: { A: "1", B: "two" },
      hardTimeout: 5000,
      image: "registry/app:2",
      instance: "standard-1",
      labels: { team: "x", tier: "" },
    }));
  })js"_kj,
    .expected = R"txt(start returned undefined
--
start(entrypoint = ["sh", "-c", "exit"], enableInternet = true, environmentVariables = ["A=1", "B=two"], hardTimeoutMs = 0, labels = [(name = "team", value = "x"), (name = "tier", value = "")], source = (image = "registry/app:2"), instance = (named = "standard-1"))
monitor)txt"_kj,
    .experimental = R"txt(start returned undefined
--
start(entrypoint = ["sh", "-c", "exit"], enableInternet = true, environmentVariables = ["A=1", "B=two"], hardTimeoutMs = 5000, labels = [(name = "team", value = "x"), (name = "tier", value = "")], source = (image = "registry/app:2"), instance = (named = "standard-1"))
monitor)txt"_kj},
  // The order the options are read in.
  {.operation = R"js(async (c, call) => {
    const reads = [];
    const options = new Proxy({ image: "img" }, {
      get(target, key) { reads.push(String(key)); return target[key]; },
      has(target, key) { reads.push(`has ${String(key)}`); return key in target; },
    });
    await call("start", () => c.start(options));
    await call("reads", () => reads);
  })js"_kj,
    .expected = R"txt(start returned undefined
reads returned ["entrypoint","enableInternet","env","hardTimeout","image","instance","labels","directorySnapshots","containerSnapshot"]
--
start(enableInternet = false, hardTimeoutMs = 0, source = (image = "img"))
monitor)txt"_kj},
  // Values that convert.
  {.operation = R"js(async (c, call) => {
    await call("start", () => c.start({ image: 1, enableInternet: 1, env: { A: 1 },
        entrypoint: [1, true] }));
  })js"_kj,
    .expected = R"txt(start returned undefined
--
start(entrypoint = ["1", "true"], enableInternet = true, environmentVariables = ["A=1"], hardTimeoutMs = 0, source = (image = "1"))
monitor)txt"_kj},
  {.operation = R"js(async (c, call) => {
    await call("entrypoint string", () => c.start({ entrypoint: "sh" }));
    await call("env array", () => c.start({ env: ["a"] }));
    await call("labels string", () => c.start({ labels: "a" }));
    await call("enableInternet string", () => c.start({ enableInternet: "no" }));
    await call("running", () => c.running);
  })js"_kj,
    .expected =
        R"txt(entrypoint string threw TypeError: Incorrect type for the 'entrypoint' field on 'StartupOptions': the provided value is not of type 'Array'.
env array threw TypeError: Incorrect type for the 'env' field on 'StartupOptions': the provided value is not of type 'object'.
labels string threw TypeError: Incorrect type for the 'labels' field on 'StartupOptions': the provided value is not of type 'object'.
enableInternet string returned undefined
running returned true
--
start(enableInternet = true, hardTimeoutMs = 0, source = ())
monitor)txt"_kj},
  {.operation = R"js(async (c, call) => {
    await call("image symbol", () => c.start({ image: Symbol() }));
    await call("env throws", () => c.start({ env: { get A() { throw new RangeError("env"); } } }));
  })js"_kj,
    .expected = R"txt(image symbol threw TypeError: Cannot convert a Symbol value to a string
env throws threw RangeError: env
--
)txt"_kj},
  // hardTimeout, which only workerd_experimental sends.
  {.operation = R"js(async (c, call) => {
    await call("fraction", () => c.start({ hardTimeout: 1.5 }));
    await call("running", () => c.running);
  })js"_kj,
    .expected = R"txt(fraction returned undefined
running returned true
--
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor)txt"_kj,
    .experimental = R"txt(fraction returned undefined
running returned true
--
start(enableInternet = false, hardTimeoutMs = 1, source = ())
monitor)txt"_kj},
  {.operation = R"js(async (c, call) => {
    await call("bigint", () => c.start({ hardTimeout: 10n }));
  })js"_kj,
    .expected = R"txt(bigint returned undefined
--
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor)txt"_kj,
    .experimental = R"txt(bigint returned undefined
--
start(enableInternet = false, hardTimeoutMs = 10, source = ())
monitor)txt"_kj},
  {.operation = R"js(async (c, call) => {
    await call("zero", () => c.start({ hardTimeout: 0 }));
  })js"_kj,
    .expected = R"txt(zero returned undefined
--
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor)txt"_kj,
    .experimental = R"txt(zero threw RangeError: Hard timeout must be greater than 0
--
)txt"_kj},
  {.operation = R"js(async (c, call) => {
    await call("negative", () => c.start({ hardTimeout: -1 }));
  })js"_kj,
    .expected = R"txt(negative returned undefined
--
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor)txt"_kj,
    .experimental = R"txt(negative threw RangeError: Hard timeout must be greater than 0
--
)txt"_kj},
  {.operation = R"js(async (c, call) => {
    await call("string", () => c.start({ hardTimeout: "7" }));
  })js"_kj,
    .expected = R"txt(string returned undefined
--
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor)txt"_kj,
    .experimental = R"txt(string returned undefined
--
start(enableInternet = false, hardTimeoutMs = 7, source = ())
monitor)txt"_kj},
  // env.
  {.operation = R"js(async (c, call) => {
    await call("=", () => c.start({ env: { "A=B": "x" } }));
    await call("name NUL", () => c.start({ env: { "A\0": "x" } }));
    await call("value NUL", () => c.start({ env: { A: "x\0" } }));
    await call("empty", () => c.start({ env: {} }));
  })js"_kj,
    .expected = R"txt(= threw Error: Environment variable names cannot contain '=': A=B
name NUL threw Error: Environment variable names cannot contain '\0': A\u{0}
value NUL threw Error: Environment variable values cannot contain '\0': A
empty returned undefined
--
start(enableInternet = false, environmentVariables = [], hardTimeoutMs = 0, source = ())
monitor)txt"_kj},
  // image and containerSnapshot.
  {.operation = R"js(async (c, call) => {
    await call("both", () => c.start({ image: "a", containerSnapshot: { id: "s" } }));
    await call("empty image", () => c.start({ image: "" }));
    await call("empty id", () => c.start({ containerSnapshot: { id: "" } }));
    await call("space", () => c.start({ image: "a b" }));
    await call("non-ASCII", () => c.start({ image: "caf\u00e9" }));
    await call("long", () => c.start({ image: "a".repeat(4097) }));
    await call("no id", () => c.start({ containerSnapshot: {} }));
    await call("undefined id", () => c.start({ containerSnapshot: { id: undefined } }));
    await call("running", () => c.running);
  })js"_kj,
    .expected = R"txt(both threw TypeError: `image` and `containerSnapshot` are mutually exclusive.
empty image threw TypeError: Container image reference cannot be empty.
empty id threw TypeError: Container snapshot ID cannot be empty.
space threw TypeError: Container image reference must contain only non-space printable ASCII characters.
non-ASCII threw TypeError: Container image reference must contain only non-space printable ASCII characters.
long threw TypeError: Container image reference cannot exceed 4096 bytes.
no id threw TypeError: Container snapshot ID is required.
undefined id threw TypeError: Container snapshot ID is required.
running returned false
--
)txt"_kj},
  {.operation = R"js(async (c, call) => {
    await call("longest", () => c.start({ image: "a".repeat(4096) }));
  })js"_kj,
    .expected = R"txt(longest returned undefined
--
start(enableInternet = false, hardTimeoutMs = 0, source = (image = "<4096 bytes>"))
monitor)txt"_kj},
  {.operation = R"js(async (c, call) => {
    await call("snapshot", () => c.start({ containerSnapshot: { id: "snap" } }));
  })js"_kj,
    .expected = R"txt(snapshot returned undefined
--
start(enableInternet = false, hardTimeoutMs = 0, source = (containerSnapshotId = "snap"))
monitor)txt"_kj},
  // instance.
  {.operation = R"js(async (c, call) => {
    await call("unknown", () => c.start({ instance: "huge" }));
    await call("zero vcpu", () => c.start({ instance: { vcpu: 0, memoryMib: 1, diskMb: 1 } }));
    await call("NaN vcpu", () => c.start({ instance: { vcpu: NaN, memoryMib: 1, diskMb: 1 } }));
    await call("fraction", () => c.start({ instance: { vcpu: 1, memoryMib: 1.5, diskMb: 1 } }));
    await call("negative", () => c.start({ instance: { vcpu: 1, memoryMib: 1, diskMb: -1 } }));
    await call("too big", () => c.start({ instance: { vcpu: 1, memoryMib: 2 ** 54, diskMb: 1 } }));
    await call("missing", () => c.start({ instance: { vcpu: 1 } }));
    await call("number", () => c.start({ instance: 4 }));
    await call("running", () => c.running);
  })js"_kj,
    .expected = R"txt(unknown threw TypeError: Invalid container instance type.
zero vcpu threw RangeError: Container resource vcpu must be a finite number greater than 0.
NaN vcpu threw RangeError: Container resource vcpu must be a finite number greater than 0.
fraction threw RangeError: Container resource memoryMib must be an integer.
negative threw RangeError: Container resource diskMb must be a finite number greater than 0.
too big threw RangeError: Container resource memoryMib exceeds Number.MAX_SAFE_INTEGER.
missing threw RangeError: Container resource memoryMib must be a finite number greater than 0.
number threw TypeError: Invalid container instance type.
running returned false
--
)txt"_kj},
  {.operation = R"js(async (c, call) => {
    await call("custom", () => c.start({ instance: { vcpu: 0.5, memoryMib: 512, diskMb: 2000 } }));
  })js"_kj,
    .expected = R"txt(custom returned undefined
--
start(enableInternet = false, hardTimeoutMs = 0, source = (), instance = (custom = (vcpu = 0.5, memoryMib = 512, diskMb = 2000)))
monitor)txt"_kj},
  // labels.
  {.operation = R"js(async (c, call) => {
    const many = Object.fromEntries([...Array(11).keys()].map((i) => [`k${i}`, "v"]));
    await call("too many", () => c.start({ labels: many }));
    await call("empty name", () => c.start({ labels: { "": "v" } }));
    await call("long name", () => c.start({ labels: { a: "v", ["n".repeat(17)]: "v" } }));
    await call("long value", () => c.start({ labels: { a: "v".repeat(65) } }));
    await call("control name", () => c.start({ labels: { "a\n": "v" } }));
    await call("control value", () => c.start({ labels: { a: "\t" } }));
    await call("running", () => c.running);
  })js"_kj,
    .expected = R"txt(too many threw Error: Cannot specify more than 10 container labels
empty name threw Error: Label names cannot be empty
long name threw Error: Label names cannot exceed 16 bytes (index 1)
long value threw Error: Label values cannot exceed 64 bytes (index 0)
control name threw Error: Label names cannot contain control characters (index 0)
control value threw Error: Label values cannot contain control characters (index 0)
running returned false
--
)txt"_kj},
  {.operation = R"js(async (c, call) => {
    const most = Object.fromEntries([...Array(10).keys()].map((i) => [`k${i}`, "v"]));
    await call("most", () => c.start({ labels: most }));
  })js"_kj,
    .expected = R"txt(most returned undefined
--
start(enableInternet = false, hardTimeoutMs = 0, labels = [(name = "k0", value = "v"), (name = "k1", value = "v"), (name = "k2", value = "v"), (name = "k3", value = "v"), (name = "k4", value = "v"), (name = "k5", value = "v"), (name = "k6", value = "v"), (name = "k7", value = "v"), (name = "k8", value = "v"), (name = "k9", value = "v")], source = ())
monitor)txt"_kj},
  // directorySnapshots.
  {.operation = R"js(async (c, call) => {
    await call("neither", () => c.start({ directorySnapshots: [{}] }));
    await call("root", () => c.start({ directorySnapshots: [{ mountPoint: "/" }] }));
    await call("relative", () => c.start({ directorySnapshots: [{ mountPoint: "data" }] }));
    await call("dot-dot", () => c.start({ directorySnapshots: [{ mountPoint: "/a/../.." }] }));
    await call("running", () => c.running);
  })js"_kj,
    .expected =
        R"txt(neither threw Error: Directory snapshot restore requires a mountPoint when no snapshot is given.
root threw Error: Directory snapshot cannot be restored to root directory.
relative threw TypeError: Directory snapshot restore path must be absolute. Got: data
dot-dot threw TypeError: Directory snapshot restore path contains invalid components: /a/../..
running returned false
--
)txt"_kj},
  {.operation = R"js(async (c, call) => {
    await call("start", () => c.start({ directorySnapshots: [
      { mountPoint: "/data" },
      { snapshot: { id: "d1", size: 1, dir: "/srv" } },
      { snapshot: { id: "d2", size: 1, dir: "/srv" }, mountPoint: "/mnt" },
    ] }));
  })js"_kj,
    .expected = R"txt(start returned undefined
--
start(enableInternet = false, hardTimeoutMs = 0, directorySnapshots = [(restorePath = "/data"), (snapshotId = "d1", restorePath = "/srv"), (snapshotId = "d2", restorePath = "/mnt")], source = ())
monitor)txt"_kj},
  // signal().
  {.operation = R"js(async (c, call) => {
    await call("not running", () => c.signal(9));
    c.start();
    await call("zero", () => c.signal(0));
    await call("65", () => c.signal(65));
    await call("none", () => c.signal());
    await call("string", () => c.signal("x"));
    await call("symbol", () => c.signal(Symbol()));
    await call("fraction", () => c.signal(10.9));
    await call("numeric string", () => c.signal("10"));
    await call("running", () => c.running);
  })js"_kj,
    .expected =
        R"txt(not running threw Error: signal() cannot be called on a container that is not running.
zero threw RangeError: Invalid signal number.
65 threw RangeError: Invalid signal number.
none threw TypeError: Failed to execute 'signal' on 'Container': parameter 1 is not of type 'integer'.
string threw RangeError: Invalid signal number.
symbol threw TypeError: Cannot convert a Symbol value to a number
fraction returned undefined
numeric string returned undefined
running returned true
--
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor
signal(signo = 10)
signal(signo = 10))txt"_kj},
  // setInactivityTimeout().
  {.operation = R"js(async (c, call) => {
    await call("zero", () => c.setInactivityTimeout(0));
    await call("negative", () => c.setInactivityTimeout(-5));
    await call("none", () => c.setInactivityTimeout());
    await call("bigint", () => c.setInactivityTimeout(7n));
    await call("string", () => c.setInactivityTimeout("8"));
    await call("fraction", () => c.setInactivityTimeout(1.9));
    await call("large", () => c.setInactivityTimeout(2 ** 40));
  })js"_kj,
    .expected =
        R"txt(zero threw TypeError: setInactivityTimeout() cannot be called with a durationMs <= 0
negative threw TypeError: setInactivityTimeout() cannot be called with a durationMs <= 0
none threw TypeError: Failed to execute 'setInactivityTimeout' on 'Container': parameter 1 is not of type 'bigint'.
bigint resolved undefined
string resolved undefined
fraction resolved undefined
large resolved undefined
--
setInactivityTimeout(durationMs = 7)
setInactivityTimeout(durationMs = 8)
setInactivityTimeout(durationMs = 1)
setInactivityTimeout(durationMs = 1099511627776))txt"_kj,
    .captureThrows =
        R"txt(zero rejected TypeError: setInactivityTimeout() cannot be called with a durationMs <= 0
negative rejected TypeError: setInactivityTimeout() cannot be called with a durationMs <= 0
none rejected TypeError: Failed to execute 'setInactivityTimeout' on 'Container': parameter 1 is not of type 'bigint'.
bigint resolved undefined
string resolved undefined
fraction resolved undefined
large resolved undefined
--
setInactivityTimeout(durationMs = 7)
setInactivityTimeout(durationMs = 8)
setInactivityTimeout(durationMs = 1)
setInactivityTimeout(durationMs = 1099511627776))txt"_kj},
  // getTcpPort().
  {.operation = R"js(async (c, call) => {
    await call("zero", () => c.getTcpPort(0));
    await call("65536", () => c.getTcpPort(65536));
    await call("negative", () => c.getTcpPort(-1));
    await call("none", () => c.getTcpPort());
    await call("string", () => c.getTcpPort("x"));
    await call("numeric string", () => c.getTcpPort("80"));
    await call("fraction", () => c.getTcpPort(80.5));
    await call("65535", () => c.getTcpPort(65535));
    await call("same", () => c.getTcpPort(80) === c.getTcpPort(80));
  })js"_kj,
    .expected = R"txt(zero threw TypeError: Invalid port number: 0
65536 threw TypeError: Invalid port number: 65536
negative threw TypeError: Invalid port number: -1
none threw TypeError: Failed to execute 'getTcpPort' on 'Container': parameter 1 is not of type 'integer'.
string threw TypeError: Invalid port number: 0
numeric string returned [object Fetcher]
fraction returned [object Fetcher]
65535 returned [object Fetcher]
same returned false
--
getTcpPort
getTcpPort)txt"_kj},
  // inspect(), and monitor() and destroy() of a container that isn't running.
  {.operation = R"js(async (c, call) => {
    await call("inspect", () => c.inspect());
    await call("monitor", () => c.monitor());
    await call("destroy", () => c.destroy());
    await call("destroy with a reason", () => c.destroy(new Error("why")));
    c.start({ image: "img", labels: { a: "b" } });
    await call("inspect running", () => c.inspect());
  })js"_kj,
    .expected = R"txt(inspect resolved null
monitor threw Error: monitor() cannot be called on a container that is not running.
destroy resolved undefined
destroy with a reason resolved undefined
inspect running resolved {"labels":{"a":"b"},"image":"img"}
--
inspect
start(enableInternet = false, hardTimeoutMs = 0, labels = [(name = "a", value = "b")], source = (image = "img"))
monitor
inspect)txt"_kj,
    .captureThrows = R"txt(inspect resolved null
monitor rejected Error: monitor() cannot be called on a container that is not running.
destroy resolved undefined
destroy with a reason resolved undefined
inspect running resolved {"labels":{"a":"b"},"image":"img"}
--
inspect
start(enableInternet = false, hardTimeoutMs = 0, labels = [(name = "a", value = "b")], source = (image = "img"))
monitor
inspect)txt"_kj},
  // snapshotContainer(), and the other methods' arguments against a container that isn't running.
  {.operation = R"js(async (c, call) => {
    await call("not running", () => c.snapshotContainer());
    await call("not running, number", () => c.snapshotContainer(1));
    c.start();
    await call("none", () => c.snapshotContainer());
    await call("named", () => c.snapshotContainer({ name: "s" }));
    await call("unnamed", () => c.snapshotContainer({}));
    await call("huge", () => c.snapshotContainer({ name: "huge" }));
    await call("number", () => c.snapshotContainer(1));
    await call("symbol name", () => c.snapshotContainer({ name: Symbol() }));
  })js"_kj,
    .expected =
        R"txt(not running threw Error: snapshotContainer() cannot be called on a container that is not running.
not running, number threw TypeError: Failed to execute 'snapshotContainer' on 'Container': parameter 1 is not of type 'SnapshotOptions'.
none resolved {"id":"container-1","size":42}
named resolved {"id":"container-1","size":42,"name":"s"}
unnamed resolved {"id":"container-1","size":42}
huge rejected RangeError: Snapshot size exceeds Number.MAX_SAFE_INTEGER
number threw TypeError: Failed to execute 'snapshotContainer' on 'Container': parameter 1 is not of type 'SnapshotOptions'.
symbol name threw TypeError: Cannot convert a Symbol value to a string
--
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor
snapshotContainer()
snapshotContainer(name = "s")
snapshotContainer()
snapshotContainer(name = "huge"))txt"_kj,
    .captureThrows =
        R"txt(not running rejected Error: snapshotContainer() cannot be called on a container that is not running.
not running, number rejected TypeError: Failed to execute 'snapshotContainer' on 'Container': parameter 1 is not of type 'SnapshotOptions'.
none resolved {"id":"container-1","size":42}
named resolved {"id":"container-1","size":42,"name":"s"}
unnamed resolved {"id":"container-1","size":42}
huge rejected RangeError: Snapshot size exceeds Number.MAX_SAFE_INTEGER
number rejected TypeError: Failed to execute 'snapshotContainer' on 'Container': parameter 1 is not of type 'SnapshotOptions'.
symbol name rejected TypeError: Cannot convert a Symbol value to a string
--
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor
snapshotContainer()
snapshotContainer(name = "s")
snapshotContainer()
snapshotContainer(name = "huge"))txt"_kj},
  // setLabels() and snapshotDirectory(), which only workerd_experimental exposes.
  {.operation = R"js(async (c, call) => {
    await call("setLabels not running", () => c.setLabels({ a: "b" }));
    await call("setLabels not running, number", () => c.setLabels(1));
    await call("snapshotDirectory not running", () => c.snapshotDirectory({ dir: "/x" }));
    await call("snapshotDirectory not running, none", () => c.snapshotDirectory());
    c.start({ labels: { a: "1" } });
    await call("setLabels", () => c.setLabels({ b: "2", c: "" }));
    await call("inspect", () => c.inspect());
    await call("setLabels empty", () => c.setLabels({}));
    await call("setLabels invalid", () => c.setLabels({ "": "x" }));
    await call("setLabels none", () => c.setLabels());
    await call("relative", () => c.snapshotDirectory({ dir: "data" }));
    await call("empty", () => c.snapshotDirectory({ dir: "" }));
    await call("no dir", () => c.snapshotDirectory({}));
    await call("named", () => c.snapshotDirectory({ dir: "/data", name: "n" }));
    await call("unnamed", () => c.snapshotDirectory({ dir: "/data" }));
    await call("huge", () => c.snapshotDirectory({ dir: "/data", name: "huge" }));
  })js"_kj,
    .expected =
        R"txt(setLabels not running threw Error: setLabels() cannot be called on a container that is not running.
setLabels not running, number threw TypeError: Failed to execute 'setLabels' on 'Container': parameter 1 is not of type 'object'.
snapshotDirectory not running threw Error: snapshotDirectory() cannot be called on a container that is not running.
snapshotDirectory not running, none threw TypeError: Failed to execute 'snapshotDirectory' on 'Container': parameter 1 is not of type 'DirectorySnapshotOptions'.
setLabels resolved undefined
inspect resolved {"labels":{"b":"2","c":""},"image":""}
setLabels empty resolved undefined
setLabels invalid threw Error: Label names cannot be empty
setLabels none threw TypeError: Failed to execute 'setLabels' on 'Container': parameter 1 is not of type 'object'.
relative threw TypeError: snapshotDirectory() requires an absolute directory path (starting with '/').
empty threw TypeError: snapshotDirectory() requires an absolute directory path (starting with '/').
no dir threw TypeError: snapshotDirectory() requires an absolute directory path (starting with '/').
named resolved {"id":"dir-1","size":42,"dir":"/data","name":"n"}
unnamed resolved {"id":"dir-1","size":42,"dir":"/data"}
huge rejected RangeError: Snapshot size exceeds Number.MAX_SAFE_INTEGER
--
start(enableInternet = false, hardTimeoutMs = 0, labels = [(name = "a", value = "1")], source = ())
monitor
setLabels(labels = [(name = "b", value = "2"), (name = "c", value = "")])
inspect
setLabels(labels = [])
snapshotDirectory(dir = "/data", name = "n")
snapshotDirectory(dir = "/data")
snapshotDirectory(dir = "/data", name = "huge"))txt"_kj,
    .experimentalOnly = true},
  // signal() numbers at and past the bounds, and how they convert.
  {.operation = R"js(async (c, call) => {
    await call("negative", () => c.signal(-1));
    await call("NaN", () => c.signal(NaN));
    await call("Infinity", () => c.signal(Infinity));
    await call("2^32 + 10", () => c.signal(2 ** 32 + 10));
    await call("hex string", () => c.signal("0x0a"));
    await call("64", () => c.signal(64));
    await call("running", () => c.running);
  })js"_kj,
    .expected = R"txt(negative threw RangeError: Invalid signal number.
NaN threw RangeError: Invalid signal number.
Infinity threw RangeError: Invalid signal number.
2^32 + 10 threw TypeError: Value out of range. Must be between -2147483648 and 2147483647 (inclusive).
hex string returned undefined
64 returned undefined
running returned true
--
monitor
signal(signo = 10)
signal(signo = 64))txt"_kj,
    .running = true},
  // setInactivityTimeout() values that convert oddly.
  {.operation = R"js(async (c, call) => {
    await call("NaN", () => c.setInactivityTimeout(NaN));
    await call("Infinity", () => c.setInactivityTimeout(Infinity));
    await call("negative zero", () => c.setInactivityTimeout(-0));
    await call("negative bigint", () => c.setInactivityTimeout(-1n));
    await call("2^63", () => c.setInactivityTimeout(2n ** 63n));
    await call("2^64 + 1", () => c.setInactivityTimeout(2n ** 64n + 1n));
    await call("true", () => c.setInactivityTimeout(true));
    await call("null", () => c.setInactivityTimeout(null));
  })js"_kj,
    .expected =
        R"txt(NaN threw TypeError: The value cannot be converted because it is not an integer.
Infinity threw TypeError: The value cannot be converted because it is not an integer.
negative zero threw TypeError: setInactivityTimeout() cannot be called with a durationMs <= 0
negative bigint threw TypeError: setInactivityTimeout() cannot be called with a durationMs <= 0
2^63 threw TypeError: The value cannot be converted because it would be truncated.
2^64 + 1 threw TypeError: The value cannot be converted because it would be truncated.
true resolved undefined
null threw TypeError: setInactivityTimeout() cannot be called with a durationMs <= 0
--
setInactivityTimeout(durationMs = 1))txt"_kj,
    .captureThrows =
        R"txt(NaN rejected TypeError: The value cannot be converted because it is not an integer.
Infinity rejected TypeError: The value cannot be converted because it is not an integer.
negative zero rejected TypeError: setInactivityTimeout() cannot be called with a durationMs <= 0
negative bigint rejected TypeError: setInactivityTimeout() cannot be called with a durationMs <= 0
2^63 rejected TypeError: The value cannot be converted because it would be truncated.
2^64 + 1 rejected TypeError: The value cannot be converted because it would be truncated.
true resolved undefined
null rejected TypeError: setInactivityTimeout() cannot be called with a durationMs <= 0
--
setInactivityTimeout(durationMs = 1))txt"_kj},
  // getTcpPort(): conversions, and which calls reuse a cached port. The container server fails
  // every getTcpPort() RPC, which marks a cached port failed once the failure arrives.
  {.operation = R"js(async (c, call, started) => {
    await call("one", () => c.getTcpPort(1));
    await call("2^16 + 80", () => c.getTcpPort(2 ** 16 + 80));
    await call("true", () => c.getTcpPort(true));
    await call("null", () => c.getTcpPort(null));
    await call("cache", () => {
      // No failure has arrived yet, so 1 is still cached, and 2, 3 and 5 fill the cache of 4.
      // The second 5 and 1 reuse cached ports; 6 isn't cached, so each call sends an RPC.
      for (const port of [2, 3, 5, 5, 1, 6, 6]) c.getTcpPort(port);
    });
    await started();
    await call("after the failure", () => c.getTcpPort(1));
  })js"_kj,
    .expected = R"txt(one returned [object Fetcher]
2^16 + 80 threw TypeError: Invalid port number: 65616
true returned [object Fetcher]
null threw TypeError: Invalid port number: 0
cache returned undefined
after the failure returned [object Fetcher]
--
getTcpPort
getTcpPort
getTcpPort
getTcpPort
getTcpPort
getTcpPort
inspect
getTcpPort)txt"_kj},
  // Options that convert to something else, or are ignored. An env value with a lone surrogate goes
  // out as its WTF-8 bytes, which aren't UTF-8, where an image with one is rejected. Pinned, not
  // endorsed.
  {.operation = R"js(async (c, call) => {
    await call("start", () => c.start({ entrypoint: [], env: { A: {}, B: "\uD800" },
        labels: { a: 1 }, bogus: 1, image: "a" }));
  })js"_kj,
    .expected = R"txt(start returned undefined
--
start(entrypoint = [], enableInternet = false, environmentVariables = ["A=[object Object]", "B=\xed\xa0\x80"], hardTimeoutMs = 0, labels = [(name = "a", value = "1")], source = (image = "a"))
monitor)txt"_kj},
  {.operation = R"js(async (c, call) => {
    await call("undefined", () => c.start(undefined));
  })js"_kj,
    .expected = R"txt(undefined returned undefined
--
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor)txt"_kj},
  // Images C++ rejects. A label with a lone surrogate goes out as WTF-8, as an env value does.
  // Pinned, not endorsed.
  {.operation = R"js(async (c, call) => {
    await call("tab", () => c.start({ image: "a\tb" }));
    await call("DEL", () => c.start({ image: "a\x7f" }));
    await call("lone surrogate", () => c.start({ image: "\uD800" }));
    await call("containerSnapshot number", () => c.start({ containerSnapshot: 1 }));
    await call("label lone surrogate", () => c.start({ labels: { a: "\uD800" } }));
    await call("running", () => c.running);
  })js"_kj,
    .expected =
        R"txt(tab threw TypeError: Container image reference must contain only non-space printable ASCII characters.
DEL threw TypeError: Container image reference must contain only non-space printable ASCII characters.
lone surrogate threw TypeError: Container image reference must contain only non-space printable ASCII characters.
containerSnapshot number threw TypeError: Incorrect type for the 'containerSnapshot' field on 'StartupOptions': the provided value is not of type 'SnapshotRestoreParams'.
label lone surrogate returned undefined
running returned true
--
start(enableInternet = false, hardTimeoutMs = 0, labels = [(name = "a", value = "\xed\xa0\x80")], source = ())
monitor)txt"_kj},
  {.operation = R"js(async (c, call) => {
    await call("containerSnapshot null", () => c.start({ containerSnapshot: null }));
  })js"_kj,
    .expected =
        R"txt(containerSnapshot null threw TypeError: Container snapshot ID is required.
--
)txt"_kj},
  // instance values at and past the bounds.
  {.operation = R"js(async (c, call) => {
    await call("vcpu string", () => c.start({ instance: { vcpu: "x", memoryMib: 1, diskMb: 1 } }));
    await call("2^53", () => c.start({ instance: { vcpu: 1, memoryMib: 2 ** 53, diskMb: 1 } }));
    await call("Infinity", () => c.start({ instance: { vcpu: 1, memoryMib: 1, diskMb: Infinity } }));
    await call("null", () => c.start({ instance: null }));
    await call("empty", () => c.start({ instance: "" }));
    await call("running", () => c.running);
  })js"_kj,
    .expected =
        R"txt(vcpu string threw RangeError: Container resource vcpu must be a finite number greater than 0.
2^53 threw RangeError: Container resource memoryMib exceeds Number.MAX_SAFE_INTEGER.
Infinity threw RangeError: Container resource diskMb must be a finite number greater than 0.
null threw TypeError: Cannot initialize StartResources with required members from an undefined or null value.
empty threw TypeError: Invalid container instance type.
running returned false
--
)txt"_kj},
  {.operation = R"js(async (c, call) => {
    await call("max safe", () => c.start({ instance: { vcpu: "2", memoryMib: 2 ** 53 - 1,
        diskMb: 1, gpu: 2 } }));
  })js"_kj,
    .expected = R"txt(max safe returned undefined
--
start(enableInternet = false, hardTimeoutMs = 0, source = (), instance = (custom = (vcpu = 2, memoryMib = 9007199254740991, diskMb = 1)))
monitor)txt"_kj},
  // directorySnapshots paths and entries C++ rejects; a rejected start() doesn't start the
  // container. "/." is the root; "/a/./b" is sent as "/a/b".
  {.operation = R"js(async (c, call) => {
    await call("dot", () => c.start({ directorySnapshots: [{ mountPoint: "/." }] }));
    await call("NUL", () => c.start({ directorySnapshots: [{ mountPoint: "/a\0b" }] }));
    await call("relative dir", () => c.start({ directorySnapshots: [
      { snapshot: { id: "d", size: 1, dir: "rel" } }] }));
    await call("number", () => c.start({ directorySnapshots: [1] }));
    await call("inner dot", () => c.start({ directorySnapshots: [{ mountPoint: "/a/./b" }] }));
    await call("running", () => c.running);
  })js"_kj,
    .expected =
        R"txt(dot threw Error: Directory snapshot cannot be restored to root directory.
NUL threw TypeError: Directory snapshot restore path contains invalid components: /a\u{0}b
relative dir threw TypeError: Directory snapshot restore path must be absolute. Got: rel
number threw TypeError: Incorrect type for array element 0: the provided value is not of type 'DirectorySnapshotRestoreParams'.
inner dot returned undefined
running returned true
--
start(enableInternet = false, hardTimeoutMs = 0, directorySnapshots = [(restorePath = "/a/b")], source = ())
monitor)txt"_kj},
  // A trailing slash and doubled slashes, which aren't sent, and a snapshot without a size.
  {.operation = R"js(async (c, call) => {
    await call("start", () => c.start({ directorySnapshots: [
      { mountPoint: "/data/" }, { mountPoint: "//a//b" }, { snapshot: { id: "d", dir: "/x" } },
    ] }));
  })js"_kj,
    .expected = R"txt(start returned undefined
--
start(enableInternet = false, hardTimeoutMs = 0, directorySnapshots = [(restorePath = "/data"), (restorePath = "/a/b"), (snapshotId = "d", restorePath = "/x")], source = ())
monitor)txt"_kj},
  {.operation = R"js(async (c, call) => {
    await call("empty", () => c.start({ directorySnapshots: [] }));
  })js"_kj,
    .expected = R"txt(empty returned undefined
--
start(enableInternet = false, hardTimeoutMs = 0, directorySnapshots = [], source = ())
monitor)txt"_kj},
  // An empty snapshot name, and monitor()'s promise identity.
  {.operation = R"js(async (c, call, started) => {
    c.start();
    await started();
    await call("empty name", () => c.snapshotContainer({ name: "" }));
    await call("same monitor", () => c.monitor() === c.monitor());
  })js"_kj,
    .expected = R"txt(empty name resolved {"id":"container-1","size":42}
same monitor returned false
--
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor
inspect
snapshotContainer(name = ""))txt"_kj},
  // exec() options it rejects before sending the exec() RPC.
  {.operation = R"js(async (c, call) => {
    await call("pty, stderr pipe", () => c.exec(["sh"], { pty: true, stderr: "pipe" }));
    await call("stdout", () => c.exec(["sh"], { stdout: "bogus" }));
    await call("stderr", () => c.exec(["sh"], { stderr: "bogus" }));
    await call("combined, stdout ignore", () =>
        c.exec(["sh"], { stderr: "combined", stdout: "ignore" }));
    await call("aborted", () => c.exec(["sh"], { signal: AbortSignal.abort() }));
    await call("cwd NUL", () => c.exec(["sh"], { cwd: "a\0" }));
    await call("user NUL", () => c.exec(["sh"], { user: "u\0" }));
    await call("env =", () => c.exec(["sh"], { env: { "A=B": "x" } }));
    await call("pty cols", () => c.exec(["sh"], { pty: { cols: 70000 } }));
  })js"_kj,
    .expected =
        R"txt(pty, stderr pipe threw TypeError: stderr must be "combined" when PTY is enabled.
stdout threw TypeError: Invalid stdout option: bogus
stderr threw TypeError: Invalid stderr option: bogus
combined, stdout ignore threw TypeError: stderr: "combined" requires stdout to be "pipe".
aborted threw AbortError: The operation was aborted
cwd NUL threw TypeError: cwd cannot contain '\0' characters.
user NUL threw TypeError: user cannot contain '\0' characters.
env = threw Error: Environment variable names cannot contain '=': A=B
pty cols threw TypeError: Value out of range. Must be less than or equal to 65535.
--
monitor)txt"_kj,
    .running = true,
    .captureThrows =
        R"txt(pty, stderr pipe rejected TypeError: stderr must be "combined" when PTY is enabled.
stdout rejected TypeError: Invalid stdout option: bogus
stderr rejected TypeError: Invalid stderr option: bogus
combined, stdout ignore rejected TypeError: stderr: "combined" requires stdout to be "pipe".
aborted rejected AbortError: The operation was aborted
cwd NUL rejected TypeError: cwd cannot contain '\0' characters.
user NUL rejected TypeError: user cannot contain '\0' characters.
env = rejected Error: Environment variable names cannot contain '=': A=B
pty cols rejected TypeError: Value out of range. Must be less than or equal to 65535.
--
monitor)txt"_kj,
    .whole = true},
  // exec() options it sends.
  {.operation = R"js(async (c, call) => {
    await call("default", () => c.exec(["ls"]));
    await call("ignore", () => c.exec(["ls"], { stdout: "ignore", stderr: "ignore" }));
    await call("combined", () => c.exec(["sh"], { stderr: "combined" }));
    await call("pty", () => c.exec(["sh"], { pty: true }));
    await call("pty size", () => c.exec(["sh"], { pty: { cols: 100, rows: 30 } }));
    await call("cwd, user, env", () => c.exec(["sh"], { cwd: "/tmp", user: "nobody",
        env: { A: "1" } }));
    await call("command converts", () => c.exec([1, true]));
  })js"_kj,
    .expected = R"txt(default resolved [object ExecProcess]
ignore resolved [object ExecProcess]
combined resolved [object ExecProcess]
pty resolved [object ExecProcess]
pty size resolved [object ExecProcess]
cwd, user, env resolved [object ExecProcess]
command converts resolved [object ExecProcess]
--
monitor
exec["ls"] (combinedOutput = false); stdoutWriter; stderrWriter
stdinWriter
exec["ls"] (combinedOutput = false)
stdinWriter
exec["sh"] (combinedOutput = true); stdoutWriter
stdinWriter
exec["sh"] (combinedOutput = true, pty = (cols = 0, rows = 0)); stdoutWriter
stdinWriter
exec["sh"] (combinedOutput = true, pty = (cols = 100, rows = 30)); stdoutWriter
stdinWriter
exec["sh"] (env = ["A=1"], workingDirectory = "/tmp", user = "nobody", combinedOutput = false); stdoutWriter; stderrWriter
stdinWriter
exec["1", "true"] (combinedOutput = false); stdoutWriter; stderrWriter
stdinWriter)txt"_kj,
    .running = true,
    .whole = true},
  // A stdin string other than "pipe" rejects, rather than throwing, and sends no exec() RPC.
  {.operation = R"js(async (c, call) => {
    await call("bogus", () => c.exec(["sh"], { stdin: "bogus" }));
    await call("number", () => c.exec(["sh"], { stdin: 42 }));
  })js"_kj,
    .expected = R"txt(bogus rejected TypeError: stdin must be a ReadableStream or the string "pipe".
number rejected TypeError: stdin must be a ReadableStream or the string "pipe".
--
monitor)txt"_kj,
    .running = true,
    .whole = true},
  // The process exec() resolves with.
  {.operation = R"js(async (c, call) => {
    const pty = await c.exec(["sh"], { pty: true });
    await call("pid", () => pty.pid);
    await call("isPty", () => pty.isPty);
    await call("streams", () => [pty.stdin === null, pty.stdout === null, pty.stderr === null]);
    await call("resize zero", () => pty.resize(0, 24));
    await call("resize too big", () => pty.resize(80, 70000));
    await call("resize", () => pty.resize(80, 24));
    await call("kill zero", () => pty.kill(0));
    await call("kill", () => pty.kill());
    await call("same exitCode", () => pty.exitCode === pty.exitCode);
    await call("exitCode", () => pty.exitCode);
    const plain = await c.exec(["ls"], { stdout: "ignore", stderr: "ignore" });
    await call("plain isPty", () => plain.isPty);
    await call("plain resize", () => plain.resize(80, 24));
    await call("plain kill", () => plain.kill(9));
  })js"_kj,
    .expected = R"txt(pid returned 7
isPty returned true
streams returned [false,false,false]
resize zero threw RangeError: PTY cols must be between 1 and 65535.
resize too big threw RangeError: PTY rows must be between 1 and 65535.
resize returned undefined
kill zero threw RangeError: Invalid signal number.
kill returned undefined
same exitCode returned true
exitCode resolved 3
plain isPty returned false
plain resize threw TypeError: resize() can only be called on a process that was started with a PTY.
plain kill returned undefined
--
monitor
exec["sh"] (combinedOutput = true, pty = (cols = 0, rows = 0)); stdoutWriter
stdinWriter
resize(cols = 80, rows = 24)
kill(signo = 15)
wait
exec["ls"] (combinedOutput = false)
stdinWriter
kill(signo = 9))txt"_kj,
    .running = true,
    .whole = true},
};

// How monitor(), destroy() and signal() settle against each other and against restarts.
const Case LIFECYCLE_CASES[] = {
  {.operation = R"js(async (c, call, started) => {
    c.start();
    await started();
    const monitored = call("monitor", () => c.monitor());
    await call("destroy", () => c.destroy());
    await call("running", () => c.running);
    await monitored;
  })js"_kj,
    .expected = R"txt(monitor resolved undefined
destroy resolved undefined
running returned false
--
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor
inspect
destroy)txt"_kj},
  {.operation = R"js(async (c, call, started) => {
    c.start();
    await started();
    const monitored = call("monitor", () => c.monitor());
    await call("destroy", () => c.destroy(new RangeError("bye")));
    await monitored;
    await call("monitor again", () => c.monitor());
  })js"_kj,
    .expected = R"txt(monitor rejected RangeError: bye
destroy resolved undefined
monitor again resolved undefined
--
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor
inspect
destroy)txt"_kj},
  {.operation = R"js(async (c, call, started) => {
    c.start();
    await started();
    const monitored = call("monitor", () => c.monitor());
    await call("signal", () => c.signal(9));
    await monitored;
    await call("running", () => c.running);
    await call("monitor again", () => c.monitor());
    await call("destroy", () => c.destroy());
  })js"_kj,
    .expected = R"txt(signal returned undefined
monitor rejected Error: Container exited with unexpected exit code: 137; exitCode: 137
running returned false
monitor again rejected Error: Container exited with unexpected exit code: 137; exitCode: 137
destroy resolved undefined
--
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor
inspect
signal(signo = 9))txt"_kj},
  {.operation = R"js(async (c, call, started) => {
    c.start();
    await started();
    await call("signal", () => c.signal(10));
    await call("inspect", () => c.inspect());
    await call("running", () => c.running);
    await call("destroy", () => c.destroy());
    await call("running", () => c.running);
  })js"_kj,
    .expected = R"txt(signal returned undefined
inspect resolved {"labels":{},"image":""}
running returned true
destroy resolved undefined
running returned false
--
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor
inspect
signal(signo = 10)
inspect
destroy)txt"_kj},
  // Running when made.
  {.operation = R"js(async (c, call, started) => {
    const monitored = call("monitor", () => c.monitor());
    await call("destroy", () => c.destroy());
    await monitored;
    await call("start", () => c.start());
    await started();
    await call("destroy", () => c.destroy());
  })js"_kj,
    .expected = R"txt(monitor resolved undefined
destroy resolved undefined
start returned undefined
destroy resolved undefined
--
monitor
destroy
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor
inspect
destroy)txt"_kj,
    .running = true},
  // The reason of a destroy() that comes first wins; a destroy() after it rejects nothing.
  {.operation = R"js(async (c, call, started) => {
    c.start();
    await started();
    const monitored = call("monitor", () => c.monitor());
    const first = call("first destroy", () => c.destroy(new Error("first")));
    const second = call("second destroy", () => c.destroy(new Error("second")));
    await Promise.all([monitored, first, second]);
  })js"_kj,
    .expected = R"txt(monitor rejected Error: first
first destroy resolved undefined
second destroy resolved undefined
--
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor
inspect
destroy
destroy)txt"_kj},
  // A destroy() reason no monitor() reported is dropped by a restart.
  {.operation = R"js(async (c, call, started) => {
    c.start();
    await started();
    await call("destroy", () => c.destroy(new Error("old")));
    c.start();
    await started();
    const monitored = call("monitor", () => c.monitor());
    await call("destroy", () => c.destroy());
    await monitored;
  })js"_kj,
    .expected = R"txt(destroy resolved undefined
monitor resolved undefined
destroy resolved undefined
--
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor
inspect
destroy
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor
inspect
destroy)txt"_kj},
  // A monitor() of an earlier run settles as that run did, without touching the current one.
  {.operation = R"js(async (c, call, started) => {
    c.start();
    await started();
    const old = call("old monitor", () => c.monitor());
    await call("destroy", () => c.destroy(new Error("old")));
    c.start({ image: "second" });
    await started();
    await old;
    await call("running", () => c.running);
    const current = call("current monitor", () => c.monitor());
    await call("signal", () => c.signal(15));
    await current;
  })js"_kj,
    .expected = R"txt(old monitor rejected Error: old
destroy resolved undefined
running returned true
signal returned undefined
current monitor rejected Error: Container exited with unexpected exit code: 143; exitCode: 143
--
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor
inspect
destroy
start(enableInternet = false, hardTimeoutMs = 0, source = (image = "second"))
monitor
inspect
signal(signo = 15))txt"_kj},
  // A monitor() RPC that fails.
  {.operation = R"js(async (c, call, started) => {
    c.start({ image: "monitor/fails" });
    await started();
    await call("monitor", () => c.monitor());
    await call("running", () => c.running);
    await call("monitor again", () => c.monitor());
    await call("destroy", () => c.destroy());
    await call("start", () => c.start());
    await started();
    await call("destroy", () => c.destroy());
  })js"_kj,
    .expected = R"txt(monitor rejected Error: monitor failed
running returned false
monitor again rejected Error: monitor failed
destroy resolved undefined
start returned undefined
destroy resolved undefined
--
start(enableInternet = false, hardTimeoutMs = 0, source = (image = "monitor/fails"))
monitor
inspect
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor
inspect
destroy)txt"_kj},
  // A destroy() in the turn of start() cancels the start() RPC, which hasn't arrived.
  {.operation = R"js(async (c, call) => {
    c.start({ image: "canceled" });
    const monitored = call("monitor", () => c.monitor());
    await call("destroy", () => c.destroy(new Error("canceled")));
    await call("running", () => c.running);
    await monitored;
  })js"_kj,
    .expected = R"txt(monitor rejected Error: canceled
destroy resolved undefined
running returned false
--
monitor
destroy)txt"_kj},
  // Two monitor() calls on one run.
  {.operation = R"js(async (c, call, started) => {
    c.start();
    await started();
    const first = call("first monitor", () => c.monitor());
    const second = call("second monitor", () => c.monitor());
    await call("signal", () => c.signal(2));
    await Promise.all([first, second]);
  })js"_kj,
    .expected = R"txt(signal returned undefined
first monitor rejected Error: Container exited with unexpected exit code: 130; exitCode: 130
second monitor rejected Error: Container exited with unexpected exit code: 130; exitCode: 130
--
start(enableInternet = false, hardTimeoutMs = 0, source = ())
monitor
inspect
signal(signo = 2))txt"_kj},
  // running stays true until the stop arrives, and signal() after it throws.
  {.operation = R"js(async (c, call) => {
    const monitored = call("monitor", () => c.monitor());
    await call("signal", () => c.signal(9));
    await call("running at once", () => c.running);
    await monitored;
    await call("running after", () => c.running);
    await call("signal after", () => c.signal(9));
  })js"_kj,
    .expected = R"txt(signal returned undefined
running at once returned true
monitor rejected Error: Container exited with unexpected exit code: 137; exitCode: 137
running after returned false
signal after threw Error: signal() cannot be called on a container that is not running.
--
monitor
signal(signo = 9))txt"_kj,
    .running = true},
};

void runCases(kj::ArrayPtr<const Case> cases) {
  for (auto& config: CONFIGS) {
    KJ_CONTEXT(config.name);
    Flags flags(config);
    auto expectedFlags = capnp::TextCodec().encode(flags.get());
    auto fixture = makeFixture(flags.get());
    for (auto& c: cases) {
      if (c.experimentalOnly && !config.workerdExperimental) continue;
      KJ_CONTEXT(c.operation);
      auto cpp = run(fixture, c, cppContainer, expectedFlags);
      KJ_EXPECT(cpp == expectation(c, config), cpp);
      for (auto& binding: kj::arrayPtr(BINDINGS).slice(1)) {
        if (c.whole && !binding.whole) continue;
        auto result = run(fixture, c, binding.make, expectedFlags);
        KJ_EXPECT(result == cpp, binding.name, result, cpp);
      }
    }
  }
}

KJ_TEST("ctx.container converts and checks arguments as the C++ Container does") {
  runCases(ARGUMENT_CASES);
}

KJ_TEST("ctx.container's monitor(), destroy() and signal() settle as the C++ Container's do") {
  runCases(LIFECYCLE_CASES);
}

}  // namespace
}  // namespace workerd::api
