// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "dom-exception.h"
#include "jsg-test.h"
#include "ser.h"

namespace workerd::jsg::test {
namespace {

V8System v8System;

// V8 installs DOMException on every global object.
struct DOMExceptionContext: public Object, public ContextGlobal {
  JSG_RESOURCE_TYPE(DOMExceptionContext) {}
};
JSG_DECLARE_ISOLATE_TYPE(DOMExceptionIsolate, DOMExceptionContext);

KJ_TEST("DOMException's prototype is ErrorPrototype") {
  Evaluator<DOMExceptionContext, DOMExceptionIsolate> e(v8System);
  e.expectEval(
      "Object.getPrototypeOf(DOMException.prototype) === Error.prototype", "boolean", "true");
}

KJ_TEST("DOMException has a stack property") {
  Evaluator<DOMExceptionContext, DOMExceptionIsolate> e(v8System);
  e.expectEval("function throwError() { throw new DOMException('test error') }\n"
               "try { throwError() } catch (e) { e.stack }",
      "string",
      "Error: test error\n"
      "    at throwError (<anonymous>:1:31)\n"
      "    at <anonymous>:2:7");
}

KJ_TEST("DOMException has legacy code constants") {
  Evaluator<DOMExceptionContext, DOMExceptionIsolate> e(v8System);
  // Test a subset of error codes that commonly appear in web APIs.
  e.expectEval("DOMException.INDEX_SIZE_ERR === 1", "boolean", "true");
  e.expectEval("DOMException.NOT_SUPPORTED_ERR === 9", "boolean", "true");
  e.expectEval("DOMException.SYNTAX_ERR === 12", "boolean", "true");
  e.expectEval("DOMException.INVALID_ACCESS_ERR === 15", "boolean", "true");
  e.expectEval("DOMException.TYPE_MISMATCH_ERR === 17", "boolean", "true");
  e.expectEval("DOMException.QUOTA_EXCEEDED_ERR === 22", "boolean", "true");
  e.expectEval("DOMException.DATA_CLONE_ERR === 25", "boolean", "true");
}

KJ_TEST("jsg::Lock domException") {
  Evaluator<DOMExceptionContext, DOMExceptionIsolate> e(v8System);
  e.getIsolate().runInLockScope([&](DOMExceptionIsolate::Lock& lock) {
    JSG_WITHIN_CONTEXT_SCOPE(lock,
        lock.template newContext<DOMExceptionContext>().getHandle(lock.v8Isolate),
        [&](jsg::Lock& js) {
      auto exception = js.domException(kj::str("foo"), kj::str("bar"));
      KJ_ASSERT(exception.has(js, "stack"_kj));
      KJ_ASSERT(exception.get(js, "name"_kj).toString(js) == "foo"_kj);
      KJ_ASSERT(exception.get(js, "message"_kj).toString(js) == "bar"_kj);
    });
  });
}

KJ_TEST("newDOMException") {
  Evaluator<DOMExceptionContext, DOMExceptionIsolate> e(v8System);
  e.getIsolate().runInLockScope([&](DOMExceptionIsolate::Lock& lock) {
    JSG_WITHIN_CONTEXT_SCOPE(lock,
        lock.template newContext<DOMExceptionContext>().getHandle(lock.v8Isolate),
        [&](jsg::Lock& js) {
      v8::Local<v8::Object> handle;
      KJ_ASSERT(
          newDOMException(js.v8Isolate, "AbortError"_kj, js.str("aborted"_kj)).ToLocal(&handle));
      auto exception = JsObject(handle);
      auto domException =
          KJ_ASSERT_NONNULL(js.global().get(js, "DOMException"_kj).tryCast<JsObject>());
      KJ_ASSERT(exception.getPrototype(js) == domException.get(js, "prototype"_kj));
      KJ_ASSERT(exception.get(js, "name"_kj).toString(js) == "AbortError"_kj);
      KJ_ASSERT(exception.get(js, "message"_kj).toString(js) == "aborted"_kj);
      KJ_ASSERT(exception.get(js, "code"_kj).toString(js) == "20"_kj);
      KJ_ASSERT(exception.has(js, "stack"_kj));

      // A NUL in the name or message is kept, with what follows it.
      KJ_ASSERT(
          newDOMException(js.v8Isolate, "Data\0Error"_kj, js.str("a\0b"_kj)).ToLocal(&handle));
      auto info = KJ_ASSERT_NONNULL(tryGetDOMExceptionNameAndMessage(js.v8Isolate, handle));
      KJ_ASSERT(info.name == "Data\0Error"_kj);
      KJ_ASSERT(info.message == "a\0b"_kj);
    });
  });
}

KJ_TEST("newDOMException while terminating creates nothing and keeps the termination") {
  Evaluator<DOMExceptionContext, DOMExceptionIsolate> e(v8System);
  e.getIsolate().runInLockScope([&](DOMExceptionIsolate::Lock& lock) {
    JSG_WITHIN_CONTEXT_SCOPE(lock,
        lock.template newContext<DOMExceptionContext>().getHandle(lock.v8Isolate),
        [&](jsg::Lock& js) {
      // NOLINTNEXTLINE(custom-raw-v8-trycatch): the test only checks that the termination stays.
      v8::TryCatch tryCatch(js.v8Isolate);
      try {
        js.terminateExecutionNow();
      } catch (JsExceptionThrown&) {}
      KJ_ASSERT(js.v8Isolate->IsExecutionTerminating());
      auto message = js.str("aborted"_kj);
      KJ_ASSERT(newDOMException(js.v8Isolate, "AbortError"_kj, message).IsEmpty());
      KJ_ASSERT(js.v8Isolate->IsExecutionTerminating());
      js.v8Isolate->CancelTerminateExecution();
    });
  });
}

KJ_TEST("newDOMException while an exception is pending creates nothing and keeps it") {
  Evaluator<DOMExceptionContext, DOMExceptionIsolate> e(v8System);
  e.getIsolate().runInLockScope([&](DOMExceptionIsolate::Lock& lock) {
    JSG_WITHIN_CONTEXT_SCOPE(lock,
        lock.template newContext<DOMExceptionContext>().getHandle(lock.v8Isolate),
        [&](jsg::Lock& js) {
      // NOLINTNEXTLINE(custom-raw-v8-trycatch): the test only checks which exception is caught.
      v8::TryCatch tryCatch(js.v8Isolate);
      v8::Local<v8::Value> first = js.str("first"_kj);
      js.v8Isolate->ThrowException(first);
      auto message = js.str("aborted"_kj);
      KJ_ASSERT(newDOMException(js.v8Isolate, "AbortError"_kj, message).IsEmpty());
      KJ_ASSERT(tryCatch.HasCaught());
      KJ_ASSERT(tryCatch.Exception()->StrictEquals(first));
    });
  });
}

KJ_TEST("A DOMException from jsg::Lock domException serializes its stack") {
  Evaluator<DOMExceptionContext, DOMExceptionIsolate> e(v8System);
  e.getIsolate().runInLockScope([&](DOMExceptionIsolate::Lock& lock) {
    JSG_WITHIN_CONTEXT_SCOPE(lock,
        lock.template newContext<DOMExceptionContext>().getHandle(lock.v8Isolate),
        [&](jsg::Lock& js) {
      auto roundTrip = [&](JsValue value, bool preserveStackInErrors = true) {
        auto content = ({
          Serializer serializer(js);
          serializer.write(js, value);
          serializer.release();
        });
        Deserializer deserializer(js, content.data, kj::none, kj::none,
            Deserializer::Options{.preserveStackInErrors = preserveStackInErrors});
        return KJ_ASSERT_NONNULL(deserializer.readValue(js).tryCast<JsObject>());
      };

      auto given = js.domException(kj::str("AbortError"), kj::str("m"), kj::str("given stack"));
      auto givenClone = roundTrip(given);
      KJ_EXPECT(givenClone.get(js, "stack"_kj).toString(js) == "given stack"_kj);

      auto captured = js.domException(kj::str("AbortError"), kj::str("m"));
      auto capturedStack = captured.get(js, "stack"_kj).toString(js);
      KJ_EXPECT(capturedStack.startsWith("AbortError: m"_kj), capturedStack);
      KJ_EXPECT(roundTrip(captured).get(js, "stack"_kj).toString(js) == capturedStack);

      // Without preserveStackInErrors, the received stack is dropped and the local one is used.
      auto localStack = roundTrip(given, false).get(js, "stack"_kj).toString(js);
      KJ_EXPECT(localStack != "given stack"_kj, localStack);
      KJ_EXPECT(localStack.startsWith("AbortError: m"_kj), localStack);
    });
  });
}

KJ_TEST("DOMException deserializes the legacy tag") {
  // The legacy format: the name, then an object holding the message and the stack.
  // clang-format off
  kj::byte payload[] = {
    0xff, 0x0f,                                    // V8 header, version 15
    0x5c, SERIALIZATION_TAG_DOM_EXCEPTION_V1,      // host object, tag
    10, 'A', 'b', 'o', 'r', 't', 'E', 'r', 'r', 'o', 'r',
    0x6f,                                          // begin object
    0x22, 7, 'm', 'e', 's', 's', 'a', 'g', 'e',
    0x22, 4, 'b', 'o', 'o', 'm',
    0x22, 5, 's', 't', 'a', 'c', 'k',
    0x22, 1, 'S',
    0x7b, 2,                                       // end object, two properties
  };
  // clang-format on

  Evaluator<DOMExceptionContext, DOMExceptionIsolate> e(v8System);
  e.getIsolate().runInLockScope([&](DOMExceptionIsolate::Lock& lock) {
    JSG_WITHIN_CONTEXT_SCOPE(lock,
        lock.template newContext<DOMExceptionContext>().getHandle(lock.v8Isolate),
        [&](jsg::Lock& js) {
      auto read = [&](bool preserveStackInErrors) {
        Deserializer deser(js, payload, kj::none, kj::none,
            Deserializer::Options{.preserveStackInErrors = preserveStackInErrors});
        return KJ_ASSERT_NONNULL(deser.readValue(js).tryCast<JsObject>());
      };
      auto exception = read(true);
      KJ_EXPECT(exception.get(js, "name"_kj).toString(js) == "AbortError"_kj);
      KJ_EXPECT(exception.get(js, "message"_kj).toString(js) == "boom"_kj);
      KJ_EXPECT(exception.get(js, "code"_kj).toString(js) == "20"_kj);
      KJ_EXPECT(exception.get(js, "stack"_kj).toString(js) == "S"_kj);

      // Without preserveStackInErrors, the received stack is dropped and the local one is used.
      auto localStack = read(false).get(js, "stack"_kj).toString(js);
      KJ_EXPECT(localStack.startsWith("AbortError: boom"_kj), localStack);
    });
  });
}

KJ_TEST("DOMException's legacy tag is read from the payload's own properties") {
  // As the legacy format, but the object holding the message and the stack has no message.
  // clang-format off
  kj::byte payload[] = {
    0xff, 0x0f,                                    // V8 header, version 15
    0x5c, SERIALIZATION_TAG_DOM_EXCEPTION_V1,      // host object, tag
    10, 'A', 'b', 'o', 'r', 't', 'E', 'r', 'r', 'o', 'r',
    0x6f,                                          // begin object
    0x22, 5, 's', 't', 'a', 'c', 'k',
    0x22, 16, 'A', 'b', 'o', 'r', 't', 'E', 'r', 'r', 'o', 'r', ':', ' ', 'b', 'o', 'o', 'm',
    0x7b, 1,                                       // end object, one property
  };
  // clang-format on

  Evaluator<DOMExceptionContext, DOMExceptionIsolate> e(v8System);
  e.getIsolate().runInLockScope([&](DOMExceptionIsolate::Lock& lock) {
    JSG_WITHIN_CONTEXT_SCOPE(lock,
        lock.template newContext<DOMExceptionContext>().getHandle(lock.v8Isolate),
        [&](jsg::Lock& js) {
      // A getter that would supply the message if the reader looked past the payload's own
      // properties.
      auto define =
          js.str("globalThis.calls = 0;\n"
                 "Object.defineProperty(Object.prototype, 'message', {\n"
                 "  get() { calls++; return 'from a getter'; }, configurable: true });"_kj);
      check(check(v8::Script::Compile(js.v8Context(), define))->Run(js.v8Context()));

      js.tryCatch([&]() {
        Deserializer deser(js, payload);
        deser.readValue(js);
        KJ_FAIL_EXPECT("the read should fail");
      }, [&](Value exception) {
        auto error = KJ_ASSERT_NONNULL(JsValue(exception.getHandle(js)).tryCast<JsObject>());
        KJ_EXPECT(error.get(js, "name"_kj).toString(js) == "DataCloneError"_kj);
        KJ_EXPECT(error.get(js, "message"_kj).toString(js) ==
            "Deserialization failed: DOMException message is not a string"_kj);
      });
      KJ_EXPECT(js.global().get(js, "calls"_kj).toString(js) == "0"_kj);
    });
  });
}

}  // namespace
}  // namespace workerd::jsg::test
