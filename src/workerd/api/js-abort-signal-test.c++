// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The AbortSignal bridge (js-abort-signal.h) on both of its arms: the C++ AbortSignal, with or
// without the TypeScript EventTarget, and the TypeScript AbortSignal, under TS_ABORT_SIGNAL with
// TS_EVENT_TARGET. Each case runs the same code in all three modes. The RPC payload of a signal is
// the same in every mode, and each mode reads the others', so that machines on either side of the
// autogates exchange signals.

#include <workerd/api/js-abort-signal.h>
#include <workerd/api/per-isolate-bootstrap.h>
#include <workerd/api/worker-rpc.h>
#include <workerd/io/external-pusher.h>
#include <workerd/jsg/script.h>
#include <workerd/tests/test-fixture.h>

#include <capnp/capability.h>
#include <capnp/message.h>
#include <kj/encoding.h>
#include <kj/test.h>

namespace workerd::api {
namespace {

enum class Mode {
  // The C++ AbortSignal and EventTarget.
  CPP,
  // The C++ AbortSignal, which the TypeScript EventTarget adopts.
  TS_EVENT_TARGET_ONLY,
  // The TypeScript AbortSignal and EventTarget.
  TS
};

constexpr Mode MODES[] = {Mode::CPP, Mode::TS_EVENT_TARGET_ONLY, Mode::TS};

kj::StringPtr KJ_STRINGIFY(Mode mode) {
  switch (mode) {
    case Mode::CPP:
      return "C++"_kj;
    case Mode::TS_EVENT_TARGET_ONLY:
      return "TS_EVENT_TARGET only"_kj;
    case Mode::TS:
      return "TypeScript"_kj;
  }
  KJ_UNREACHABLE;
}

// Runs `callback`, which takes the environment and returns void or a promise, in an IoContext of a
// new fixture in `mode`, with AbortSignal RPC enabled. Autogates are process-wide, so a test has
// one fixture at a time.
template <typename Callback>
void inMode(Mode mode, Callback&& callback) {
  KJ_CONTEXT(mode);
  // The fixture copies the flags as it is constructed.
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setAbortSignalRpc(true);
  TestFixture::SetupParams params{.featureFlags = flags.asReader()};
  switch (mode) {
    case Mode::CPP:
      params.excludedFromAllAutogates =
          kj::arr(util::AutogateKey::TS_EVENT_TARGET, util::AutogateKey::TS_ABORT_SIGNAL);
      break;
    case Mode::TS_EVENT_TARGET_ONLY:
      params.autogateKeys = kj::arr(util::AutogateKey::TS_EVENT_TARGET);
      params.excludedFromAllAutogates = kj::arr(util::AutogateKey::TS_ABORT_SIGNAL);
      break;
    case Mode::TS:
      params.autogateKeys =
          kj::arr(util::AutogateKey::TS_EVENT_TARGET, util::AutogateKey::TS_ABORT_SIGNAL);
      break;
  }
  TestFixture fixture(kj::mv(params));
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    KJ_ASSERT(JsAbortSignal::usesTypeScript() == (mode == Mode::TS));
    return callback(env);
  });
}

// Runs `callback` in each mode.
template <typename Callback>
void inEachMode(Callback&& callback) {
  for (auto mode: MODES) {
    inMode(mode, [&](const TestFixture::Environment& env) { return callback(env, mode); });
  }
}

// Calls `code`, a function expression, with `arg`.
jsg::JsValue callScript(jsg::Lock& js, kj::StringPtr code, jsg::JsValue arg) {
  auto fn = KJ_ASSERT_NONNULL(jsg::NonModuleScript::compile(js, code, "js-abort-signal-test.js"_kj)
                                  .runAndReturn(js)
                                  .tryCast<jsg::JsFunction>());
  return fn.call(js, js.undefined(), arg);
}

bool callScriptToBool(jsg::Lock& js, kj::StringPtr code, jsg::JsValue arg) {
  return callScript(js, code, arg).isTrue();
}

// Aborts `signal` with `reason`.
void abortWith(jsg::Lock& js, JsAbortSignal& signal, jsg::JsValue reason) {
  signal.triggerAbort(js, kj::OneOf<kj::Exception, jsg::JsValue>(reason));
}

