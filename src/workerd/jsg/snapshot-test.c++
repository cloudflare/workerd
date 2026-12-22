// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "jsg-test.h"

#include <workerd/jsg/modules.h>
#include <workerd/jsg/setup.h>
#include <workerd/jsg/snapshot.h>

#include <kj/map.h>

namespace workerd::jsg::test {
namespace {

V8System v8System;

struct SnapshotGlobalsContext: public Object, public ContextGlobal {
  JSG_RESOURCE_TYPE(SnapshotGlobalsContext) {}
};
JSG_DECLARE_ISOLATE_TYPE(SnapshotGlobalsIsolate, SnapshotGlobalsContext);

kj::Own<SnapshotGlobalsIsolate> newNormalIsolate() {
  return kj::heap<SnapshotGlobalsIsolate>(
      v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
}

// A zygote: an isolate built by a v8::SnapshotCreator.
kj::Own<SnapshotGlobalsIsolate> newZygote() {
  return kj::heap<SnapshotGlobalsIsolate>(v8System, newIsolateGroup(), nullptr,
      kj::heap<IsolateObserver>(), defaultExternalStringAllocator(), v8::Isolate::CreateParams{},
      true, SnapshotConfig(MutableSnapshot{.artifact = kj::atomicRefcounted<SnapshotArtifact>()}));
}

// Creates a context in `isolate` and runs `fn` with it entered.
template <typename Fn>
void inNewContext(SnapshotGlobalsIsolate& isolate, Fn&& fn) {
  isolate.runInLockScope([&](SnapshotGlobalsIsolate::Lock& lock) {
    lock.withinHandleScope([&] {
      auto jsContext = lock.newContext<SnapshotGlobalsContext>();
      auto context = jsContext.getHandle(lock);
      JSG_WITHIN_CONTEXT_SCOPE(lock, context, [&](Lock& js) { fn(js, context); });
    });
  });
}

// Runs `source` as a classic script in the current context.
kj::String eval(Lock& js, kj::StringPtr source) {
  auto context = js.v8Context();
  auto script = check(v8::Script::Compile(context, v8Str(js.v8Isolate, source)));
  return JsValue(check(script->Run(context))).toString(js);
}

// Lists every property of every object reachable from globalThis through own data properties,
// one "<path>\t<kind>" line each, sorted. The kind is typeof for a primitive, "object" for an
// object or function, "accessor" for an accessor property and "throws" when reading the
// descriptor threw, which is what a native data property with a throwing getter does.
constexpr kj::StringPtr WALK_GLOBALS = R"js(
(() => {
  const seen = new Set([globalThis]);
  const queue = [[globalThis, 'globalThis']];
  const out = [];
  while (queue.length > 0) {
    const [obj, path] = queue.shift();
    for (const key of Reflect.ownKeys(obj)) {
      const childPath = path + '.' + (typeof key === 'symbol' ? key.toString() : key);
      let desc;
      try {
        desc = Object.getOwnPropertyDescriptor(obj, key);
      } catch {
        out.push(childPath + '\tthrows');
        continue;
      }
      if (!('value' in desc)) {
        out.push(childPath + '\taccessor');
        continue;
      }
      const value = desc.value;
      const isObject =
          typeof value === 'function' || (typeof value === 'object' && value !== null);
      out.push(childPath + '\t' + (isObject ? 'object' : typeof value));
      if (isObject && !seen.has(value)) {
        seen.add(value);
        queue.push([value, childPath]);
      }
    }
  }
  return out.sort().join('\n');
})()
)js"_kj;

kj::HashMap<kj::String, kj::String> parseWalk(kj::StringPtr text) {
  kj::HashMap<kj::String, kj::String> result;
  while (text.size() > 0) {
    auto lineEnd = text.findFirst('\n').orDefault(text.size());
    auto line = text.first(lineEnd);
    KJ_IF_SOME(tab, line.findFirst('\t')) {
      result.upsert(
          kj::str(line.first(tab)), kj::str(line.slice(tab + 1)), [](kj::String&, kj::String&&) {});
    }
    text = text.slice(kj::min(lineEnd + 1, text.size()));
  }
  return result;
}

kj::HashMap<kj::String, kj::String> walkNormalIsolate() {
  kj::String walk;
  auto isolate = newNormalIsolate();
  inNewContext(*isolate, [&](Lock& js, auto) { walk = eval(js, WALK_GLOBALS); });
  return parseWalk(walk);
}

// V8 leaves the globals that depend on its flags out of a context it is serializing, unless
// --snapshot-flag-dependent-globals, which V8System sets: a zygote's top level has to see the
// globals any other context has.
KJ_TEST("a zygote context has exactly the properties of a normal context") {
  auto normal = walkNormalIsolate();
  kj::String walk;
  auto zygote = newZygote();
  inNewContext(*zygote, [&](Lock& js, auto) {
    walk = eval(js, WALK_GLOBALS);
    KJ_EXPECT(eval(js, "Error.stackTraceLimit"_kj) == "10"_kj);
    KJ_EXPECT(eval(js, "typeof new Error('probe').stack"_kj) == "string"_kj);
    KJ_EXPECT(eval(js, "typeof WebAssembly.instantiate"_kj) == "function"_kj);
  });
  auto zygoteProps = parseWalk(walk);

  for (auto& entry: normal) {
    KJ_IF_SOME(kind, zygoteProps.find(entry.key)) {
      KJ_EXPECT(kind == entry.value, entry.key, entry.value, kind);
    } else {
      KJ_FAIL_EXPECT("property of a normal context missing from the zygote context", entry.key);
    }
  }
  for (auto& entry: zygoteProps) {
    KJ_EXPECT(normal.find(entry.key) != kj::none, "property only in the zygote context", entry.key);
  }
}

// =======================================================================================
// Live-wrappable transfer: the objects a zygote's top level leaves reachable, serialized into
// the artifact and attached to their restored wrappers in an isolate built from the blob.

// Transferred by tag alone; the restore constructs a fresh one.
struct StatelessThing final: public Object {
  static constexpr bool jsgSnapshotStateless = true;
  inline static uint constructed = 0;

