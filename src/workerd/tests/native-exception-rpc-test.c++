// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
// https://opensource.org/licenses/Apache-2.0

#include "test-fixture.h"

#include <workerd/api/native-exception.h>
#include <workerd/api/worker-rpc.h>
#include <workerd/jsg/exception.h>
#include <workerd/jsg/module-identifier.h>
#include <workerd/server/workerd-api.h>

#include <capnp/schema-parser.h>
#include <kj/filesystem.h>

namespace workerd {
namespace {

KJ_TEST("Cap'n Proto callbacks forward native exception data only when thrown explicitly") {
  constexpr auto main = R"JS(
    import { WorkerEntrypoint } from 'cloudflare:workers';
    import NativeException from 'fixture:failure';
    import { Failing } from './test.capnp';

    export default class extends WorkerEntrypoint {
      async forwardScalarResult() {
        using cap = new Failing({ scalar() { return { value: 42 }; } });
        using local = await cap.scalar();
        if (local.value !== 42) throw new Error('Expected a scalar result');
        return await cap.scalar();
      }

      async fetch() {
        const userErrorMarker = 0x82aff7d637c30e47n;
        const authored = new NativeException({
          type: 'failed', description: 'example',
          details: [{ id: userErrorMarker, data: new Uint8Array() }],
        });
        if (authored.details[0]?.id !== userErrorMarker) {
          throw new Error('Expected the constructor to preserve runtime detail IDs');
        }

        using origin = new Failing({
          fail() {
            throw NativeException.fromError(globalThis.peerError);
          },
        });

        async function getError(cap) {
          try {
            await cap.fail();
          } catch (error) {
            return error;
          }
          throw new Error('Expected a rejected call');
        }

        using explicitForwarder = new Failing({
          async fail() {
            throw NativeException.fromError(await getError(origin));
          },
        });
        for (const cap of [origin, explicitForwarder]) {
          const error = await getError(cap);
          const original = NativeException.fromError(error);
          if (original?.type !== 'overloaded' || original.description !== 'peer is busy') {
            throw new Error("Lost the original Cap'n Proto error", { cause: error });
          }
          const details = new Map(original.details.map(({ id, data }) => [id, data]));
          if (details.size !== 2 || details.get(42n)?.join(',') !== '1,2,255' ||
              details.get(0xb9e1d0c9dba8b3bbn)?.length !== 0) {
            throw new Error("Lost the application detail or transient marker");
          }
        }

        using ordinaryForwarder = new Failing({
          async fail() {
            throw await getError(origin);
          },
        });
        const incoming = await getError(origin);
        const converted = NativeException.fromError(incoming).toError();
        if (NativeException.fromError(converted)) {
          throw new Error('toError() should produce an ordinary JavaScript error');
        }
        using convertedForwarder = new Failing({
          fail() {
            throw converted;
          },
        });
        for (const cap of [ordinaryForwarder, convertedForwarder]) {
          const forwarded = NativeException.fromError(await getError(cap));
          if (forwarded?.details.some(({ id }) => id === 42n || id === 0xb9e1d0c9dba8b3bbn)) {
            throw new Error('Throwing an ordinary Error forwarded native details');
          }
        }
        return new Response('ok');
      }
    }
  )JS"_kj;

  auto dir = kj::newInMemoryDirectory(kj::nullClock());
  auto path = kj::Path::parse("test.capnp");
  dir->openFile(path, kj::WriteMode::CREATE)->writeAll(R"(
    @0x8e7caf135ad7a581;
    interface Failing {
      fail @0 ();
      scalar @1 () -> (value :UInt32);
    }
  )"_kj);
  capnp::SchemaParser parser;
  auto schema = parser.parseFromDirectory(*dir, kj::mv(path), {});
  auto nodes = parser.getAllLoaded();
  capnp::MallocMessageBuilder schemaMessage;
  auto schemas = schemaMessage.initRoot<capnp::List<capnp::schema::Node>>(nodes.size());
  for (auto i: kj::indices(nodes)) schemas.setWithCaveats(i, nodes[i].getProto());

  Worker::Script::ModulesSource source{
    .mainModule = "main"_kj,
    .modules = kj::arr(
        Worker::Script::Module{.name = "main"_kj, .content = Worker::Script::EsModule{main}},
        Worker::Script::Module{.name = "test.capnp"_kj,
          .content = Worker::Script::CapnpModule{schema.getProto().getId()}}),
    .capnpSchemas = schemas.asReader(),
    .isPython = false,
  };
  capnp::MallocMessageBuilder flagsMessage;
  auto flags = flagsMessage.initRoot<CompatibilityFlags>();
  flags.setNewModuleRegistry(true);
  const server::PythonConfig pythonConfig{.createSnapshot = false, .createBaselineSnapshot = false};
  const jsg::ModuleIdentifier exceptionModule("fixture:failure"_kj);
  auto registry = server::WorkerdApi::newWorkerdModuleRegistry(source, flags.asReader(),
      pythonConfig, "file:///"_url, {}, kj::none, kj::none,
      jsg::modules::ModuleRegistry::Builder::Options::NONE, kj::none, exceptionModule);
  TestFixture fixture({
    .featureFlags = flags.asReader(),
    .mainModuleSource = main,
    .newModuleRegistry = kj::mv(registry),
  });
  fixture.runInIoContext([](const TestFixture::Environment& env) {
    jsg::IsolateBase::from(env.isolate).enableNativeExceptions();
    // Seed an error translated from native code to exercise fromError().
    auto exception = KJ_EXCEPTION(OVERLOADED, "peer is busy");
    jsg::markTransient(exception);
    exception.setDetail(42, kj::heapArray<kj::byte>({1, 2, 255}));
    auto error = env.js.exceptionToJs(exception.clone(), {.suppressInternalExceptionLog = true});
    api::NativeException::attachToError(env.js, error.getHandle(env.js), kj::mv(exception));
    jsg::JsObject(env.js.v8Context()->Global())
        .set(env.js, "peerError"_kj, jsg::JsValue(error.getHandle(env.js)));
  });
  auto response = fixture.runRequest(kj::HttpMethod::GET, "http://example.com/"_kj, ""_kj);
  KJ_EXPECT(response.statusCode == 200, response.body);
  KJ_EXPECT(response.body == "ok");

  auto worker = fixture.makeWorkerEntrypoint();
  auto event = kj::refcounted<api::JsRpcSessionCustomEvent>(
      api::JsRpcSessionCustomEvent::WORKER_RPC_EVENT_TYPE);
  auto session = worker->customEvent(kj::addRef(*event));
  {
    auto target = event->getCap();
    auto call = target.callRequest();
    call.setMethodName("forwardScalarResult");
    auto result = call.send().wait(fixture.getWaitScope());
    KJ_EXPECT(!result.getHasDisposer(), "The no-op disposer must not keep the JS RPC call open");
  }
  KJ_EXPECT(session.wait(fixture.getWaitScope()).outcome == EventOutcome::OK);
}

}  // namespace
}  // namespace workerd