// The value that `signal.throwIfAborted()` throws, or kj::none if it throws nothing.
kj::Maybe<jsg::JsValue> thrownByThrowIfAborted(jsg::Lock& js, JsAbortSignal& signal) {
  kj::Maybe<jsg::JsValue> thrown;
  js.tryCatch([&]() { signal.throwIfAborted(js); },
      [&](jsg::Value exception) { thrown = jsg::JsValue(exception.getHandle(js)); });
  return thrown;
}

KJ_TEST("the TypeScript AbortSignal's table is frozen and inherits nothing") {
  inMode(Mode::TS, [](const TestFixture::Environment& env) {
    auto& js = env.js;
    auto table = KJ_ASSERT_NONNULL(tryGetBootstrapExport(js, "abort/cpp_exports"_kj));
    KJ_EXPECT(callScriptToBool(js,
        "(table) => { const prototype = Object.getPrototypeOf(table); "
        "return Object.isFrozen(table) && Reflect.ownKeys(prototype).length === 0 && "
        "Object.getPrototypeOf(prototype) === null; }"_kj,
        table));
  });
}

KJ_TEST("a new signal has not aborted") {
  inEachMode([](const TestFixture::Environment& env, Mode mode) {
    auto& js = env.js;
    auto signal = JsAbortSignal::create(js);
    KJ_EXPECT(!signal.getAborted(js));
    KJ_EXPECT(signal.getReason(js).isUndefined());
    KJ_EXPECT(!signal.getNeverAborts(js));
    KJ_EXPECT(!signal.isIgnoredForSubrequests(js));
    KJ_EXPECT(thrownByThrowIfAborted(js, signal) == kj::none);

    auto handle = signal.getHandle(js);
    KJ_EXPECT(callScriptToBool(js,
        "(s) => s instanceof AbortSignal && s instanceof EventTarget && !s.aborted && "
        "s.reason === undefined"_kj,
        handle));
    KJ_EXPECT((JsAbortSignal::tryUnwrapTypeScript(js, handle) != kj::none) == (mode == Mode::TS));

    KJ_EXPECT(JsAbortSignal::create(js, JsAbortSignal::Flag::NEVER_ABORTS).getNeverAborts(js));
    KJ_EXPECT(JsAbortSignal::create(js, JsAbortSignal::Flag::IGNORE_FOR_SUBREQUESTS)
                  .isIgnoredForSubrequests(js));
  });
}

KJ_TEST("triggerAbort() records the first reason") {
  inEachMode([](const TestFixture::Environment& env, Mode) {
    auto& js = env.js;
    auto signal = JsAbortSignal::create(js);
    auto reason = js.str("first"_kj);
    abortWith(js, signal, reason);
    abortWith(js, signal, js.str("second"_kj));

    KJ_EXPECT(signal.getAborted(js));
    KJ_EXPECT(signal.getReason(js).strictEquals(reason));
    KJ_EXPECT(KJ_ASSERT_NONNULL(thrownByThrowIfAborted(js, signal)).strictEquals(reason));
    KJ_EXPECT(
        callScriptToBool(js, "(s) => s.aborted && s.reason === 'first'"_kj, signal.getHandle(js)));
  });
}

KJ_TEST("triggerAbort() without a reason aborts with an AbortError") {
  inEachMode([](const TestFixture::Environment& env, Mode) {
    auto& js = env.js;
    auto signal = JsAbortSignal::create(js);
    signal.triggerAbort(js, kj::none);
    KJ_EXPECT(signal.getAborted(js));
    KJ_EXPECT(callScriptToBool(js,
        "(r) => r instanceof DOMException && r.name === 'AbortError' && "
        "r.message === 'The operation was aborted'"_kj,
        signal.getReason(js)));
  });
}

KJ_TEST("an exception reason is an error to JavaScript, and itself to native consumers") {
  inEachMode([](const TestFixture::Environment& env, Mode) {
    auto& js = env.js;
    auto signal = JsAbortSignal::create(js);
    kj::Maybe<kj::String> seen;
    auto registration = signal.addAbortAction(js, [&](jsg::Lock&, const kj::Exception& exception) {
      seen = kj::str(exception.getDescription());
    });
    signal.triggerAbort(
        js, kj::OneOf<kj::Exception, jsg::JsValue>(JSG_KJ_EXCEPTION(FAILED, TypeError, "boom")));

    KJ_EXPECT(KJ_ASSERT_NONNULL(seen) == "jsg.TypeError: boom");
    KJ_EXPECT(callScriptToBool(
        js, "(r) => r instanceof TypeError && r.message === 'boom'"_kj, signal.getReason(js)));
  });
}