  StatelessThing() {
    ++constructed;
  }

  static Ref<StatelessThing> constructor(Lock& js) {
    return js.alloc<StatelessThing>();
  }

  int kind() {
    return 1;
  }

  JSG_RESOURCE_TYPE(StatelessThing) {
    JSG_METHOD(kind);
  }
};

// Transferred as a snapshotClone(); `value` must survive.
struct StatefulThing: public Object {
  inline static uint cloneCalls = 0;
  int value;

  explicit StatefulThing(int value): value(value) {}

  static Ref<StatefulThing> constructor(Lock& js, int value) {
    return js.alloc<StatefulThing>(value);
  }

  int getValue() {
    return value;
  }
  void setValue(int newValue) {
    value = newValue;
  }

  // Qualified: inside a subclass the bare name resolves through Object's private base.
  kj::Maybe<kj::Own<jsg::Wrappable>> snapshotClone() const override {
    ++cloneCalls;
    return ownAsWrappable(kj::refcounted<StatefulThing>(value));
  }

  // An instance the way a restore builds one, for the metadata test below.
  static kj::Own<jsg::Wrappable> freshForRestore(int value) {
    return ownAsWrappable(kj::refcounted<StatefulThing>(value));
  }

  JSG_RESOURCE_TYPE(StatefulThing) {
    JSG_METHOD(getValue);
    JSG_METHOD(setValue);
  }
};

// A subclass that inherits its base's snapshotClone(): the clone is a StatefulThing, which must
// not be attached to a StatefulSubThing wrapper.
struct StatefulSubThing: public StatefulThing {
  explicit StatefulSubThing(int value): StatefulThing(value) {}

  static Ref<StatefulSubThing> constructor(Lock& js, int value) {
    return js.alloc<StatefulSubThing>(value);
  }

  JSG_RESOURCE_TYPE(StatefulSubThing) {
    JSG_INHERIT(StatefulThing);
  }
};

// Neither: a context that reaches one cannot be snapshotted.
struct OpaqueThing: public Object {
  static Ref<OpaqueThing> constructor(Lock& js) {
    return js.alloc<OpaqueThing>();
  }

  JSG_RESOURCE_TYPE(OpaqueThing) {}
};

// Holds a JavaScript object through a member handle, as API types do; the clone drops it, as the
// clone contract requires. Once the top level has let go of its own references, the held object
// is reachable through C++ alone.
struct HolderThing: public Object {
  kj::Maybe<JsRef<JsObject>> held;

  static Ref<HolderThing> constructor(Lock& js) {
    return js.alloc<HolderThing>();
  }

  void hold(Lock& js, JsObject object) {
    held = JsRef<JsObject>(js, object);
  }

  kj::Maybe<kj::Own<jsg::Wrappable>> snapshotClone() const override {
    return ownAsWrappable(kj::refcounted<HolderThing>());
  }

  void visitForGc(GcVisitor& visitor) {
    visitor.visit(held);
  }

  JSG_RESOURCE_TYPE(HolderThing) {
    JSG_METHOD(hold);
  }
};

// Holds a StatefulThing whose identity JavaScript sees, as AbortController holds its signal: the
// clone gets a fresh part, which snapshotRelink() replaces with the restored one when the snapshot
// carried its wrapper.
struct OwnerThing: public Object {
  Ref<StatefulThing> part;

  explicit OwnerThing(Ref<StatefulThing> part): part(kj::mv(part)) {}

  static Ref<OwnerThing> constructor(Lock& js) {
    return js.alloc<OwnerThing>(js.alloc<StatefulThing>(0));
  }

  Ref<StatefulThing> getPart() {
    return part.addRef();
  }

  kj::Maybe<kj::Own<jsg::Wrappable>> snapshotClone() const override {
    return ownAsWrappable(kj::refcounted<OwnerThing>(Lock::current().alloc<StatefulThing>(0)));
  }

