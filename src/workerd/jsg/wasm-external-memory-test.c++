// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "jsg-test.h"

namespace workerd::jsg::test {
namespace {

V8System v8System;

struct WasmExternalMemoryContext: public Object, public ContextGlobal {
  JSG_RESOURCE_TYPE(WasmExternalMemoryContext) {}
};

JSG_DECLARE_ISOLATE_TYPE(WasmExternalMemoryIsolate, WasmExternalMemoryContext);

// The bytes of a module with 2000 functions that each return the i32 constant 42. V8's estimate
// of a module's metadata grows with its number of functions, so this module's estimate is large
// enough to measure even before any of its functions is compiled.
constexpr kj::StringPtr MAKE_MODULE_BYTES = R"(
  const leb128 = (n) => {
    const out = [];
    do {
      let byte = n & 0x7f;
      n >>>= 7;
      if (n !== 0) byte |= 0x80;
      out.push(byte);
    } while (n !== 0);
    return out;
  };
  const section = (id, body) => [id, ...leb128(body.length), ...body];
  const count = 2000;
  const bodies = [];
  for (let i = 0; i < count; i++) bodies.push(4, 0, 0x41, 42, 0x0b);
  globalThis.bytes = new Uint8Array([
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    ...section(1, [1, 0x60, 0, 1, 0x7f]),
    ...section(3, [...leb128(count), ...new Array(count).fill(0)]),
    ...section(10, [...leb128(count), ...bodies]),
  ]);
)"_kj;

void eval(jsg::Lock& js, kj::StringPtr code) {
  auto script = check(v8::Script::Compile(js.v8Context(), v8Str(js.v8Isolate, code)));
  check(script->Run(js.v8Context()));
}

// The external memory of the isolate once a full GC has collected what is no longer reachable.
int64_t externalMemoryAfterGc(jsg::Lock& js) {
  js.v8Isolate->LowMemoryNotification();
  return js.v8Isolate->GetExternalMemory();
}

KJ_TEST("WebAssembly instances don't add their module's memory to the isolate's external memory") {
  Evaluator<WasmExternalMemoryContext, WasmExternalMemoryIsolate> e(v8System);
  e.setAllowEval(true);
  KJ_DEFER(e.setAllowEval(false));
  e.run([&](jsg::Lock& js) {
    eval(js, MAKE_MODULE_BYTES);
    auto beforeModule = externalMemoryAfterGc(js);
    eval(js, "globalThis.module = new WebAssembly.Module(bytes);"_kj);
    auto beforeInstances = externalMemoryAfterGc(js);
    eval(js,
        "globalThis.instances = "
        "[new WebAssembly.Instance(module), new WebAssembly.Instance(module)];"_kj);
    auto afterInstances = externalMemoryAfterGc(js);

    auto moduleBytes = beforeInstances - beforeModule;
    auto instanceBytes = afterInstances - beforeInstances;
    KJ_ASSERT(moduleBytes > 100 * 1024, moduleBytes);
    // The module has no memory or tables, so its instances own no external memory. If each
    // instance added the module's estimate again, the two would add twice `moduleBytes`.
    KJ_EXPECT(instanceBytes < moduleBytes / 2, instanceBytes, moduleBytes);
  });
}

}  // namespace
}  // namespace workerd::jsg::test