// Without spec_compliant_dispatch_exceptions, an 'abort' listener's exception propagates out of
// triggerAbort(). The abort has taken place by then, so native consumers that come later still see
// the exception it was given.
KJ_TEST("an exception reason stays when an abort listener throws") {
  inEachMode([](const TestFixture::Environment& env, Mode) -> kj::Promise<void> {
    auto& js = env.js;
    auto signal = JsAbortSignal::create(js);
    callScript(js, "(s) => s.addEventListener('abort', () => { throw new Error('listener'); })"_kj,
        signal.getHandle(js));
    kj::Maybe<jsg::JsValue> thrown;
    js.tryCatch([&]() {
      signal.triggerAbort(
          js, kj::OneOf<kj::Exception, jsg::JsValue>(JSG_KJ_EXCEPTION(FAILED, TypeError, "boom")));
    }, [&](jsg::Value exception) { thrown = jsg::JsValue(exception.getHandle(js)); });

    KJ_EXPECT(callScriptToBool(
        js, "(e) => e instanceof Error && e.message === 'listener'"_kj, KJ_ASSERT_NONNULL(thrown)));
    KJ_EXPECT(signal.getAborted(js));
    return signal.wrap(js, kj::Promise<void>(kj::NEVER_DONE)).then([]() {
      KJ_FAIL_EXPECT("the wrapped promise resolved");
    }, [](kj::Exception&& exception) {
      KJ_EXPECT(exception.getDescription() == "jsg.TypeError: boom", exception);
    });
  });
}

KJ_TEST("abort actions run once, unless their registration was dropped") {
  inEachMode([](const TestFixture::Environment& env, Mode) {
    auto& js = env.js;
    auto signal = JsAbortSignal::create(js);
    kj::Vector<kj::String> seen;
    auto kept = signal.addAbortAction(js, [&](jsg::Lock&, const kj::Exception& exception) {
      seen.add(kj::str(exception.getDescription()));
    });
    signal.addAbortAction(
        js, [&](jsg::Lock&, const kj::Exception&) { seen.add(kj::str("dropped")); });
    abortWith(js, signal, js.str("why"_kj));
    abortWith(js, signal, js.str("again"_kj));

    KJ_ASSERT(seen.size() == 1, seen);
    KJ_EXPECT(seen[0] == "jsg.Error: why", seen[0]);
  });
}

KJ_TEST("native consumers see the default exception of an abort without a reason") {
  inEachMode([](const TestFixture::Environment& env, Mode) -> kj::Promise<void> {
    auto& js = env.js;
    auto checkDefault = [](const kj::Exception& exception) {
      KJ_EXPECT(exception.getType() == kj::Exception::Type::DISCONNECTED, exception);
      KJ_EXPECT(
          exception.getDescription() == "jsg.DOMException(AbortError): The operation was aborted",
          exception);
    };
    auto signalOf = [&](kj::StringPtr code, jsg::JsValue arg) {
      return KJ_ASSERT_NONNULL(JsAbortSignal::tryUnwrap(js, callScript(js, code, arg)));
    };

    // Consumers registered before the abort, on a signal, on a signal dependent on it, and on a
    // signal that the runtime aborts.
    auto controller = callScript(js, "() => new AbortController()"_kj, js.undefined());
    auto signal = signalOf("(c) => c.signal"_kj, controller);
    auto dependent = signalOf("(s) => AbortSignal.any([s])"_kj, signal.getHandle(js));
    auto native = JsAbortSignal::create(js);
    uint seen = 0;
    auto action = [&](jsg::Lock&, const kj::Exception& exception) {
      checkDefault(exception);
      ++seen;
    };
    auto registrations = kj::arr(signal.addAbortAction(js, action),
        dependent.addAbortAction(js, action), native.addAbortAction(js, action));
    callScript(js, "(c) => c.abort()"_kj, controller);
    native.triggerAbort(js, kj::none);
    KJ_EXPECT(seen == 3, seen);

    // Consumers that come after the abort, including of signals that never needed a handle.
    auto aborted = signalOf("() => AbortSignal.abort()"_kj, js.undefined());
    auto adopted = signalOf("() => AbortSignal.any([AbortSignal.abort()])"_kj, js.undefined());
    auto promises = kj::heapArrayBuilder<kj::Promise<void>>(3);
    for (auto s: {&aborted, &adopted, &signal}) {
      promises.add(s->wrap(js, kj::Promise<void>(kj::NEVER_DONE)).then([]() {
        KJ_FAIL_EXPECT("the wrapped promise resolved");
      }, [checkDefault](kj::Exception&& exception) { checkDefault(exception); }));
    }
    return kj::joinPromises(promises.finish());
  });
}