  kj::Array<const jsg::Wrappable*> snapshotReferences() const override {
    return kj::arr(snapshotReferenceTo(*part));
  }

  void snapshotRelink(kj::ArrayPtr<jsg::Wrappable* const> restored) override {
    KJ_IF_SOME(restoredPart, snapshotRelinkedRef<StatefulThing>(restored[0])) {
      part = kj::mv(restoredPart);
    }
  }

  void visitForGc(GcVisitor& visitor) {
    visitor.visit(part);
  }

  JSG_RESOURCE_TYPE(OwnerThing) {
    JSG_READONLY_PROTOTYPE_PROPERTY(part, getPart);
  }
};

// The same, with a part the snapshot cannot carry.
struct OpaqueOwnerThing: public Object {
  Ref<OpaqueThing> part;

  explicit OpaqueOwnerThing(Ref<OpaqueThing> part): part(kj::mv(part)) {}

  static Ref<OpaqueOwnerThing> constructor(Lock& js) {
    return js.alloc<OpaqueOwnerThing>(js.alloc<OpaqueThing>());
  }

  Ref<OpaqueThing> getPart() {
    return part.addRef();
  }

  kj::Maybe<kj::Own<jsg::Wrappable>> snapshotClone() const override {
    return ownAsWrappable(kj::refcounted<OpaqueOwnerThing>(Lock::current().alloc<OpaqueThing>()));
  }

  kj::Array<const jsg::Wrappable*> snapshotReferences() const override {
    return kj::arr(snapshotReferenceTo(*part));
  }

  void visitForGc(GcVisitor& visitor) {
    visitor.visit(part);
  }

  JSG_RESOURCE_TYPE(OpaqueOwnerThing) {
    JSG_READONLY_PROTOTYPE_PROPERTY(part, getPart);
  }
};

// What makeAlignedPointerHolder() points at. Aligned, as SetAlignedPointerInInternalField()
// requires.
alignas(8) int alignedPointerTarget = 0;

struct SnapshotTransferContext: public Object, public ContextGlobal {
  // An object whose internal field holds an aligned pointer, as an embedder other than JSG might
  // store one. The snapshot cannot carry it.
  JsObject makeAlignedPointerHolder(Lock& js) {
    auto tmpl = v8::ObjectTemplate::New(js.v8Isolate);
    tmpl->SetInternalFieldCount(1);
    auto object = check(tmpl->NewInstance(js.v8Context()));
    object->SetAlignedPointerInInternalField(
        0, &alignedPointerTarget, v8::kEmbedderDataTypeTagDefault);
    return JsObject(object);
  }

  // Compiles a module through V8's API, as the module registries do.
  void compileWasm(Lock& js) {
    static constexpr uint8_t EMPTY_MODULE[] = {0, 'a', 's', 'm', 1, 0, 0, 0};
    CompilationObserver observer;
    compileWasmModule(js, EMPTY_MODULE, observer);
  }