KJ_TEST("wrap() cancels the promise with the exception from the reason") {
  inEachMode([](const TestFixture::Environment& env, Mode) -> kj::Promise<void> {
    auto& js = env.js;
    auto signal = JsAbortSignal::create(js);
    auto wrapped = signal.wrap(js, kj::Promise<void>(kj::NEVER_DONE));
    abortWith(js, signal, js.str("why"_kj));
    return wrapped.then(
        []() { KJ_FAIL_EXPECT("the wrapped promise resolved"); }, [](kj::Exception&& exception) {
      KJ_EXPECT(exception.getDescription() == "jsg.Error: why", exception);
    });
  });
}

KJ_TEST("tryUnwrap() finds the signal that a value is or inherits from") {
  inEachMode([](const TestFixture::Environment& env, Mode mode) {
    auto& js = env.js;
    auto signal = JsAbortSignal::create(js);
    auto handle = signal.getHandle(js);
    auto unwrapsToSignal = [&](kj::StringPtr code) {
      auto value = callScript(js, code, handle);
      KJ_IF_SOME(found, JsAbortSignal::tryUnwrap(js, value)) {
        return found.getHandle(js).strictEquals(handle);
      }
      return false;
    };
    auto unwrapsToNothing = [&](kj::StringPtr code) {
      return JsAbortSignal::tryUnwrap(js, callScript(js, code, handle)) == kj::none;
    };

    KJ_EXPECT(unwrapsToSignal("(s) => s"_kj));
    KJ_EXPECT(unwrapsToSignal("(s) => Object.create(Object.create(s))"_kj));
    // JSG stops looking at a proxy, which is not a wrapper object.
    KJ_EXPECT(unwrapsToNothing("(s) => new Proxy(s, {})"_kj));
    KJ_EXPECT(unwrapsToNothing("(s) => Object.create(new Proxy(s, {}))"_kj));
    KJ_EXPECT(unwrapsToNothing("(s) => ({ aborted: false, reason: undefined })"_kj));
    KJ_EXPECT(unwrapsToNothing("(s) => 'signal'"_kj));
    KJ_EXPECT(unwrapsToNothing("(s) => new AbortController()"_kj));

    // RPC serialization recognizes only a TypeScript signal itself.
    auto inheriting = callScript(js, "(s) => Object.create(s)"_kj, handle);
    KJ_EXPECT(JsAbortSignal::tryUnwrapTypeScript(js, inheriting) == kj::none);
    KJ_EXPECT((JsAbortSignal::tryUnwrapTypeScript(js, handle) != kj::none) == (mode == Mode::TS));
  });
}

KJ_TEST("addRef() and getWeakRef() reach the same signal") {
  inEachMode([](const TestFixture::Environment& env, Mode) {
    auto& js = env.js;
    auto signal = JsAbortSignal::create(js);
    auto handle = signal.getHandle(js);
    KJ_EXPECT(signal.addRef(js).getHandle(js).strictEquals(handle));
    auto weak = signal.getWeakRef(js);
    KJ_EXPECT(KJ_ASSERT_NONNULL(weak.tryAddRef(js)).getHandle(js).strictEquals(handle));
  });
}

// The RPC payload of `signal`, written as a JS RPC call writes an argument: through the whole
// serializer, so that it includes the framing that each implementation writes for the class. The
// externals, for a live signal, are dropped here.
kj::Array<kj::byte> serializeForRpc(const TestFixture::Environment& env, JsAbortSignal& signal) {
  capnp::MallocMessageBuilder message;
  capnp::BuilderCapabilityTable caps;
  auto value = caps.imbue(message.initRoot<rpc::JsValue>());
  rpc::JsValue::ExternalPusher::Client pusher = env.context.getExternalPusher();
  RpcSerializerExternalHandler handler(
      RpcSerializerExternalHandler::TRANSFER, kj::mv(pusher), kj::none);
  jsg::Serializer serializer(env.js, {.externalHandler = handler});
  serializer.write(env.js, signal.getHandle(env.js));
  auto bytes = serializer.release().data;
  value.adoptExternals(handler.build(capnp::Orphanage::getForMessageContaining(value)));
  return kj::mv(bytes);
}

// Reads a payload that carries no externals, as a JS RPC call reads an argument.
JsAbortSignal deserializeForRpc(
    const TestFixture::Environment& env, kj::ArrayPtr<const kj::byte> bytes) {
  capnp::MallocMessageBuilder message;
  auto value = message.initRoot<rpc::JsValue>();
  value.setV8Serialized(bytes);
  auto reader = value.asReader();
  RpcStubDisposalGroup disposalGroup;
  RpcDeserializerExternalHandler handler(reader.getExternals(), disposalGroup, kj::none);
  jsg::Deserializer deserializer(env.js, reader.getV8Serialized(), kj::none, kj::none,
      jsg::Deserializer::Options{.externalHandler = handler});
  return KJ_ASSERT_NONNULL(JsAbortSignal::tryUnwrap(env.js, deserializer.readValue(env.js)));
}

JsAbortSignal abortedWith(jsg::Lock& js, jsg::JsValue reason) {
  auto signal = JsAbortSignal::create(js);
  abortWith(js, signal, reason);
  return signal;
}

// A signal whose RPC payload is compared across modes, and what a mode that reads the payload
// finds: whether the signal has aborted, and a function expression that is true of its reason.
struct PayloadCase {
  kj::StringPtr what;
  JsAbortSignal (*make)(jsg::Lock& js);
  bool aborted;
  kj::StringPtr reasonIs;
  // False for a payload that refers to an external, which only the sender's process resolves.
  bool readBack = true;
  // Whether the signal read back is ignored for subrequests.
  bool ignoredForSubrequests = false;
};

const PayloadCase PAYLOAD_CASES[] = {
  {
    .what = "a string reason"_kj,
    .make = [](jsg::Lock& js) { return abortedWith(js, js.str("done"_kj)); },
    .aborted = true,
    .reasonIs = "(r) => r === 'done'"_kj,
  },
  {
    .what = "an undefined reason"_kj,
    .make = [](jsg::Lock& js) { return abortedWith(js, js.undefined()); },
    .aborted = true,
    .reasonIs = "(r) => r === undefined"_kj,
  },
  {
    .what = "an object reason"_kj,
    .make =
        [](jsg::Lock& js) {
  auto reason = js.obj();
  reason.set(js, "code"_kj, js.num(42));
  return abortedWith(js, reason);
},
    .aborted = true,
    .reasonIs = "(r) => r.code === 42"_kj,
  },
  {
    .what = "the default reason"_kj,
    .make =
        [](jsg::Lock& js) {
  auto signal = JsAbortSignal::create(js);
  signal.triggerAbort(js, kj::none);
  return signal;
},
    .aborted = true,
    .reasonIs = "(r) => r instanceof DOMException && r.name === 'AbortError' && "
                "r.message === 'The operation was aborted'"_kj,
  },
  // An aborted signal is read with the default flag, whatever the sender's.
  {
    .what = "an aborted signal that is ignored for subrequests"_kj,
    .make =
        [](jsg::Lock& js) {
  auto signal = JsAbortSignal::create(js, JsAbortSignal::Flag::IGNORE_FOR_SUBREQUESTS);
  signal.triggerAbort(js, kj::none);
  return signal;
},
    .aborted = true,
    .reasonIs = "(r) => r instanceof DOMException && r.name === 'AbortError'"_kj,
  },
  {
    .what = "a signal that never aborts"_kj,
    .make =
        [](jsg::Lock& js) { return JsAbortSignal::create(js, JsAbortSignal::Flag::NEVER_ABORTS); },
    .aborted = false,
    .reasonIs = "(r) => r === undefined"_kj,
  },
  // The payload refers to the external through which the sender aborts the clone.
  // abortsignal-rpc-test and its TypeScript cell send live signals.
  {
    .what = "a live signal"_kj,
    .make = [](jsg::Lock& js) { return JsAbortSignal::create(js); },
    .aborted = false,
    .reasonIs = "(r) => r === undefined"_kj,
    .readBack = false,
  },
};