  JSG_RESOURCE_TYPE(SnapshotTransferContext) {
    JSG_METHOD(makeAlignedPointerHolder);
    JSG_METHOD(compileWasm);
    JSG_NESTED_TYPE(StatelessThing);
    JSG_NESTED_TYPE(StatefulThing);
    JSG_NESTED_TYPE(StatefulSubThing);
    JSG_NESTED_TYPE(OpaqueThing);
    JSG_NESTED_TYPE(HolderThing);
    JSG_NESTED_TYPE(OwnerThing);
    JSG_NESTED_TYPE(OpaqueOwnerThing);
  }
};
JSG_DECLARE_ISOLATE_TYPE(SnapshotTransferIsolate,
    SnapshotTransferContext,
    StatelessThing,
    StatefulThing,
    StatefulSubThing,
    OpaqueThing,
    HolderThing,
    OwnerThing,
    OpaqueOwnerThing);

// Runs `topLevel` in a zygote's context and serializes the context the way Worker::Worker does:
// the serializer callbacks are registered with the context, the top level runs, the
// FinalizationRegistry cleanups it left due are settled,
// the context handle is handed to createSnapshotBlob() and nothing else of the context is kept.
kj::Own<SnapshotArtifact> bakeSnapshot(kj::StringPtr topLevel) {
  auto zygote = kj::heap<SnapshotTransferIsolate>(v8System, newIsolateGroup(), nullptr,
      kj::heap<IsolateObserver>(), defaultExternalStringAllocator(), v8::Isolate::CreateParams{},
      true, SnapshotConfig(MutableSnapshot{.artifact = kj::atomicRefcounted<SnapshotArtifact>()}));
  uint32_t unexpectedFieldsCount = 0;
  zygote->runInLockScope([&](SnapshotTransferIsolate::Lock& lock) {
    // Inside the lock, as in Worker::Worker: its entries root cppgc shims, and a cppgc::Persistent
    // must be released by the thread holding the isolate lock.
    WrappablesSerializeMetadata metadata;
    auto& isolateBase = IsolateBase::from(lock.v8Isolate);
    v8::Global<v8::Context> contextHandle;
    lock.withinHandleScope([&] {
      // With the WeakRef globals, for the FinalizationRegistry tests below.
      auto jsContext =
          lock.newContext<SnapshotTransferContext>(NewContextOptions{.enableWeakRef = true});
      auto context = jsContext.getHandle(lock);
      JSG_WITHIN_CONTEXT_SCOPE(lock, context, [&](Lock& js) {
        isolateBase.setSnapshotDefaultContext(context, &unexpectedFieldsCount, &metadata);
        eval(js, topLevel);
        isolateBase.settleFinalizationRegistriesForSnapshot(js);
      });
      contextHandle = jsContext.extractContextGlobalForSnapshot();
    });
    isolateBase.createSnapshotBlob(kj::mv(contextHandle), {}, &unexpectedFieldsCount, &metadata);
  });
  return zygote->extractSnapshotArtifact();
}

kj::Own<SnapshotTransferIsolate> newIsolateFromSnapshot(SnapshotArtifact& artifact) {
  return kj::heap<SnapshotTransferIsolate>(v8System, newIsolateGroup(), nullptr,
      kj::heap<IsolateObserver>(), defaultExternalStringAllocator(), v8::Isolate::CreateParams{},
      true, SnapshotConfig(FinalizedSnapshot{.artifact = artifact.addRef()}));
}

// Creates a context in `isolate` and runs `fn` with it entered. In an isolate built from a
// snapshot the context comes out of the blob, with the transferred objects attached.
template <typename Fn>
void inRestoredContext(SnapshotTransferIsolate& isolate, Fn&& fn) {
  isolate.runInLockScope([&](SnapshotTransferIsolate::Lock& lock) {
    lock.withinHandleScope([&] {
      auto jsContext = lock.newContext<SnapshotTransferContext>();
      auto context = jsContext.getHandle(lock);
      JSG_WITHIN_CONTEXT_SCOPE(lock, context, [&](Lock& js) { fn(js); });
    });
  });
}

size_t countTransfers(const SnapshotArtifact& artifact) {
  size_t count = 0;
  for (auto& slot: artifact.liveWrappables) {
    if (slot.transfer != nullptr) ++count;
  }
  return count;
}

KJ_TEST("a stateful object's state and a stateless object survive a snapshot round trip") {
  StatefulThing::cloneCalls = 0;
  StatelessThing::constructed = 0;
  auto artifact = bakeSnapshot("globalThis.stateful = new StatefulThing(7);"
                               "globalThis.stateless = new StatelessThing();"_kj);
  // Once in the zygote, on the original.
  KJ_EXPECT(StatefulThing::cloneCalls == 1);
  KJ_EXPECT(StatelessThing::constructed == 1);
  KJ_EXPECT(countTransfers(*artifact) == 2, countTransfers(*artifact));

  auto restored = newIsolateFromSnapshot(*artifact);
  inRestoredContext(*restored, [&](Lock& js) {
    // Once more per restored worker, on the stored clone; the stateless type was constructed
    // afresh.
    KJ_EXPECT(StatefulThing::cloneCalls == 2);
    KJ_EXPECT(StatelessThing::constructed == 2);
    KJ_EXPECT(eval(js, "stateful.getValue()"_kj) == "7"_kj);
    KJ_EXPECT(eval(js, "stateful instanceof StatefulThing"_kj) == "true"_kj);
    KJ_EXPECT(eval(js, "stateful.setValue(8); stateful.getValue()"_kj) == "8"_kj);
    KJ_EXPECT(eval(js, "stateless.kind()"_kj) == "1"_kj);
    KJ_EXPECT(eval(js, "stateless instanceof StatelessThing"_kj) == "true"_kj);
    // The restored context can still build new instances of the baked types.
    KJ_EXPECT(
        eval(js, "new StatefulThing(3).getValue() + new StatelessThing().kind()"_kj) == "4"_kj);
  });
}

KJ_TEST("ArrayBuffers and their views survive a snapshot round trip beside a wrapper") {
  // Nothing is stored in the internal fields V8 gives ArrayBuffers and their views, and a wrapper
  // has none, so the internal-field serializer finds no aligned pointer to fail the zygote for, and
  // the deserializer is never called.
  auto artifact = bakeSnapshot("globalThis.buffer = new ArrayBuffer(8);"
                               "globalThis.bytes = new Uint8Array(buffer);"
                               "bytes.set([1, 2, 3]);"
                               "globalThis.view = new DataView(buffer);"
                               "globalThis.small = new Uint8Array([4, 5]);"
                               "globalThis.stateful = new StatefulThing(7);"_kj);

  auto restored = newIsolateFromSnapshot(*artifact);
  inRestoredContext(*restored, [&](Lock& js) {
    KJ_EXPECT(eval(js, "[...bytes].join()"_kj) == "1,2,3,0,0,0,0,0"_kj);
    KJ_EXPECT(eval(js, "view.getUint8(2)"_kj) == "3"_kj);
    KJ_EXPECT(eval(js, "bytes.buffer === buffer && view.buffer === buffer"_kj) == "true"_kj);
    KJ_EXPECT(eval(js, "[...small].join()"_kj) == "4,5"_kj);
    KJ_EXPECT(eval(js, "stateful.getValue()"_kj) == "7"_kj);
  });
}

KJ_TEST("wrappers at every depth of the object graph survive a snapshot round trip") {
  // V8's serializer defers an object it reaches too deep in the graph and writes it later. A
  // wrapper must not be deferred: the API-wrapper serializer names it by its place in the blob
  // as soon as it is reached. A wrapper has no internal fields, so this relies on V8 exempting API
  // wrapper objects from deferral, not only objects with internal fields. With a chain of every
  // length, a wrapper is reached at every depth.
  auto artifact = bakeSnapshot("globalThis.chains = [];"
                               "for (let length = 0; length < 100; ++length) {"
                               "  let chain = new StatefulThing(length);"
                               "  for (let i = 0; i < length; ++i) chain = {next: chain};"
                               "  chains.push(chain);"
                               "}"_kj);
  KJ_EXPECT(countTransfers(*artifact) == 100, countTransfers(*artifact));

  auto restored = newIsolateFromSnapshot(*artifact);
  inRestoredContext(*restored, [&](Lock& js) {
    KJ_EXPECT(eval(js,
                  "chains.every((chain, length) => {"
                  "  for (let i = 0; i < length; ++i) chain = chain.next;"
                  "  return chain instanceof StatefulThing && chain.getValue() === length;"
                  "})"_kj) == "true"_kj);
  });
}

KJ_TEST("an object the context no longer reaches at CreateBlob is dropped from the artifact") {
  StatefulThing::cloneCalls = 0;
  // The held instance is reachable through the HolderThing's handle alone: live when the
  // artifact records the wrappables, garbage once the HolderThing is destroyed ahead of
  // CreateBlob(), so its clone is made and then dropped. (A plain temporary would already be
  // collected by the settling that precedes the record.)
  auto artifact = bakeSnapshot("globalThis.holder = new HolderThing();"
                               "holder.hold(new StatefulThing(5));"
                               "globalThis.kept = new StatefulThing(6);"_kj);
  // Three recorded; the holder and the kept instance transfer.
  KJ_EXPECT(artifact->liveWrappables.size() == 3, artifact->liveWrappables.size());
  KJ_EXPECT(countTransfers(*artifact) == 2, countTransfers(*artifact));

  auto restored = newIsolateFromSnapshot(*artifact);
  inRestoredContext(
      *restored, [&](Lock& js) { KJ_EXPECT(eval(js, "kept.getValue()"_kj) == "6"_kj); });
  // Both were cloned in the zygote; only the kept one at the restore.
  KJ_EXPECT(StatefulThing::cloneCalls == 3, StatefulThing::cloneCalls);
}

KJ_TEST("a type with no snapshot transfer fails the zygote when the context reaches it") {
  KJ_EXPECT_THROW_MESSAGE("neither set jsgSnapshotStateless nor implement snapshotClone()",
      bakeSnapshot("globalThis.opaque = new OpaqueThing()"_kj));
}

KJ_TEST(
    "a subclass that inherits snapshotClone() fails the zygote instead of transferring as its base") {
  KJ_EXPECT_THROW_MESSAGE("snapshotClone() returned an instance of another type",
      bakeSnapshot("globalThis.sub = new StatefulSubThing(4)"_kj));
}

KJ_TEST("an internal field holding an aligned pointer fails the zygote") {
  KJ_EXPECT_THROW_MESSAGE(
      "hold aligned pointers", bakeSnapshot("globalThis.holder = makeAlignedPointerHolder();"_kj));
}

KJ_TEST("a type with no snapshot transfer does not matter once unreachable") {
  auto artifact = bakeSnapshot("new OpaqueThing();"
                               "globalThis.kept = new StatefulThing(9);"_kj);
  auto restored = newIsolateFromSnapshot(*artifact);
  inRestoredContext(*restored, [&](Lock& js) {
    KJ_EXPECT(eval(js, "kept.getValue()"_kj) == "9"_kj);
    KJ_EXPECT(eval(js, "typeof opaque"_kj) == "undefined"_kj);
  });
}

// The wrapper of an object that only its owner's C++ reaches, through snapshotReferences(), is
// carried with the owner's: V8's serializer would not find it on its own.
KJ_TEST("a wrapper only another object's snapshotReferences() reach keeps its state") {
  auto artifact = bakeSnapshot("globalThis.owner = new OwnerThing();"
                               "owner.part.setValue(5);"
                               "owner.part.expando = 'kept';"_kj);
  // The owner and its part.
  KJ_EXPECT(countTransfers(*artifact) == 2, countTransfers(*artifact));

  auto restored = newIsolateFromSnapshot(*artifact);
  inRestoredContext(*restored, [&](Lock& js) {
    KJ_EXPECT(eval(js, "owner.part.getValue()"_kj) == "5"_kj);
    KJ_EXPECT(eval(js, "owner.part.expando"_kj) == "kept"_kj);
    KJ_EXPECT(eval(js, "owner.part === owner.part"_kj) == "true"_kj);
    // The edge that carried the part is gone from the restored owner.
    auto owner = KJ_ASSERT_NONNULL(js.global().get(js, "owner"_kj).tryCast<JsObject>());
    KJ_EXPECT(!owner.hasPrivate(js, "jsg:snapshotReferencedWrappers"_kj));
  });
}

KJ_TEST("an object only another's snapshotReferences() reach fails the zygote if it cannot be "
        "transferred") {
  KJ_EXPECT_THROW_MESSAGE("neither set jsgSnapshotStateless nor implement snapshotClone()",
      bakeSnapshot("globalThis.owner = new OpaqueOwnerThing(); owner.part;"_kj));
}

KJ_TEST("a referenced object without a wrapper, or with an unreachable owner, is not carried") {
  // The first part was never wrapped, so JavaScript holds no state of it; the second's owner is
  // garbage.
  auto artifact = bakeSnapshot("globalThis.owner = new OpaqueOwnerThing();"
                               "new OpaqueOwnerThing().part;"_kj);
  auto restored = newIsolateFromSnapshot(*artifact);
  inRestoredContext(*restored,
      [&](Lock& js) { KJ_EXPECT(eval(js, "owner.part instanceof OpaqueThing"_kj) == "true"_kj); });
}

// =======================================================================================
// The globals that depend on V8's flags. The snapshot carries them as the top level left them, and
// V8 does not install them again in the restored context.

KJ_TEST("what the top level left of the flag-dependent globals survives a snapshot round trip") {
  auto artifact = bakeSnapshot("Error.stackTraceLimit = 50;"
                               "delete globalThis.SharedArrayBuffer;"
                               "Iterator.concat = 'polyfill';"
                               "Object.freeze(Iterator.prototype);"
                               "globalThis.wasm = WebAssembly;"
                               "globalThis.instantiate = WebAssembly.instantiate;"_kj);
  auto restored = newIsolateFromSnapshot(*artifact);
  inRestoredContext(*restored, [&](Lock& js) {
    KJ_EXPECT(eval(js, "Error.stackTraceLimit"_kj) == "50"_kj);
    KJ_EXPECT(eval(js, "typeof SharedArrayBuffer"_kj) == "undefined"_kj);
    KJ_EXPECT(eval(js, "Iterator.concat"_kj) == "polyfill"_kj);
    KJ_EXPECT(eval(js, "typeof Iterator.prototype.join"_kj) == "function"_kj);
    KJ_EXPECT(eval(js, "wasm === WebAssembly"_kj) == "true"_kj);
    KJ_EXPECT(eval(js, "instantiate === WebAssembly.instantiate"_kj) == "true"_kj);
    // A module exporting f(), which returns 42.
    js.setAllowEval(true);
    KJ_EXPECT(eval(js,
                  "new WebAssembly.Instance(new WebAssembly.Module(new Uint8Array(["
                  "0, 97, 115, 109, 1, 0, 0, 0, 1, 5, 1, 96, 0, 1, 127, 3, 2, 1, 0, 7, 5, 1, 1, "
                  "102, 0, 0, 10, 6, 1, 4, 0, 65, 42, 11]))).exports.f()"_kj) == "42"_kj);
  });
}

KJ_TEST("WebAssembly use at the top level fails the zygote") {
  // The error is catchable, and the zygote fails all the same.
  for (auto use: {"new WebAssembly.Memory({initial: 1});"_kj,
         "new WebAssembly.Table({element: 'anyfunc', initial: 1});"_kj,
         "new WebAssembly.Global({value: 'i32'});"_kj, "new WebAssembly.Tag({parameters: []});"_kj,
         "new WebAssembly.Module(new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0]));"_kj,
         "WebAssembly.compile(new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0]));"_kj,
         "WebAssembly.instantiate(new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0]));"_kj}) {
    KJ_EXPECT_THROW_MESSAGE("the zygote tried to use WebAssembly",
        bakeSnapshot(kj::str("try { ", use, " } catch (e) {}")));
  }
}

KJ_TEST("C++ that compiles a WebAssembly module through V8's API fails the zygote") {
  // The error is catchable, and the zygote fails all the same.
  KJ_EXPECT_THROW_MESSAGE("the zygote tried to use WebAssembly",
      bakeSnapshot("try { compileWasm(); } catch (e) {}"_kj));
}

KJ_TEST("WebAssembly.validate() at the top level does not fail the zygote") {
  auto artifact =
      bakeSnapshot("globalThis.valid ="
                   "    WebAssembly.validate(new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0]));"_kj);
  auto restored = newIsolateFromSnapshot(*artifact);
  inRestoredContext(*restored, [&](Lock& js) { KJ_EXPECT(eval(js, "valid"_kj) == "true"_kj); });
}

// =======================================================================================
// Generators. Resuming a suspended generator in a restored Worker is untested, so one the snapshot
// would carry fails the zygote. A generator function, or a generator that has finished, never
// resumes and is fine.

KJ_TEST("an async function the top level left awaiting fails the zygote") {
  // The awaited promise is kept on the global; its reaction holds the suspended function.
  KJ_EXPECT_THROW_MESSAGE("a generator or async function is suspended",
      bakeSnapshot("globalThis.gate = new Promise(() => {});"
                   "(async () => { await gate; })();"_kj));
}

KJ_TEST("a generator created but not yet started fails the zygote") {
  KJ_EXPECT_THROW_MESSAGE("a generator or async function is suspended",
      bakeSnapshot("globalThis.it = (function*() { yield 1; })();"_kj));
}

KJ_TEST("a finished generator and a generator function survive a snapshot round trip") {
  auto artifact = bakeSnapshot("globalThis.gen = function*() { yield 1; yield 2; };"
                               "globalThis.done = gen();"
                               "for (const _ of done) {}"_kj);
  auto restored = newIsolateFromSnapshot(*artifact);
  inRestoredContext(*restored, [&](Lock& js) {
    KJ_EXPECT(eval(js, "[...gen()].join()"_kj) == "1,2"_kj);
    KJ_EXPECT(eval(js, "done.next().done"_kj) == "true"_kj);
  });
}

// =======================================================================================
// Kept bytecode. The snapshot keeps the bytecode the zygote compiled, and the context can reach
// it outside its SharedFunctionInfo: an error's captured stack frames hold the bytecode of each
// interpreted frame, and a BigInt literal in a constant pool can be a context variable's value.
// The V8 patch Share-kept-bytecode-between-the-startup-and-context-snapshots makes the context
// snapshot share these with the startup snapshot; without it, debug builds abort in the context
// serializer.

KJ_TEST("bytecode an error's frames reach and a BigInt context variable survive a round trip") {
  auto artifact = bakeSnapshot("function makeError() { return new Error('kept'); }"
                               "globalThis.err = makeError();"
                               "globalThis.big = (() => {"
                               "  const b = 18446744073709551615n;"
                               "  return () => b;"
                               "})();"
                               "globalThis.double = (n) => n * 2;"
                               "double(1);"_kj);
  auto restored = newIsolateFromSnapshot(*artifact);
  inRestoredContext(*restored, [&](Lock& js) {
    KJ_EXPECT(eval(js, "err.message"_kj) == "kept"_kj);
    KJ_EXPECT(eval(js, "err.stack.includes('at makeError')"_kj) == "true"_kj);
    KJ_EXPECT(eval(js, "String(big())"_kj) == "18446744073709551615"_kj);
    KJ_EXPECT(eval(js, "double(21)"_kj) == "42"_kj);
    KJ_EXPECT(eval(js, "makeError().message"_kj) == "kept"_kj);
  });
}

// =======================================================================================
// FinalizationRegistry cleanups around the snapshot. A cleanup the top level leaves due runs in
// the zygote before anything is recorded, so what the callback does is part of the snapshot; a
// cleanup that becomes due only because the zygote's objects were destroyed is never run.

// A registry whose callback records the held value in a new StatefulThing on the global.
constexpr kj::StringPtr RECORDING_REGISTRY =
    "globalThis.registry = new FinalizationRegistry(held => {"
    "  globalThis.fromCleanup = new StatefulThing(held);"
    "});"_kj;

KJ_TEST("a cleanup due at the end of the top level runs before the live objects are recorded") {
  StatefulThing::cloneCalls = 0;
  // The registered object is garbage as soon as the function returns; the zygote has no gc().
  auto artifact =
      bakeSnapshot(kj::str(RECORDING_REGISTRY, "(() => { registry.register({}, 42); })();"));
  // The object the callback created was recorded like any other live object.
  KJ_EXPECT(StatefulThing::cloneCalls == 1);
  KJ_EXPECT(countTransfers(*artifact) == 1, countTransfers(*artifact));

  auto restored = newIsolateFromSnapshot(*artifact);
  inRestoredContext(*restored, [&](Lock& js) {
    KJ_EXPECT(eval(js, "fromCleanup.getValue()"_kj) == "42"_kj);
    KJ_EXPECT(eval(js, "fromCleanup instanceof StatefulThing"_kj) == "true"_kj);
  });
}

KJ_TEST("a target the top level kept through WeakRef.deref() is settled too") {
  // deref() keeps the target alive until the end of the job; the settling clears that before
  // each collection, so CreateBlob()'s own GC is not the first to find it.
  auto artifact = bakeSnapshot(kj::str(RECORDING_REGISTRY,
      "(() => { const o = {}; registry.register(o, 7); new WeakRef(o).deref(); })();"));
  auto restored = newIsolateFromSnapshot(*artifact);
  inRestoredContext(
      *restored, [&](Lock& js) { KJ_EXPECT(eval(js, "fromCleanup.getValue()"_kj) == "7"_kj); });
}

KJ_TEST("a cleanup that registers another doomed object is settled in a later round") {
  auto artifact = bakeSnapshot("let first = true;"
                               "globalThis.registry = new FinalizationRegistry(held => {"
                               "  globalThis.fromCleanup = new StatefulThing(held);"
                               "  if (first) { first = false; registry.register({}, held + 1); }"
                               "});"
                               "(() => { registry.register({}, 1); })();"_kj);
  auto restored = newIsolateFromSnapshot(*artifact);
  inRestoredContext(*restored, [&](Lock& js) {
    // Both callbacks ran: the second one's target was only collected by a later round.
    KJ_EXPECT(eval(js, "fromCleanup.getValue()"_kj) == "2"_kj);
  });
}

KJ_TEST("a cleanup due only once the zygote's objects are destroyed fails the zygote") {
  // The registered object is reachable through the HolderThing's handle alone. It survives the
  // settling and dies when the HolderThing is destroyed ahead of CreateBlob(); the callback must
  // not run then, and the snapshot is not taken.
  KJ_EXPECT_THROW_MESSAGE("became due only once the zygote's objects were destroyed",
      bakeSnapshot(
          "globalThis.registry = new FinalizationRegistry(() => { globalThis.ran = true; });"
          "globalThis.h = new HolderThing();"
          "(() => { const x = {}; h.hold(x); registry.register(x, 'held'); })();"_kj));
}

KJ_TEST("cleanups that keep dooming new objects fail the zygote") {
  KJ_EXPECT_THROW_MESSAGE("did not settle",
      bakeSnapshot("globalThis.registry = new FinalizationRegistry(held => {"
                   "  registry.register({}, held + 1);"
                   "});"
                   "(() => { registry.register({}, 1); })();"_kj));
}

KJ_TEST("a cleanup callback that throws does not fail the zygote") {
  // Reported the way an uncaught exception at request time is; the callback's effects up to the
  // throw are part of the snapshot.
  auto artifact = bakeSnapshot("globalThis.registry = new FinalizationRegistry(held => {"
                               "  globalThis.fromCleanup = new StatefulThing(held);"
                               "  throw new Error('cleanup failed');"
                               "});"
                               "(() => { registry.register({}, 3); })();"_kj);
  auto restored = newIsolateFromSnapshot(*artifact);
  inRestoredContext(
      *restored, [&](Lock& js) { KJ_EXPECT(eval(js, "fromCleanup.getValue()"_kj) == "3"_kj); });
}

KJ_TEST("checkCallbackFindings() raises what the serializer callback could only record") {
  {
    WrappablesSerializeMetadata metadata;
    metadata.unknownWrappersCount = 1;
    KJ_EXPECT_THROW_MESSAGE("were not recorded", metadata.checkCallbackFindings());
  }
  {
    WrappablesSerializeMetadata metadata;
    metadata.unclonable.add(kj::str("SomeType"));
    KJ_EXPECT_THROW_MESSAGE("SomeType", metadata.checkCallbackFindings());
  }
}

KJ_TEST("releaseSlotsWithChecks() raises the deserializer's findings and an unlinked slot") {
  {
    WrappableDeserializeMetadata metadata;
    metadata.badPayloadsCount = 1;
    KJ_EXPECT_THROW_MESSAGE("do not match the artifact", metadata.releaseSlotsWithChecks());
  }
  {
    WrappableDeserializeMetadata metadata;
    metadata.duplicateLinksCount = 1;
    KJ_EXPECT_THROW_MESSAGE("more than one", metadata.releaseSlotsWithChecks());
  }
  // A slot whose shim was pre-allocated but never linked by the deserializer callback: the blob
  // did not reference it.
  auto isolate = kj::heap<SnapshotTransferIsolate>(
      v8System, newIsolateGroup(), nullptr, kj::heap<IsolateObserver>());
  isolate->runInLockScope([&](SnapshotTransferIsolate::Lock& lock) {
    WrappableDeserializeMetadata metadata;
    metadata.isolate = lock.v8Isolate;
    metadata.slots = kj::heapArray<WrappableDeserializeMetadata::Slot>(1);
    metadata.slots[0].shim = HeapTracer::getTracer(lock.v8Isolate)
                                 .allocateShimForSnapshotRestore(
                                     StatefulThing::freshForRestore(1), Wrappable::WRAPPABLE_TAG);
    KJ_EXPECT_THROW_MESSAGE("never restored", metadata.releaseSlotsWithChecks());
    // The check released the root either way.
    KJ_EXPECT(metadata.slots == nullptr);
  });
}

}  // namespace
}  // namespace workerd::jsg::test