KJ_TEST("a signal has the same RPC payload in every mode, and each mode reads the others'") {
  // payloads[mode][case]. Each mode writes every case in one fixture, as fixtures are slow to
  // make.
  kj::Vector<kj::Array<kj::Array<kj::byte>>> payloads;
  for (auto mode: MODES) {
    inMode(mode, [&](const TestFixture::Environment& env) {
      payloads.add(KJ_MAP(c, PAYLOAD_CASES) {
        auto signal = c.make(env.js);
        return serializeForRpc(env, signal);
      });
    });
  }
  for (auto c: kj::indices(PAYLOAD_CASES)) {
    for (auto mode: kj::indices(MODES)) {
      auto& payload = payloads[mode][c];
      auto& expected = payloads[0][c];
      KJ_EXPECT(payload == expected, PAYLOAD_CASES[c].what, MODES[mode], kj::encodeHex(payload),
          kj::encodeHex(expected));
    }
  }

  for (auto reader: MODES) {
    inMode(reader, [&](const TestFixture::Environment& env) {
      auto& js = env.js;
      for (auto writer: kj::indices(MODES)) {
        for (auto c: kj::indices(PAYLOAD_CASES)) {
          auto& expected = PAYLOAD_CASES[c];
          if (!expected.readBack) continue;
          KJ_CONTEXT(expected.what, "written", MODES[writer]);
          auto signal = deserializeForRpc(env, payloads[writer][c]);
          auto isTypeScript =
              JsAbortSignal::tryUnwrapTypeScript(js, signal.getHandle(js)) != kj::none;
          KJ_EXPECT(isTypeScript == (reader == Mode::TS));
          KJ_EXPECT(signal.getAborted(js) == expected.aborted);
          KJ_EXPECT(signal.getNeverAborts(js) == !expected.aborted);
          KJ_EXPECT(callScriptToBool(js, expected.reasonIs, signal.getReason(js)));
          KJ_EXPECT(signal.isIgnoredForSubrequests(js) == expected.ignoredForSubrequests);
        }
      }
    });
  }
}

KJ_TEST("no mode reads a signal whose flag is out of range") {
  // Two payloads that differ only in the flag: NONE (0) and IGNORE_FOR_SUBREQUESTS (2).
  kj::Array<kj::byte> none;
  kj::Array<kj::byte> ignored;
  inMode(Mode::CPP, [&](const TestFixture::Environment& env) {
    auto& js = env.js;
    auto plain = JsAbortSignal::create(js);
    plain.triggerAbort(js, kj::none);
    none = serializeForRpc(env, plain);
    auto marked = JsAbortSignal::create(js, JsAbortSignal::Flag::IGNORE_FOR_SUBREQUESTS);
    marked.triggerAbort(js, kj::none);
    ignored = serializeForRpc(env, marked);
  });
  KJ_ASSERT(none.size() == ignored.size());
  kj::Maybe<size_t> flagAt;
  for (auto i: kj::indices(none)) {
    if (none[i] != ignored[i]) {
      KJ_ASSERT(flagAt == kj::none, "the payloads differ in more than the flag");
      flagAt = i;
    }
  }
  auto at = KJ_ASSERT_NONNULL(flagAt);
  KJ_ASSERT(none[at] == 0 && ignored[at] == 2);
  auto outOfRange = kj::heapArray(none.asPtr());
  outOfRange[at] = 3;

  for (auto reader: MODES) {
    inMode(reader, [&](const TestFixture::Environment& env) {
      KJ_CONTEXT(reader);
      auto& js = env.js;
      bool threw = false;
      KJ_EXPECT_LOG(ERROR, "bad AbortSignal flag in serialized data");
      js.tryCatch([&]() { deserializeForRpc(env, outOfRange); }, [&](jsg::Value) { threw = true; });
      KJ_EXPECT(threw);
    });
  }
}

}  // namespace
}  // namespace workerd::api
