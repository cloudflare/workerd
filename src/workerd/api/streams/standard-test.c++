#include "readable.h"
#include "standard.h"
#include "writable.h"

#include <workerd/jsg/jsg-test.h>
#include <workerd/jsg/jsg.h>
#include <workerd/jsg/observer.h>
#include <workerd/tests/test-fixture.h>

// These tests exercise the legacy C++ streams implementation directly, so they allocate the
// legacy ReadableStream / WritableStream rather than going through the JsReadableStream /
// JsWritableStream implementation dispatch.
// NOLINTBEGIN(workerd-legacy-stream-alloc)

namespace workerd::api {
namespace {

void preamble(auto callback) {
  TestFixture fixture;
  fixture.runInIoContext([&](const TestFixture::Environment& env) { callback(env.js); });
}

jsg::JsValue toBytes(jsg::Lock& js, kj::String str) {
  return jsg::JsUint8Array::create(js, str.asBytes());
}

jsg::JsBufferSource toBufferSource(jsg::Lock& js, kj::String str) {
  auto u8 = jsg::JsUint8Array::create(js, str.asBytes());
  return jsg::JsBufferSource(u8);
}

jsg::JsBufferSource toBufferSource(jsg::Lock& js, kj::Array<kj::byte> bytes) {
  auto u8 = jsg::JsUint8Array::create(js, bytes);
  return jsg::JsBufferSource(u8);
}

// ======================================================================================
// Happy Cases

KJ_TEST("ReadableStream read all text (value readable)") {
  preamble([](jsg::Lock& js) {
    uint checked = 0;
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        // Because we're using a value-based stream, two enqueue operations will
        // require at least three reads to complete: one for the first chunk, 'hello, ',
        // one for the second chunk, 'world!', and one to signal close.
        KJ_SWITCH_ONEOF(controller) {
          // Because we're using a value-based stream, two enqueue operations will
          // require at least three reads to complete: one for the first chunk, 'hello, ',
          // one for the second chunk, 'world!', and one to signal close.
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {
            checked++;
            c->enqueue(js, toBytes(js, kj::str("Hello, ")));
            c->enqueue(js, toBytes(js, kj::str("world!")));
            c->close(js);
            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {}
        }
        KJ_UNREACHABLE;
      }
      // Setting a highWaterMark of 0 means the pull function above will not be called
      // immediately on creation of the stream, but only when the first read in the
      // readall call below happens.
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    // Starts a read loop of javascript promises.
    auto promise =
        rs->getController().readAllText(js, 20).then(js, [&](jsg::Lock& js, kj::String&& text) {
      KJ_ASSERT(text == "Hello, world!"_kjc);
      checked++;
    });

    // Reading left the stream locked and disturbed
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());

    // Run the microtasks to completion. This should resolve the promise and
    // run it to completion. The test is buggy if it fails to do so.
    js.runMicrotasks();
    KJ_ASSERT(checked == 2);

    // Reading everything successfully should cause the stream to close.
    KJ_ASSERT(rs->getController().isClosed());

    // Add we should still be locked and disturbed.
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());
  });
}

KJ_TEST("ReadableStream read all text, rs ref held (value readable)") {
  preamble([](jsg::Lock& js) {
    uint checked = 0;
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        // Because we're using a value-based stream, two enqueue operations will
        // require at least three reads to complete: one for the first chunk, 'hello, ',
        // one for the second chunk, 'world!', and one to signal close.
        KJ_SWITCH_ONEOF(controller) {
          // Because we're using a value-based stream, two enqueue operations will
          // require at least three reads to complete: one for the first chunk, 'hello, ',
          // one for the second chunk, 'world!', and one to signal close.
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {
            checked++;
            c->enqueue(js, toBytes(js, kj::str("Hello, ")));
            c->enqueue(js, toBytes(js, kj::str("world!")));
            c->close(js);
            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {}
        }
        KJ_UNREACHABLE;
      }
      // Setting a highWaterMark of 0 means the pull function above will not be called
      // immediately on creation of the stream, but only when the first read in the
      // readall call below happens.
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    // Starts a read loop of javascript promises.
    auto promise =
        rs->getController().readAllText(js, 20).then(js, [&](jsg::Lock& js, kj::String&& text) {
      KJ_ASSERT(text == "Hello, world!"_kjc);
      checked++;
    });

    // Reading left the stream locked and disturbed
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());

    // Let's drop our ref to rs, things should still work as expected.
    { auto drop = kj::mv(rs); }

    // Run the microtasks to completion. This should resolve the promise and
    // run it to completion. The test is buggy if it fails to do so.
    js.runMicrotasks();
    KJ_ASSERT(checked == 2);
  });
}

KJ_TEST("ReadableStream read all text (byte readable)") {
  preamble([](jsg::Lock& js) {
    uint checked = 0;
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .type = kj::str("bytes"),
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        // Because we're using a value-based stream, two enqueue operations will
        // require at least three reads to complete: one for the first chunk, 'hello, ',
        // one for the second chunk, 'world!', and one to signal close.
        KJ_SWITCH_ONEOF(controller) {
          // Because we're using a value-based stream, two enqueue operations will
          // require at least three reads to complete: one for the first chunk, 'hello, ',
          // one for the second chunk, 'world!', and one to signal close.
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {
            checked++;
            c->enqueue(js, toBufferSource(js, kj::str("Hello, ")));
            c->enqueue(js, toBufferSource(js, kj::str("world!")));
            c->close(js);
            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {}
        }
        KJ_UNREACHABLE;
      }
      // Setting a highWaterMark of 0 means the pull function above will not be called
      // immediately on creation of the stream, but only when the first read in the
      // readall call below happens.
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    // Starts a read loop of javascript promises.
    auto promise =
        rs->getController().readAllText(js, 20).then(js, [&](jsg::Lock& js, kj::String&& text) {
      KJ_ASSERT(text == "Hello, world!"_kjc);
      checked++;
    });

    // Reading left the stream locked and disturbed
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());

    // Run the microtasks to completion. This should resolve the promise and
    // run it to completion. The test is buggy if it fails to do so.
    js.runMicrotasks();
    KJ_ASSERT(checked == 2);

    // Reading everything successfully should cause the stream to close.
    KJ_ASSERT(rs->getController().isClosed());

    // Add we should still be locked and disturbed.
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());
  });
}

KJ_TEST("ReadableStream detach of a readable stream hands its data to the new stream") {
  preamble([](jsg::Lock& js) {
    for (auto bytes: {false, true}) {
      uint checked = 0;
      auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
      // clang-format off
      rs->getController().setup(js, UnderlyingSource{
        .type = bytes ? kj::Maybe<kj::String>(kj::str("bytes")) : kj::none,
        .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
          checked++;
          KJ_SWITCH_ONEOF(controller) {
            KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {
              c->enqueue(js, toBytes(js, kj::str("Hello, world!")));
              c->close(js);
            }
            KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {
              c->enqueue(js, toBufferSource(js, kj::str("Hello, world!")));
              c->close(js);
            }
          }
          return js.resolvedPromise();
        }
      }, StreamQueuingStrategy{.highWaterMark = 0});
      // clang-format on

      auto detached = js.alloc<ReadableStream>(rs->getController().detach(js, false));
      KJ_ASSERT(rs->isLocked());
      KJ_ASSERT(rs->getController().isClosed());

      auto promise = detached->getController().readAllText(js, 20).then(
          js, [&](jsg::Lock& js, kj::String&& text) {
        KJ_ASSERT(text == "Hello, world!"_kjc);
        checked++;
      });
      js.runMicrotasks();
      KJ_ASSERT(checked == 2);
    }
  });
}

KJ_TEST("ReadableStream read all bytes (value readable)") {
  preamble([](jsg::Lock& js) {
    uint checked = 0;
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        // Because we're using a value-based stream, two enqueue operations will
        // require at least three reads to complete: one for the first chunk, 'hello, ',
        // one for the second chunk, 'world!', and one to signal close.
        KJ_SWITCH_ONEOF(controller) {
          // Because we're using a value-based stream, two enqueue operations will
          // require at least three reads to complete: one for the first chunk, 'hello, ',
          // one for the second chunk, 'world!', and one to signal close.
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {
            checked++;
            c->enqueue(js, toBytes(js, kj::str("Hello, ")));
            c->enqueue(js, toBytes(js, kj::str("world!")));
            c->close(js);
            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {}
        }
        KJ_UNREACHABLE;
      }
      // Setting a highWaterMark of 0 means the pull function above will not be called
      // immediately on creation of the stream, but only when the first read in the
      // readall call below happens.
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    // Starts a read loop of javascript promises.
    auto promise = rs->getController().readAllBytes(js, 20).then(
        js, [&](jsg::Lock& js, jsg::JsRef<jsg::JsArrayBuffer> text) {
      KJ_ASSERT(text.getHandle(js).asArrayPtr() == "Hello, world!"_kjb);
      checked++;
    });

    // Reading left the stream locked and disturbed
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());

    // Run the microtasks to completion. This should resolve the promise and
    // run it to completion. The test is buggy if it fails to do so.
    js.runMicrotasks();
    KJ_ASSERT(checked == 2);

    // Reading everything successfully should cause the stream to close.
    KJ_ASSERT(rs->getController().isClosed());

    // Add we should still be locked and disturbed.
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());
  });
}

KJ_TEST("ReadableStream read all bytes (byte readable)") {
  preamble([](jsg::Lock& js) {
    uint checked = 0;
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .type = kj::str("bytes"),
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        // Because we're using a value-based stream, two enqueue operations will
        // require at least three reads to complete: one for the first chunk, 'hello, ',
        // one for the second chunk, 'world!', and one to signal close.
        KJ_SWITCH_ONEOF(controller) {
          // Because we're using a value-based stream, two enqueue operations will
          // require at least three reads to complete: one for the first chunk, 'hello, ',
          // one for the second chunk, 'world!', and one to signal close.
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {
            checked++;
            c->enqueue(js, toBufferSource(js, kj::str("Hello, ")));
            c->enqueue(js, toBufferSource(js, kj::str("world!")));
            c->close(js);
            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {}
        }
        KJ_UNREACHABLE;
      }
      // Setting a highWaterMark of 0 means the pull function above will not be called
      // immediately on creation of the stream, but only when the first read in the
      // readall call below happens.
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    // Starts a read loop of javascript promises.
    auto promise = rs->getController().readAllBytes(js, 20).then(
        js, [&](jsg::Lock& js, jsg::JsRef<jsg::JsArrayBuffer> text) {
      KJ_ASSERT(text.getHandle(js).asArrayPtr() == "Hello, world!"_kjb);
      checked++;
    });

    // Reading left the stream locked and disturbed
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());

    // Run the microtasks to completion. This should resolve the promise and
    // run it to completion. The test is buggy if it fails to do so.
    js.runMicrotasks();
    KJ_ASSERT(checked == 2);

    // Reading everything successfully should cause the stream to close.
    KJ_ASSERT(rs->getController().isClosed());

    // Add we should still be locked and disturbed.
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());
  });
}

KJ_TEST("ReadableStream read all bytes (value readable, more reads)") {
  preamble([](jsg::Lock& js) {
    uint checked = 0;
    uint counter = 0;
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    auto chunks = kj::arr<kj::String>(kj::str("H"), kj::str("e"), kj::str("l"), kj::str("l"),
        kj::str("o"), kj::str(","), kj::str(" "), kj::str("w"), kj::str("o"), kj::str("r"),
        kj::str("l"), kj::str("d"), kj::str("!"));
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        // Because we're using a value-based stream, two enqueue operations will
        // require at least three reads to complete: one for the first chunk, 'hello, ',
        // one for the second chunk, 'world!', and one to signal close.
        KJ_SWITCH_ONEOF(controller) {
          // Because we're using a value-based stream, two enqueue operations will
          // require at least three reads to complete: one for the first chunk, 'hello, ',
          // one for the second chunk, 'world!', and one to signal close.
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {
            checked++;
            c->enqueue(js, toBytes(js, kj::mv(chunks[counter++])));
            if (counter == chunks.size()) {
              c->close(js);
            }

            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {}
        }
        KJ_UNREACHABLE;
      }
      // Setting a highWaterMark of 0 means the pull function above will not be called
      // immediately on creation of the stream, but only when the first read in the
      // readall call below happens.
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    // Starts a read loop of javascript promises.
    auto promise = rs->getController().readAllBytes(js, 20).then(
        js, [&](jsg::Lock& js, jsg::JsRef<jsg::JsArrayBuffer> text) {
      KJ_ASSERT(text.getHandle(js).asArrayPtr() == "Hello, world!"_kjb);
      checked++;
    });

    // Reading left the stream locked and disturbed
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());

    // Run the microtasks to completion. This should resolve the promise and
    // run it to completion. The test is buggy if it fails to do so.
    js.runMicrotasks();
    KJ_ASSERT(checked == 14);

    // Reading everything successfully should cause the stream to close.
    KJ_ASSERT(rs->getController().isClosed());

    // Add we should still be locked and disturbed.
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());
  });
}

KJ_TEST("ReadableStream read all bytes (byte readable, more reads)") {
  preamble([](jsg::Lock& js) {
    uint checked = 0;
    uint counter = 0;
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    auto chunks = kj::arr<kj::String>(kj::str("H"), kj::str("e"), kj::str("l"), kj::str("l"),
        kj::str("o"), kj::str(","), kj::str(" "), kj::str("w"), kj::str("o"), kj::str("r"),
        kj::str("l"), kj::str("d"), kj::str("!"));
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .type = kj::str("bytes"),
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        // Because we're using a value-based stream, two enqueue operations will
        // require at least three reads to complete: one for the first chunk, 'hello, ',
        // one for the second chunk, 'world!', and one to signal close.
        KJ_SWITCH_ONEOF(controller) {
          // Because we're using a value-based stream, two enqueue operations will
          // require at least three reads to complete: one for the first chunk, 'hello, ',
          // one for the second chunk, 'world!', and one to signal close.
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {
            checked++;
            c->enqueue(js, toBufferSource(js, kj::mv(chunks[counter++])));
            if (counter == chunks.size()) {
              c->close(js);
            }

            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {}
        }
        KJ_UNREACHABLE;
      }
      // Setting a highWaterMark of 0 means the pull function above will not be called
      // immediately on creation of the stream, but only when the first read in the
      // readall call below happens.
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    // Starts a read loop of javascript promises.
    auto promise = rs->getController().readAllBytes(js, 20).then(
        js, [&](jsg::Lock& js, jsg::JsRef<jsg::JsArrayBuffer> text) {
      KJ_ASSERT(text.getHandle(js).asArrayPtr() == "Hello, world!"_kjb);
      checked++;
    });

    // Reading left the stream locked and disturbed
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());

    // Run the microtasks to completion. This should resolve the promise and
    // run it to completion. The test is buggy if it fails to do so.
    js.runMicrotasks();
    KJ_ASSERT(checked == 14);

    // Reading everything successfully should cause the stream to close.
    KJ_ASSERT(rs->getController().isClosed());

    // Add we should still be locked and disturbed.
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());
  });
}

KJ_TEST("ReadableStream read all bytes (byte readable, large data)") {
  preamble([](jsg::Lock& js) {
    uint checked = 0;
    uint counter = 0;
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    static constexpr uint BASE = 4097;
    auto chunks = kj::arr<kj::Array<kj::byte>>(kj::heapArray<kj::byte>(BASE),
        kj::heapArray<kj::byte>(BASE * 2), kj::heapArray<kj::byte>(BASE * 4));
    chunks[0].asPtr().fill('A');
    chunks[1].asPtr().fill('B');
    chunks[2].asPtr().fill('C');
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .type = kj::str("bytes"),
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        // Because we're using a value-based stream, two enqueue operations will
        // require at least three reads to complete: one for the first chunk, 'hello, ',
        // one for the second chunk, 'world!', and one to signal close.
        KJ_SWITCH_ONEOF(controller) {
          // Because we're using a value-based stream, two enqueue operations will
          // require at least three reads to complete: one for the first chunk, 'hello, ',
          // one for the second chunk, 'world!', and one to signal close.
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {
            checked++;
            c->enqueue(js, toBufferSource(js, kj::mv(chunks[counter++])));
            if (counter == chunks.size()) {
              c->close(js);
            }

            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {}
        }
        KJ_UNREACHABLE;
      }
      // Setting a highWaterMark of 0 means the pull function above will not be called
      // immediately on creation of the stream, but only when the first read in the
      // readall call below happens.
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    // Starts a read loop of javascript promises.
    auto promise = rs->getController()
                       .readAllBytes(js, (BASE * 7) + 1)
                       .then(js, [&](jsg::Lock& js, jsg::JsRef<jsg::JsArrayBuffer> text) {
      kj::byte check[BASE * 7]{};
      kj::arrayPtr(check).first(BASE).fill('A');
      kj::arrayPtr(check).slice(BASE).first(BASE * 2).fill('B');
      kj::arrayPtr(check).slice(BASE * 3).fill('C');
      auto handle = text.getHandle(js);
      KJ_ASSERT(handle.size() == BASE * 7);
      KJ_ASSERT(handle.asArrayPtr() == check);
      checked++;
    });

    // Reading left the stream locked and disturbed
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());

    // Run the microtasks to completion. This should resolve the promise and
    // run it to completion. The test is buggy if it fails to do so.
    js.runMicrotasks();
    KJ_ASSERT(checked == 4);

    // Reading everything successfully should cause the stream to close.
    KJ_ASSERT(rs->getController().isClosed());

    // Add we should still be locked and disturbed.
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());
  });
}

// ======================================================================================
// Fail cases

KJ_TEST("ReadableStream read all bytes (value readable, wrong type)") {
  preamble([](jsg::Lock& js) {
    uint checked = 0;
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        // Because we're using a value-based stream, two enqueue operations will
        // require at least three reads to complete: one for the first chunk, 'hello, ',
        // one for the second chunk, 'world!', and one to signal close.
        KJ_SWITCH_ONEOF(controller) {
          // Because we're using a value-based stream, two enqueue operations will
          // require at least three reads to complete: one for the first chunk, 'hello, ',
          // one for the second chunk, 'world!', and one to signal close.
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {
            c->enqueue(js, js.str("wrong type"_kjc));
            checked++;
            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {}
        }
        KJ_UNREACHABLE;
      },
      .cancel = [&](jsg::Lock& js, auto reason) -> jsg::Promise<void> {
        KJ_ASSERT(kj::str(reason) == "TypeError: This ReadableStream did not return bytes.");
        checked++;
        return js.resolvedPromise();
      }
      // Setting a highWaterMark of 0 means the pull function above will not be called
      // immediately on creation of the stream, but only when the first read in the
      // readall call below happens.
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    // Starts a read loop of javascript promises.
    auto promise = rs->getController().readAllBytes(js, 20).then(js,
        [](jsg::Lock& js, jsg::JsRef<jsg::JsArrayBuffer> text) { KJ_UNREACHABLE; },
        [&](jsg::Lock& js, jsg::Value&& exception) {
      KJ_ASSERT(kj::str(exception.getHandle(js)) ==
          "TypeError: This ReadableStream did not return bytes.");
      checked++;
    });

    // Reading left the stream locked and disturbed
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());

    // Run the microtasks to completion. This should resolve the promise and
    // run it to completion. The test is buggy if it fails to do so.
    js.runMicrotasks();
    KJ_ASSERT(checked == 3);

    KJ_ASSERT(rs->getController().isClosedOrErrored());

    // Add we should still be locked and disturbed.
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());
  });
}

KJ_TEST("ReadableStream read all bytes (value readable, to many bytes)") {
  preamble([](jsg::Lock& js) {
    uint checked = 0;
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        // Because we're using a value-based stream, two enqueue operations will
        // require at least three reads to complete: one for the first chunk, 'hello, ',
        // one for the second chunk, 'world!', and one to signal close.
        KJ_SWITCH_ONEOF(controller) {
          // Because we're using a value-based stream, two enqueue operations will
          // require at least three reads to complete: one for the first chunk, 'hello, ',
          // one for the second chunk, 'world!', and one to signal close.
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {
            c->enqueue(js, toBytes(js, kj::str("123456789012345678901")));
            checked++;
            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {}
        }
        KJ_UNREACHABLE;
      }
      // Setting a highWaterMark of 0 means the pull function above will not be called
      // immediately on creation of the stream, but only when the first read in the
      // readall call below happens.
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    // Starts a read loop of javascript promises.
    auto promise = rs->getController().readAllBytes(js, 20).then(js,
        [](jsg::Lock& js, jsg::JsRef<jsg::JsArrayBuffer> text) { KJ_UNREACHABLE; },
        [&](jsg::Lock& js, jsg::Value&& exception) {
      KJ_ASSERT(kj::str(exception.getHandle(js)) == "TypeError: Memory limit exceeded before EOF.");
      checked++;
    });

    // Reading left the stream locked and disturbed
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());

    // Run the microtasks to completion. This should resolve the promise and
    // run it to completion. The test is buggy if it fails to do so.
    js.runMicrotasks();
    KJ_ASSERT(checked == 2);

    KJ_ASSERT(rs->getController().isClosedOrErrored());

    // Add we should still be locked and disturbed.
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());
  });
}

KJ_TEST("ReadableStream read all bytes (byte readable, to many bytes)") {
  preamble([](jsg::Lock& js) {
    uint checked = 0;
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .type = kj::str("bytes"),
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        // Because we're using a value-based stream, two enqueue operations will
        // require at least three reads to complete: one for the first chunk, 'hello, ',
        // one for the second chunk, 'world!', and one to signal close.
        KJ_SWITCH_ONEOF(controller) {
          // Because we're using a value-based stream, two enqueue operations will
          // require at least three reads to complete: one for the first chunk, 'hello, ',
          // one for the second chunk, 'world!', and one to signal close.
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {
            c->enqueue(js, toBufferSource(js, kj::str("123456789012345678901")));
            checked++;
            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {}
        }
        KJ_UNREACHABLE;
      }
      // Setting a highWaterMark of 0 means the pull function above will not be called
      // immediately on creation of the stream, but only when the first read in the
      // readall call below happens.
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    // Starts a read loop of javascript promises.
    auto promise = rs->getController().readAllBytes(js, 20).then(js,
        [](jsg::Lock& js, jsg::JsRef<jsg::JsArrayBuffer> text) { KJ_UNREACHABLE; },
        [&](jsg::Lock& js, jsg::Value&& exception) {
      KJ_ASSERT(kj::str(exception.getHandle(js)) == "TypeError: Memory limit exceeded before EOF.");
      checked++;
    });

    // Reading left the stream locked and disturbed
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());

    // Run the microtasks to completion. This should resolve the promise and
    // run it to completion. The test is buggy if it fails to do so.
    js.runMicrotasks();
    KJ_ASSERT(checked == 2);

    KJ_ASSERT(rs->getController().isClosedOrErrored());

    // Add we should still be locked and disturbed.
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());
  });
}

KJ_TEST("ReadableStream read all bytes (byte readable, failed read)") {
  preamble([](jsg::Lock& js) {
    uint checked = 0;
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .type = kj::str("bytes"),
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        checked++;
        return js.rejectedPromise<void>(js.error("boom"));
      }
      // Setting a highWaterMark of 0 means the pull function above will not be called
      // immediately on creation of the stream, but only when the first read in the
      // readall call below happens.
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    // Starts a read loop of javascript promises.
    auto promise = rs->getController().readAllBytes(js, 20).then(js,
        [](jsg::Lock& js, jsg::JsRef<jsg::JsArrayBuffer> text) { KJ_UNREACHABLE; },
        [&](jsg::Lock& js, jsg::Value&& exception) {
      KJ_ASSERT(kj::str(exception.getHandle(js)) == "Error: boom");
      checked++;
    });

    // Reading left the stream locked and disturbed
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());

    // Run the microtasks to completion. This should resolve the promise and
    // run it to completion. The test is buggy if it fails to do so.
    js.runMicrotasks();
    KJ_ASSERT(checked == 2);

    KJ_ASSERT(rs->getController().isClosedOrErrored());

    // Add we should still be locked and disturbed.
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());
  });
}

KJ_TEST("ReadableStream read all bytes (value readable, failed read)") {
  preamble([](jsg::Lock& js) {
    uint checked = 0;
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        checked++;
        return js.rejectedPromise<void>(js.error("boom"));
      }
      // Setting a highWaterMark of 0 means the pull function above will not be called
      // immediately on creation of the stream, but only when the first read in the
      // readall call below happens.
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    // Starts a read loop of javascript promises.
    auto promise = rs->getController().readAllBytes(js, 20).then(js,
        [](jsg::Lock& js, jsg::JsRef<jsg::JsArrayBuffer> text) { KJ_UNREACHABLE; },
        [&](jsg::Lock& js, jsg::Value&& exception) {
      KJ_ASSERT(kj::str(exception.getHandle(js)) == "Error: boom");
      checked++;
    });

    // Reading left the stream locked and disturbed
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());

    // Run the microtasks to completion. This should resolve the promise and
    // run it to completion. The test is buggy if it fails to do so.
    js.runMicrotasks();
    KJ_ASSERT(checked == 2);

    KJ_ASSERT(rs->getController().isClosedOrErrored());

    // Add we should still be locked and disturbed.
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());
  });
}

KJ_TEST("ReadableStream read all bytes (byte readable, failed start)") {
  preamble([](jsg::Lock& js) {
    uint checked = 0;
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .type = kj::str("bytes"),
      .start = [&](jsg::Lock& js, UnderlyingSource::Controller controller) -> jsg::Promise<void> {
        checked++;
        return js.rejectedPromise<void>(js.error("boom"));
      }
      // Setting a highWaterMark of 0 means the pull function above will not be called
      // immediately on creation of the stream, but only when the first read in the
      // readall call below happens.
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    // Starts a read loop of javascript promises.
    auto promise = rs->getController().readAllBytes(js, 20).then(js,
        [](jsg::Lock& js, jsg::JsRef<jsg::JsArrayBuffer> text) { KJ_UNREACHABLE; },
        [&](jsg::Lock& js, jsg::Value&& exception) {
      KJ_ASSERT(kj::str(exception.getHandle(js)) == "Error: boom");
      checked++;
    });

    // Reading left the stream locked and disturbed
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());

    // Run the microtasks to completion. This should resolve the promise and
    // run it to completion. The test is buggy if it fails to do so.
    js.runMicrotasks();
    KJ_ASSERT(checked == 2);

    KJ_ASSERT(rs->getController().isClosedOrErrored());

    // Add we should still be locked and disturbed.
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());
  });
}

KJ_TEST("ReadableStream read all bytes (byte readable, failed start 2)") {
  preamble([](jsg::Lock& js) {
    uint checked = 0;
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .type = kj::str("bytes"),
      .start = [&](jsg::Lock& js, UnderlyingSource::Controller controller) -> jsg::Promise<void> {
        checked++;
        JSG_FAIL_REQUIRE(Error, "boom");
      }
      // Setting a highWaterMark of 0 means the pull function above will not be called
      // immediately on creation of the stream, but only when the first read in the
      // readall call below happens.
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    // Starts a read loop of javascript promises.
    auto promise = rs->getController().readAllBytes(js, 20).then(js,
        [](jsg::Lock& js, jsg::JsRef<jsg::JsArrayBuffer> text) { KJ_UNREACHABLE; },
        [&](jsg::Lock& js, jsg::Value&& exception) {
      KJ_ASSERT(kj::str(exception.getHandle(js)) == "Error: boom");
      checked++;
    });

    // Reading left the stream locked and disturbed
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());

    // Run the microtasks to completion. This should resolve the promise and
    // run it to completion. The test is buggy if it fails to do so.
    js.runMicrotasks();
    KJ_ASSERT(checked == 2);

    KJ_ASSERT(rs->getController().isClosedOrErrored());

    // Add we should still be locked and disturbed.
    KJ_ASSERT(rs->isLocked());
    KJ_ASSERT(rs->isDisturbed());
  });
}

// ======================================================================================
// DrainingReader tests

KJ_TEST("DrainingReader basic creation and locking (value stream)") {
  preamble([](jsg::Lock& js) {
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    rs->getController().setup(js, UnderlyingSource{}, StreamQueuingStrategy{.highWaterMark = 0});

    // Stream should not be locked initially
    KJ_ASSERT(!rs->isLocked());

    // Create DrainingReader
    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      // Stream should now be locked
      KJ_ASSERT(rs->isLocked());
      KJ_ASSERT(reader->isAttached());

      // Release the lock
      reader->releaseLock(js);
      KJ_ASSERT(!rs->isLocked());
      KJ_ASSERT(!reader->isAttached());
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader cannot be created on locked stream") {
  preamble([](jsg::Lock& js) {
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    rs->getController().setup(js, UnderlyingSource{}, StreamQueuingStrategy{.highWaterMark = 0});

    // Create first reader to lock the stream
    KJ_IF_SOME(reader1, DrainingReader::create(js, *rs)) {
      KJ_ASSERT(rs->isLocked());

      // Try to create another reader - should fail
      auto maybeReader2 = DrainingReader::create(js, *rs);
      KJ_ASSERT(maybeReader2 == kj::none);

      reader1->releaseLock(js);
    } else {
      KJ_FAIL_ASSERT("Failed to create first DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader read drains buffered data (value stream)") {
  preamble([](jsg::Lock& js) {
    uint pullCount = 0;
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {
            pullCount++;
            if (pullCount == 1) {
              // First pull - enqueue multiple chunks
              c->enqueue(js, toBytes(js, kj::str("Hello, ")));
              c->enqueue(js, toBytes(js, kj::str("world!")));
            } else {
              // Second pull - close the stream
              c->close(js);
            }
            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {}
        }
        KJ_UNREACHABLE;
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      bool readCompleted = false;
      auto promise = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        // Should have drained both chunks
        KJ_ASSERT(result.chunks.size() == 2);
        KJ_ASSERT(kj::str(result.chunks[0].asChars()) == "Hello, ");
        KJ_ASSERT(kj::str(result.chunks[1].asChars()) == "world!");
        KJ_ASSERT(!result.done);  // Stream not closed yet
        readCompleted = true;
      });

      js.runMicrotasks();
      KJ_ASSERT(readCompleted);
      KJ_ASSERT(pullCount == 1);  // Only one pull needed

      reader->releaseLock(js);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader read drains buffered data (byte stream)") {
  preamble([](jsg::Lock& js) {
    uint pullCount = 0;
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .type = kj::str("bytes"),
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {}
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {
            pullCount++;
            if (pullCount == 1) {
              c->enqueue(js, toBufferSource(js, kj::str("Hello, ")));
              c->enqueue(js, toBufferSource(js, kj::str("world!")));
            } else {
              c->close(js);
            }
            return js.resolvedPromise();
          }
        }
        KJ_UNREACHABLE;
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      bool readCompleted = false;
      auto promise = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        // Should have drained both chunks
        KJ_ASSERT(result.chunks.size() == 2);
        KJ_ASSERT(kj::str(result.chunks[0].asChars()) == "Hello, ");
        KJ_ASSERT(kj::str(result.chunks[1].asChars()) == "world!");
        KJ_ASSERT(!result.done);
        readCompleted = true;
      });

      js.runMicrotasks();
      KJ_ASSERT(readCompleted);
      KJ_ASSERT(pullCount == 1);

      reader->releaseLock(js);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader read on closed stream returns done") {
  preamble([](jsg::Lock& js) {
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .start = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {
            c->close(js);
            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {}
        }
        KJ_UNREACHABLE;
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    js.runMicrotasks();

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      bool readCompleted = false;
      auto promise = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        KJ_ASSERT(result.chunks.size() == 0);
        KJ_ASSERT(result.done);
        readCompleted = true;
      });

      js.runMicrotasks();
      KJ_ASSERT(readCompleted);

      reader->releaseLock(js);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader read after releaseLock rejects") {
  preamble([](jsg::Lock& js) {
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    rs->getController().setup(js, UnderlyingSource{}, StreamQueuingStrategy{.highWaterMark = 0});

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      reader->releaseLock(js);

      bool readRejected = false;
      auto promise =
          reader->read(js).catch_(js, [&](jsg::Lock& js, jsg::Value reason) -> DrainingReadResult {
        readRejected = true;
        return DrainingReadResult{
          .chunks = kj::Array<kj::Array<kj::byte>>(),
          .done = true,
        };
      });

      js.runMicrotasks();
      KJ_ASSERT(readRejected);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader sync data then async pull waits") {
  // Test case: pull enqueues some data synchronously, then returns a pending promise.
  // The first draining read should get the sync data immediately.
  // A second draining read should wait for the async pull to complete.
  preamble([](jsg::Lock& js) {
    uint pullCount = 0;
    kj::Maybe<jsg::Promise<void>::Resolver> asyncResolver;
    kj::Maybe<jsg::Ref<ReadableStreamDefaultController>> savedController;

    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {
            pullCount++;
            if (pullCount == 1) {
              // First pull: enqueue data synchronously, but return async promise
              c->enqueue(js, toBytes(js, kj::str("sync-chunk")));
              // Return a promise that resolves later
              auto prp = js.newPromiseAndResolver<void>();
              asyncResolver = kj::mv(prp.resolver);
              savedController = c.addRef();
              return kj::mv(prp.promise);
            } else if (pullCount == 2) {
              // Second pull after async resolution: enqueue more data
              c->enqueue(js, toBytes(js, kj::str("async-chunk")));
              return js.resolvedPromise();
            }
            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {}
        }
        KJ_UNREACHABLE;
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      // First read - should get sync data immediately
      bool firstReadCompleted = false;
      auto promise1 = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        KJ_ASSERT(result.chunks.size() == 1);
        KJ_ASSERT(kj::str(result.chunks[0].asChars()) == "sync-chunk");
        KJ_ASSERT(!result.done);
        firstReadCompleted = true;
      });

      js.runMicrotasks();
      KJ_ASSERT(firstReadCompleted);
      KJ_ASSERT(pullCount == 1);  // Only first pull happened

      // Second read - should wait for async data
      bool secondReadCompleted = false;
      auto promise2 = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        // Should get the async chunk
        KJ_ASSERT(result.chunks.size() >= 1);
        KJ_ASSERT(kj::str(result.chunks[0].asChars()) == "async-chunk");
        KJ_ASSERT(!result.done);
        secondReadCompleted = true;
      });

      js.runMicrotasks();
      // Second read should NOT complete yet - still waiting for async pull
      KJ_ASSERT(!secondReadCompleted);

      // Now resolve the async pull
      KJ_ASSERT_NONNULL(asyncResolver).resolve(js);
      js.runMicrotasks();

      // Now second read should complete
      KJ_ASSERT(secondReadCompleted);
      KJ_ASSERT(pullCount == 2);

      reader->releaseLock(js);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader with fully async pull") {
  // Test case: pull returns a promise without enqueueing anything synchronously.
  // The draining read should wait for the pull to complete and then get the data.
  preamble([](jsg::Lock& js) {
    uint pullCount = 0;
    kj::Maybe<jsg::Promise<void>::Resolver> asyncResolver;
    kj::Maybe<jsg::Ref<ReadableStreamDefaultController>> savedController;

    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {
            pullCount++;
            // Return a promise and save the controller - will enqueue data when resolved
            auto prp = js.newPromiseAndResolver<void>();
            asyncResolver = kj::mv(prp.resolver);
            savedController = c.addRef();
            return kj::mv(prp.promise);
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {}
        }
        KJ_UNREACHABLE;
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      bool readCompleted = false;
      auto promise = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        KJ_ASSERT(result.chunks.size() == 1);
        KJ_ASSERT(kj::str(result.chunks[0].asChars()) == "async-data");
        KJ_ASSERT(!result.done);
        readCompleted = true;
      });

      js.runMicrotasks();
      // Read should NOT complete yet - waiting for async pull
      KJ_ASSERT(!readCompleted);
      KJ_ASSERT(pullCount == 1);

      // Enqueue data and resolve the pull
      KJ_ASSERT_NONNULL(savedController)->enqueue(js, toBytes(js, kj::str("async-data")));
      KJ_ASSERT_NONNULL(asyncResolver).resolve(js);
      js.runMicrotasks();

      // Now read should complete
      KJ_ASSERT(readCompleted);

      reader->releaseLock(js);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader byte stream with async pull") {
  // Test async behavior with byte streams
  preamble([](jsg::Lock& js) {
    uint pullCount = 0;
    kj::Maybe<jsg::Promise<void>::Resolver> asyncResolver;
    kj::Maybe<jsg::Ref<ReadableByteStreamController>> savedController;

    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .type = kj::str("bytes"),
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {}
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {
            pullCount++;
            if (pullCount == 1) {
              // Enqueue sync data but return async
              c->enqueue(js, toBufferSource(js, kj::str("sync-bytes")));
              auto prp = js.newPromiseAndResolver<void>();
              asyncResolver = kj::mv(prp.resolver);
              savedController = c.addRef();
              return kj::mv(prp.promise);
            }
            return js.resolvedPromise();
          }
        }
        KJ_UNREACHABLE;
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      // First read gets sync data
      bool firstReadCompleted = false;
      auto promise1 = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        KJ_ASSERT(result.chunks.size() == 1);
        KJ_ASSERT(kj::str(result.chunks[0].asChars()) == "sync-bytes");
        KJ_ASSERT(!result.done);
        firstReadCompleted = true;
      });

      js.runMicrotasks();
      KJ_ASSERT(firstReadCompleted);

      // Resolve async pull to allow future pulls
      KJ_ASSERT_NONNULL(asyncResolver).resolve(js);
      js.runMicrotasks();

      reader->releaseLock(js);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader multiple sync chunks then close") {
  // Test: Multiple sync chunks followed by close in the same pull
  preamble([](jsg::Lock& js) {
    uint pullCount = 0;
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {
            pullCount++;
            // Enqueue multiple chunks then close
            c->enqueue(js, toBytes(js, kj::str("chunk1")));
            c->enqueue(js, toBytes(js, kj::str("chunk2")));
            c->enqueue(js, toBytes(js, kj::str("chunk3")));
            c->close(js);
            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {}
        }
        KJ_UNREACHABLE;
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      bool readCompleted = false;
      auto promise = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        // Should get all 3 chunks and done=true
        KJ_ASSERT(result.chunks.size() == 3);
        KJ_ASSERT(kj::str(result.chunks[0].asChars()) == "chunk1");
        KJ_ASSERT(kj::str(result.chunks[1].asChars()) == "chunk2");
        KJ_ASSERT(kj::str(result.chunks[2].asChars()) == "chunk3");
        KJ_ASSERT(result.done);
        readCompleted = true;
      });

      js.runMicrotasks();
      KJ_ASSERT(readCompleted);
      KJ_ASSERT(pullCount == 1);

      reader->releaseLock(js);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader read from teed branches") {
  // Test: DrainingReader works correctly on both branches of a teed stream
  preamble([](jsg::Lock& js) {
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {
            c->enqueue(js, toBytes(js, kj::str("chunk1")));
            c->enqueue(js, toBytes(js, kj::str("chunk2")));
            c->close(js);
            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {}
        }
        KJ_UNREACHABLE;
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    // Tee the stream into two branches
    auto branches = rs->tee(js);
    KJ_ASSERT(branches.size() == 2);
    auto& branch1 = branches[0];
    auto& branch2 = branches[1];

    // Create DrainingReader on branch1
    KJ_IF_SOME(reader1, DrainingReader::create(js, *branch1)) {
      bool read1Completed = false;
      auto promise1 = reader1->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        KJ_ASSERT(result.chunks.size() == 2);
        KJ_ASSERT(kj::str(result.chunks[0].asChars()) == "chunk1");
        KJ_ASSERT(kj::str(result.chunks[1].asChars()) == "chunk2");
        KJ_ASSERT(result.done);
        read1Completed = true;
      });

      js.runMicrotasks();
      KJ_ASSERT(read1Completed, "Branch1 read should complete");

      reader1->releaseLock(js);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader for branch1");
    }

    // Create DrainingReader on branch2 - should get the same data
    KJ_IF_SOME(reader2, DrainingReader::create(js, *branch2)) {
      bool read2Completed = false;
      auto promise2 = reader2->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        KJ_ASSERT(result.chunks.size() == 2);
        KJ_ASSERT(kj::str(result.chunks[0].asChars()) == "chunk1");
        KJ_ASSERT(kj::str(result.chunks[1].asChars()) == "chunk2");
        KJ_ASSERT(result.done);
        read2Completed = true;
      });

      js.runMicrotasks();
      KJ_ASSERT(read2Completed, "Branch2 read should complete");

      reader2->releaseLock(js);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader for branch2");
    }
  });
}

KJ_TEST("DrainingReader read from byte stream with BYOB support") {
  // Test: DrainingReader works correctly with byte streams (which support BYOB reads)
  // even though DrainingReader itself uses a default reader. This tests that closing
  // the controller synchronously during draining works correctly - the controller's
  // close triggers doClose() which must be deferred while onConsumerWantsData is active.
  preamble([](jsg::Lock& js) {
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .type = kj::str("bytes"),
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {}
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {
            // Enqueue multiple byte chunks - verifies DrainingReader handles
            // byte stream chunks correctly and preserves order
            c->enqueue(js, toBufferSource(js, kj::str("byob-chunk1")));
            c->enqueue(js, toBufferSource(js, kj::str("byob-chunk2")));
            c->enqueue(js, toBufferSource(js, kj::str("byob-chunk3")));
            // Close synchronously - this tests that the fix for use-after-free works.
            // Without the fix, this would cause ByteReadable to be destroyed while
            // onConsumerWantsData is still on the stack.
            c->close(js);
            return js.resolvedPromise();
          }
        }
        KJ_UNREACHABLE;
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    // Use DrainingReader (which uses default reader) to drain the BYOB-capable byte stream
    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      bool readCompleted = false;
      auto promise = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        // Should successfully drain all byte chunks in order
        KJ_ASSERT(result.chunks.size() == 3, "Should get 3 chunks");
        KJ_ASSERT(kj::str(result.chunks[0].asChars()) == "byob-chunk1");
        KJ_ASSERT(kj::str(result.chunks[1].asChars()) == "byob-chunk2");
        KJ_ASSERT(kj::str(result.chunks[2].asChars()) == "byob-chunk3");
        KJ_ASSERT(result.done);  // Stream closed, so done should be true
        readCompleted = true;
      });

      js.runMicrotasks();
      KJ_ASSERT(readCompleted);

      reader->releaseLock(js);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader error during pull in value stream") {
  // Test: Calling controller.error() synchronously inside pull during a draining
  // read must not cause a use-after-free. The pull callback transitions the
  // ConsumerImpl from Ready→Errored which destroys the Ready struct (and its
  // RingBuffer). The drainingRead loop must detect this and stop.
  preamble([](jsg::Lock& js) {
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {
            c->enqueue(js, toBytes(js, kj::str("before-error")));
            c->error(js, js.error("deliberate error"));
            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {}
        }
        KJ_UNREACHABLE;
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      bool readCompleted = false;
      auto promise = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        KJ_FAIL_ASSERT("Should have rejected, not resolved");
      }, [&](jsg::Lock& js, jsg::Value&& err) {
        // The draining read should reject with the error from controller.error().
        readCompleted = true;
      });

      js.runMicrotasks();
      KJ_ASSERT(readCompleted, "Read should have completed with rejection");

      reader->releaseLock(js);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader error during pull in byte stream") {
  // Test: Same as above but for byte streams (ByteQueue path).
  preamble([](jsg::Lock& js) {
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .type = kj::str("bytes"),
      .pull = [](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {}
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {
            c->enqueue(js, toBufferSource(js, kj::str("before-error")));
            c->error(js, js.error("deliberate error"));
            return js.resolvedPromise();
          }
        }
        KJ_UNREACHABLE;
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      bool readCompleted = false;
      auto promise = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        KJ_FAIL_ASSERT("Should have rejected, not resolved");
      }, [&](jsg::Lock& js, jsg::Value&& err) { readCompleted = true; });

      js.runMicrotasks();
      KJ_ASSERT(readCompleted, "Read should have completed with rejection");

      reader->releaseLock(js);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader read from stream with transform-like pattern") {
  // Test: DrainingReader works correctly with a stream that simulates the
  // TransformStream pattern where data is written to writable and read from readable
  preamble([](jsg::Lock& js) {
    // Create a stream where the controller is stored and chunks are enqueued asynchronously
    // (simulating how TransformStream's readable side receives transformed data)
    kj::Maybe<jsg::Ref<ReadableStreamDefaultController>> savedController;
    bool startResolved = false;

    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .start = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {
            savedController = c.addRef();
            startResolved = true;
            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {}
        }
        KJ_UNREACHABLE;
      },
      .pull = [](jsg::Lock& js, UnderlyingSource::Controller controller) {
        // No-op pull - data comes from external enqueue calls (like transform writes)
        return js.resolvedPromise();
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    js.runMicrotasks();
    KJ_ASSERT(startResolved, "Stream should have started");

    auto& controller = KJ_ASSERT_NONNULL(savedController, "Controller should be saved");

    // Simulate TransformStream write->transform->enqueue pattern
    // Enqueue transformed chunks (like what TransformStream's transform callback would do)
    controller->enqueue(js, toBytes(js, kj::str("transformed-a")));
    controller->enqueue(js, toBytes(js, kj::str("transformed-b")));

    // Create DrainingReader to drain all buffered transformed data
    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      bool readCompleted = false;
      auto promise = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        // Should drain all enqueued chunks
        KJ_ASSERT(result.chunks.size() == 2);
        KJ_ASSERT(kj::str(result.chunks[0].asChars()) == "transformed-a");
        KJ_ASSERT(kj::str(result.chunks[1].asChars()) == "transformed-b");
        KJ_ASSERT(!result.done);  // Stream not closed yet
        readCompleted = true;
      });

      js.runMicrotasks();
      KJ_ASSERT(readCompleted);

      // Simulate more data being written/transformed
      controller->enqueue(js, toBytes(js, kj::str("transformed-c")));
      controller->close(js);

      bool finalReadCompleted = false;
      auto finalPromise =
          reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        KJ_ASSERT(result.chunks.size() == 1);
        KJ_ASSERT(kj::str(result.chunks[0].asChars()) == "transformed-c");
        KJ_ASSERT(result.done);  // Stream now closed
        finalReadCompleted = true;
      });

      js.runMicrotasks();
      KJ_ASSERT(finalReadCompleted);

      reader->releaseLock(js);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader cancel while read is pending (value stream)") {
  // Test: Calling cancel() on the reader while a read() is pending should
  // cause the pending read to reject and the stream to be canceled.
  preamble([](jsg::Lock& js) {
    kj::Maybe<jsg::Promise<void>::Resolver> asyncResolver;
    bool cancelCalled = false;

    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        // Return a pending promise to keep the read waiting
        auto prp = js.newPromiseAndResolver<void>();
        asyncResolver = kj::mv(prp.resolver);
        return kj::mv(prp.promise);
      },
      .cancel = [&](jsg::Lock& js, auto reason) -> jsg::Promise<void> {
        cancelCalled = true;
        KJ_ASSERT(kj::str(reason) == "canceled by reader");
        return js.resolvedPromise();
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      // Start a read that will be pending (waiting for async pull)
      bool readRejected = false;
      bool readResolved = false;
      auto readPromise = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        readResolved = true;
      }, [&](jsg::Lock& js, jsg::Value&& reason) { readRejected = true; });

      js.runMicrotasks();
      // Read should still be pending - waiting for async pull
      KJ_ASSERT(!readResolved);
      KJ_ASSERT(!readRejected);

      // Now cancel while read is pending
      bool cancelResolved = false;
      auto cancelPromise =
          reader->cancel(js, js.str("canceled by reader"_kjc)).then(js, [&](jsg::Lock& js) {
        cancelResolved = true;
      });

      js.runMicrotasks();

      // Cancel should have completed
      KJ_ASSERT(cancelResolved, "cancel() should resolve");
      KJ_ASSERT(cancelCalled, "underlying source cancel should be called");

      // The pending read should have been rejected or resolved with done
      KJ_ASSERT(readResolved || readRejected, "pending read should complete after cancel");

      // Stream should be in closed/errored state
      KJ_ASSERT(rs->getController().isClosedOrErrored());
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader cancel while read is pending (byte stream)") {
  // Test: Same as above but with byte stream
  preamble([](jsg::Lock& js) {
    kj::Maybe<jsg::Promise<void>::Resolver> asyncResolver;
    bool cancelCalled = false;

    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .type = kj::str("bytes"),
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        // Return a pending promise to keep the read waiting
        auto prp = js.newPromiseAndResolver<void>();
        asyncResolver = kj::mv(prp.resolver);
        return kj::mv(prp.promise);
      },
      .cancel = [&](jsg::Lock& js, auto reason) -> jsg::Promise<void> {
        cancelCalled = true;
        KJ_ASSERT(kj::str(reason) == "canceled by reader");
        return js.resolvedPromise();
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      // Start a read that will be pending
      bool readRejected = false;
      bool readResolved = false;
      auto readPromise = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        readResolved = true;
      }, [&](jsg::Lock& js, jsg::Value&& reason) { readRejected = true; });

      js.runMicrotasks();
      KJ_ASSERT(!readResolved);
      KJ_ASSERT(!readRejected);

      // Cancel while read is pending
      bool cancelResolved = false;
      auto cancelPromise =
          reader->cancel(js, js.str("canceled by reader"_kjc)).then(js, [&](jsg::Lock& js) {
        cancelResolved = true;
      });

      js.runMicrotasks();

      KJ_ASSERT(cancelResolved, "cancel() should resolve");
      KJ_ASSERT(cancelCalled, "underlying source cancel should be called");
      KJ_ASSERT(readResolved || readRejected, "pending read should complete after cancel");
      KJ_ASSERT(rs->getController().isClosedOrErrored());
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader cancel while read is pending with buffered data") {
  // Test: Cancel while read is pending, but there's already some buffered data.
  // The buffered data should be discarded and the stream canceled.
  preamble([](jsg::Lock& js) {
    kj::Maybe<jsg::Promise<void>::Resolver> asyncResolver;
    kj::Maybe<jsg::Ref<ReadableStreamDefaultController>> savedController;
    bool cancelCalled = false;

    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {
            // Enqueue some data synchronously
            c->enqueue(js, toBytes(js, kj::str("buffered-data")));
            savedController = c.addRef();
            // But return a pending promise (more data coming)
            auto prp = js.newPromiseAndResolver<void>();
            asyncResolver = kj::mv(prp.resolver);
            return kj::mv(prp.promise);
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {}
        }
        KJ_UNREACHABLE;
      },
      .cancel = [&](jsg::Lock& js, auto reason) -> jsg::Promise<void> {
        cancelCalled = true;
        return js.resolvedPromise();
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      // First read gets the buffered data
      bool firstReadCompleted = false;
      auto readPromise1 =
          reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        KJ_ASSERT(result.chunks.size() == 1);
        KJ_ASSERT(kj::str(result.chunks[0].asChars()) == "buffered-data");
        KJ_ASSERT(!result.done);
        firstReadCompleted = true;
      });

      js.runMicrotasks();
      KJ_ASSERT(firstReadCompleted);

      // Second read will be pending (waiting for async pull resolution)
      bool secondReadRejected = false;
      bool secondReadResolved = false;
      auto readPromise2 = reader->read(js).then(js,
          [&](jsg::Lock& js, DrainingReadResult&& result) { secondReadResolved = true; },
          [&](jsg::Lock& js, jsg::Value&& reason) { secondReadRejected = true; });

      js.runMicrotasks();
      KJ_ASSERT(!secondReadResolved);
      KJ_ASSERT(!secondReadRejected);

      // Cancel while second read is pending
      bool cancelResolved = false;
      auto cancelPromise =
          reader->cancel(js, js.str("cancel reason"_kjc)).then(js, [&](jsg::Lock& js) {
        cancelResolved = true;
      });

      js.runMicrotasks();

      KJ_ASSERT(cancelResolved);
      KJ_ASSERT(cancelCalled);
      KJ_ASSERT(secondReadResolved || secondReadRejected);
      KJ_ASSERT(rs->getController().isClosedOrErrored());
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader cancel while read pending - UAF safety (value stream)") {
  // This test specifically exercises the potential UAF scenario where:
  // 1. A draining read creates a promise with lambdas capturing `this` (the Consumer)
  // 2. Cancel is called, which rejects the pending read (scheduling the error lambda)
  // 3. doClose() destroys the Consumer
  // 4. The error lambda runs and must NOT access the destroyed Consumer
  //
  // The lambdas in ValueQueue::Consumer::drainingRead capture `this` to clear
  // hasPendingDrainingRead. If the Consumer is destroyed before the lambda runs,
  // this would be a use-after-free.
  preamble([](jsg::Lock& js) {
    kj::Maybe<jsg::Promise<void>::Resolver> asyncResolver;
    bool cancelCalled = false;
    bool pullCalled = false;

    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        pullCalled = true;
        // Return a pending promise - this keeps the read waiting
        auto prp = js.newPromiseAndResolver<void>();
        asyncResolver = kj::mv(prp.resolver);
        return kj::mv(prp.promise);
      },
      .cancel = [&](jsg::Lock& js, auto reason) -> jsg::Promise<void> {
        cancelCalled = true;
        return js.resolvedPromise();
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      // Start a draining read - this will:
      // 1. Call pull (which returns pending promise)
      // 2. Queue a ReadRequest
      // 3. Return a promise with lambdas capturing `this` (the Consumer)
      bool readRejected = false;
      bool readResolved = false;
      auto readPromise = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        readResolved = true;
      }, [&](jsg::Lock& js, jsg::Value&& reason) {
        // This error handler runs after cancel rejects the pending read.
        // The lambda in drainingRead also runs to clear hasPendingDrainingRead.
        // If that lambda accesses a destroyed Consumer, we have UAF.
        readRejected = true;
      });

      js.runMicrotasks();
      KJ_ASSERT(pullCalled, "pull should have been called");
      KJ_ASSERT(!readResolved);
      KJ_ASSERT(!readRejected);

      // Now cancel. This will:
      // 1. Call cancelPendingReads() which rejects the ReadRequest
      // 2. The rejection schedules the error lambda as a microtask
      // 3. doClose() runs (via KJ_DEFER) and may destroy the Consumer
      // 4. Microtasks run - the error lambda in drainingRead accesses `this`
      //
      // If `this` is destroyed before the lambda runs, we have UAF.
      bool cancelResolved = false;
      auto cancelPromise =
          reader->cancel(js, js.str("cancel for UAF test"_kjc)).then(js, [&](jsg::Lock& js) {
        cancelResolved = true;
      });

      // Run microtasks - this is where UAF would occur if the bug exists
      js.runMicrotasks();

      KJ_ASSERT(cancelResolved, "cancel should resolve");
      KJ_ASSERT(cancelCalled, "underlying source cancel should be called");
      KJ_ASSERT(readResolved || readRejected, "read should complete after cancel");
      KJ_ASSERT(rs->getController().isClosedOrErrored(), "stream should be closed/errored");
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader cancel while read pending - UAF safety (byte stream)") {
  // Same test as above but for byte streams (ByteQueue::Consumer)
  preamble([](jsg::Lock& js) {
    kj::Maybe<jsg::Promise<void>::Resolver> asyncResolver;
    bool cancelCalled = false;
    bool pullCalled = false;

    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .type = kj::str("bytes"),
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        pullCalled = true;
        auto prp = js.newPromiseAndResolver<void>();
        asyncResolver = kj::mv(prp.resolver);
        return kj::mv(prp.promise);
      },
      .cancel = [&](jsg::Lock& js, auto reason) -> jsg::Promise<void> {
        cancelCalled = true;
        return js.resolvedPromise();
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      bool readRejected = false;
      bool readResolved = false;
      auto readPromise = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        readResolved = true;
      }, [&](jsg::Lock& js, jsg::Value&& reason) { readRejected = true; });

      js.runMicrotasks();
      KJ_ASSERT(pullCalled);
      KJ_ASSERT(!readResolved);
      KJ_ASSERT(!readRejected);

      bool cancelResolved = false;
      auto cancelPromise =
          reader->cancel(js, js.str("cancel for UAF test"_kjc)).then(js, [&](jsg::Lock& js) {
        cancelResolved = true;
      });

      js.runMicrotasks();

      KJ_ASSERT(cancelResolved);
      KJ_ASSERT(cancelCalled);
      KJ_ASSERT(readResolved || readRejected);
      KJ_ASSERT(rs->getController().isClosedOrErrored());
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

// ======================================================================================
// Execution Termination Tests

// Test that execution termination during a read doesn't cause an assertion failure.
// This tests the fix for the production error:
// "expected !js.v8Isolate->IsExecutionTerminating()"
//
// Note: This test verifies that if IsExecutionTerminating() is true after readCallback()
// returns, we handle it gracefully instead of asserting. However, actually triggering
// the termination check in the exact right spot in a unit test is difficult because
// V8 only checks the termination flag during JS execution, not during C++ callbacks.
// The production scenario occurs when the termination happens during actual JS execution
// inside readCallback() (e.g., user's pull function runs too long).
KJ_TEST("ReadableStream handles execution termination during read") {
  preamble([](jsg::Lock& js) {
    // We need to handle termination at this level because the context scope
    // will propagate the termination exception.
    // NOLINTNEXTLINE(custom-raw-v8-trycatch): test: catches the termination it injects.
    v8::TryCatch outerTryCatch(js.v8Isolate);
    bool testCompleted = false;

    try {
      // NOLINTNEXTLINE(custom-raw-v8-trycatch): test: catches the termination it injects.
      v8::TryCatch tryCatch(js.v8Isolate);

      auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());

      // Set up a stream where the pull callback terminates execution
      rs->getController().setup(js,
          UnderlyingSource{
            .pull =
                [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        // Terminate execution - this simulates CPU time limit exceeded
        js.terminateNextExecution();

        // Force V8 to check the termination flag by doing JS work.
        // This is similar to what terminateExecutionNow() does.
        jsg::check(v8::JSON::Stringify(js.v8Context(), js.str("test"_kj)));

        // We shouldn't get here - termination should have been triggered
        return js.resolvedPromise();
      },
          },
          StreamQueuingStrategy{.highWaterMark = 0});

      // Start a read - this will call pull which terminates execution
      auto promise = rs->getController().readAllText(js, 100);

      // Run microtasks - this will propagate the termination
      js.runMicrotasks();

      // If we get here without the assertion failing, the fix works
      testCompleted = true;
    } catch (jsg::JsExceptionThrown&) {
      // Expected - execution was terminated
      // The important thing is we didn't hit the assertion failure
      testCompleted = true;
    }

    // Cancel termination so cleanup can proceed
    if (js.v8Isolate->IsExecutionTerminating()) {
      js.v8Isolate->CancelTerminateExecution();
    }

    // The test passes if we got here without an assertion failure
    KJ_ASSERT(testCompleted, "Test did not complete as expected");
  });
}

// Erroring the destination of a pipe while its read is pending cancels the source. If execution
// is terminated inside the source's cancel algorithm, the exception escapes after the source has
// been released but before the destination's pipe lock is. Canceling the source has already
// closed it, so the pending read then resolves done and re-enters the pipe loop, which must not
// touch the released source.
KJ_TEST("WritableStream pipe survives termination in the source's cancel algorithm") {
  preamble([](jsg::Lock& js) {
    // NOLINTNEXTLINE(custom-raw-v8-trycatch): test: catches the termination it injects.
    v8::TryCatch outerTryCatch(js.v8Isolate);

    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .cancel = [](jsg::Lock& js, jsg::JsValue reason) -> jsg::Promise<void> {
        js.terminateNextExecution();
        // V8 only notices the termination while running JS.
        jsg::check(v8::JSON::Stringify(js.v8Context(), js.str("test"_kj)));
        return js.resolvedPromise();
      },
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    kj::Maybe<jsg::Ref<WritableStreamDefaultController>> sinkController;
    auto ws = js.alloc<WritableStream>(newWritableStreamJsController());
    // clang-format off
    ws->getController().setup(js, UnderlyingSink{
      .start = [&](jsg::Lock& js, UnderlyingSink::Controller controller) -> jsg::Promise<void> {
        sinkController = kj::mv(controller);
        return js.resolvedPromise();
      },
    }, StreamQueuingStrategy{});
    // clang-format on

    bool pipeRejected = false;
    auto pipe = rs->pipeTo(js, ws.addRef(), PipeToOptions{}).then(js, [](jsg::Lock& js) {
    }, [&](jsg::Lock& js, jsg::Value reason) { pipeRejected = true; });
    // Let the pipe loop issue its read, which stays pending since the source never enqueues.
    js.runMicrotasks();
    KJ_ASSERT(!pipeRejected);

    try {
      KJ_ASSERT_NONNULL(sinkController)->error(js, js.str("sink error"_kj));
      KJ_FAIL_ASSERT("expected the source's cancel algorithm to terminate execution");
    } catch (jsg::JsExceptionThrown&) {}
    js.v8Isolate->CancelTerminateExecution();

    js.runMicrotasks();
    KJ_ASSERT(pipeRejected);
    KJ_ASSERT(!ws->isLocked());
  });
}

KJ_TEST("ReadableStream async iterator survives GC while return() is settling") {
  preamble([](jsg::Lock& js) {
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    rs->getController().setup(js, UnderlyingSource{}, StreamQueuingStrategy{});

    auto iterator = rs->values(js, kj::none);
    // Give the iterator a wrapper so that GC traces it.
    auto& handler = KJ_ASSERT_NONNULL(
        js.tryGetTypeHandler<jsg::Ref<ReadableStream::ReadableStreamAsyncIterator>>());
    handler.wrap(js, iterator.addRef());
    auto promise = iterator->return_(js, kj::none);
    // return() has taken the reader, but the iterator stays unfinished until its microtasks run.
    js.v8Isolate->LowMemoryNotification();

    bool done = false;
    promise.then(js, [&](jsg::Lock& js, auto next) { done = next.done; });
    js.runMicrotasks();
    KJ_ASSERT(done);
    KJ_ASSERT(!rs->isLocked());
  });
}

KJ_TEST("ReadableStream async iterator does not root its reader") {
  preamble([](jsg::Lock& js) {
    v8::Global<v8::Object> weakIterator;
    {
      v8::HandleScope handleScope(js.v8Isolate);
      auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
      rs->getController().setup(js, UnderlyingSource{}, StreamQueuingStrategy{});
      auto& streamHandler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<ReadableStream>>());
      auto stream = jsg::JsObject(streamHandler.wrap(js, rs.addRef()).As<v8::Object>());

      auto& iteratorHandler = KJ_ASSERT_NONNULL(
          js.tryGetTypeHandler<jsg::Ref<ReadableStream::ReadableStreamAsyncIterator>>());
      auto iterator = iteratorHandler.wrap(js, rs->values(js, kj::none)).As<v8::Object>();
      // Cycle: iterator -> reader -> stream -> iterator. Only tracing the reader lets GC see it.
      stream.set(js, "iterator"_kj, jsg::JsValue(iterator));
      weakIterator.Reset(js.v8Isolate, iterator);
      weakIterator.SetWeak();
    }
    js.v8Isolate->LowMemoryNotification();
    KJ_ASSERT(weakIterator.IsEmpty());
  });
}

KJ_TEST("ReadableStream async iterator survives return() from inside pull()") {
  preamble([](jsg::Lock& js) {
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    kj::Maybe<ReadableStream::ReadableStreamAsyncIterator&> iterator;
    kj::Maybe<jsg::Promise<ReadableStream::ReadableStreamAsyncIterator::Next>> returned;
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [&](jsg::Lock& js, auto controller) {
        returned = KJ_ASSERT_NONNULL(iterator).return_(js, kj::none);
        return js.resolvedPromise();
      },
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on
    js.runMicrotasks();

    auto ref = rs->values(js, kj::none);
    iterator = *ref;
    bool nextDone = false;
    auto next = ref->next(js).then(js, [&](jsg::Lock& js, auto result) { nextDone = result.done; });
    KJ_ASSERT(returned != kj::none);
    js.runMicrotasks();
    KJ_ASSERT(nextDone);
    KJ_ASSERT(!rs->isLocked());
  });
}

KJ_TEST("ReadableStream survives its pipe being released during pull") {
  preamble([](jsg::Lock& js) {
    kj::Maybe<jsg::Ref<WritableStreamDefaultController>> sinkController;
    auto ws = js.alloc<WritableStream>(newWritableStreamJsController());
    // clang-format off
    ws->getController().setup(js, UnderlyingSink{
      .start = [&](jsg::Lock& js, UnderlyingSink::Controller controller) -> jsg::Promise<void> {
        sinkController = kj::mv(controller);
        return js.resolvedPromise();
      },
    }, StreamQueuingStrategy{});
    // clang-format on
    // Let the sink start, so that erroring it below tears the pipe down synchronously.
    js.runMicrotasks();

    uint pulls = 0;
    bool released = false;
    bool pipeSettled = false;
    kj::Maybe<jsg::Promise<void>> pipe;
    {
      auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
      // clang-format off
      rs->getController().setup(js, UnderlyingSource{
        .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
          if (pulls++ == 0) {
            KJ_ASSERT_NONNULL(controller.tryGet<jsg::Ref<ReadableStreamDefaultController>>())
                ->enqueue(js, js.str("chunk"_kj));
          } else {
            // Erroring the destination releases the pipe, dropping the pipe's reference to this
            // stream: the only one left.
            KJ_ASSERT_NONNULL(sinkController)->error(js, js.str("sink error"_kj));
            released = !ws->isLocked();
            js.v8Isolate->LowMemoryNotification();
          }
          return js.resolvedPromise();
        },
      }, StreamQueuingStrategy{.highWaterMark = 0});
      // clang-format on
      pipe = rs->pipeTo(js, ws.addRef(), PipeToOptions{}).then(js, [&](jsg::Lock& js) {
        pipeSettled = true;
      }, [&](jsg::Lock& js, jsg::Value reason) { pipeSettled = true; });
    }

    js.runMicrotasks();
    KJ_ASSERT(pulls == 2);
    KJ_ASSERT(released);
    KJ_ASSERT(pipeSettled);
  });
}

// ======================================================================================
// WritableStream re-entrancy tests

KJ_TEST("WritableStream close during abort algorithm returns rejected promise") {
  // Regression test for a bug where calling writer.close() re-entrantly from
  // the underlying sink's abort algorithm would hit a KJ_ASSERT in WritableImpl::close.
  //
  // The issue: finishErroring transitions WritableImpl to Errored state, then runs
  // the abort algorithm (user JS code). During that window, WritableStreamJsController
  // is still in Controller state (doError hasn't propagated yet). If the abort
  // algorithm calls writer.close(), the JsController delegates to WritableImpl::close
  // which previously asserted isWritable()||isErroring() -- but state was Errored.
  //
  // The fix adds defensive checks in WritableImpl::close for Closed/Errored states
  // that return rejected promises instead of asserting.
  preamble([](jsg::Lock& js) {
    bool abortCalled = false;
    bool closeRejected = false;
    bool abortResolved = false;

    auto ws = js.alloc<WritableStream>(newWritableStreamJsController());

    // We capture a raw pointer to the writer so the abort callback can call close().
    WritableStreamDefaultWriter* writerPtr = nullptr;

    // clang-format off
    ws->getController().setup(js, UnderlyingSink{
      .abort = [&](jsg::Lock& js, jsg::JsValue reason) -> jsg::Promise<void> {
        abortCalled = true;
        // Re-entrantly call close() on the writer during the abort algorithm.
        // At this point, WritableImpl has already transitioned to Errored state
        // but WritableStreamJsController hasn't been updated yet.
        // This should return a rejected promise instead of crashing.
        writerPtr->close(js).then(js,
            [](jsg::Lock& js) {},
            [&](jsg::Lock& js, jsg::Value reason) {
              closeRejected = true;
            });
        return js.resolvedPromise();
      }
    }, StreamQueuingStrategy{});
    // clang-format on

    auto writer = js.alloc<WritableStreamDefaultWriter>();
    writer->lockToStream(js, *ws);
    writerPtr = &*writer;

    // Abort the writer. This triggers:
    // 1. WritableImpl::abort() sets pending abort, KJ_DEFER fires startErroring
    // 2. startErroring -> finishErroring (no in-flight ops, stream is started)
    // 3. finishErroring transitions WritableImpl to Errored
    // 4. finishErroring calls the abort algorithm (our callback above)
    // 5. The abort callback calls writer.close() while WritableImpl is Errored
    //    but WritableStreamJsController still shows Controller state
    writer->abort(js, kj::none).then(js, [&](jsg::Lock& js) {
      abortResolved = true;
    }, [&](jsg::Lock& js, jsg::Value reason) {});

    js.runMicrotasks();

    KJ_ASSERT(abortCalled, "abort algorithm was not called");
    KJ_ASSERT(closeRejected, "re-entrant close() should have been rejected");
    KJ_ASSERT(abortResolved, "abort should have resolved successfully");
  });
}

// Regression test: DrainingReader with pull that synchronously closes the stream.
// This exercises the case where the pull callback (triggered by onConsumerWantsData inside
// consumer->drainingRead()) synchronously closes the controller, causing a deferred state
// transition. Previously, ValueReadable::drainingRead() had its own beginOperation/endOperation
// pair that would fire the deferred transition BEFORE the returned promise's .then() callbacks
// (which capture `this` pointing at the Consumer) had a chance to run, causing use-after-free.
// The fix moves beginOperation() to before consumer->drainingRead() at the controller level,
// and endOperation() into the .then() callbacks, so the deferred transition only fires after
// the Consumer's callbacks have run.
KJ_TEST("DrainingReader: pull that synchronously closes does not UAF (value stream)") {
  preamble([](jsg::Lock& js) {
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {
            // Synchronously close without enqueuing any data.
            // This triggers close -> onConsumerClose -> doClose -> deferTransitionTo<Closed>
            // while the drainingRead's pending read is still in flight.
            c->close(js);
            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {}
        }
        KJ_UNREACHABLE;
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      bool readCompleted = false;
      auto promise = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        // Stream closed immediately, so we should get done=true.
        KJ_ASSERT(result.done);
        readCompleted = true;
      });

      js.runMicrotasks();
      KJ_ASSERT(readCompleted);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader: pull that synchronously closes does not UAF (byte stream)") {
  preamble([](jsg::Lock& js) {
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .type = kj::str("bytes"),
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {}
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {
            c->close(js);
            return js.resolvedPromise();
          }
        }
        KJ_UNREACHABLE;
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      bool readCompleted = false;
      auto promise = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        KJ_ASSERT(result.done);
        readCompleted = true;
      });

      js.runMicrotasks();
      KJ_ASSERT(readCompleted);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

// Test that a pull which synchronously errors the stream doesn't UAF either.
KJ_TEST("DrainingReader: pull that synchronously errors does not UAF (value stream)") {
  preamble([](jsg::Lock& js) {
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {
            c->error(js, js.typeError("test error"_kj));
            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {}
        }
        KJ_UNREACHABLE;
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      bool readRejected = false;
      auto promise = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        KJ_FAIL_ASSERT("Should have been rejected");
      }, [&](jsg::Lock& js, jsg::Value reason) { readRejected = true; });

      js.runMicrotasks();
      KJ_ASSERT(readRejected);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

// Test drainingRead when pull enqueues data then closes on the next pull.
KJ_TEST("DrainingReader: pull enqueues then closes on next pull (value stream)") {
  preamble([](jsg::Lock& js) {
    uint pullCount = 0;
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {
            pullCount++;
            if (pullCount == 1) {
              c->enqueue(js, toBytes(js, kj::str("data")));
            } else {
              // Second pull: close synchronously without enqueuing.
              c->close(js);
            }
            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {}
        }
        KJ_UNREACHABLE;
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      // First read should get the data.
      bool firstReadDone = false;
      auto p1 = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        KJ_ASSERT(result.chunks.size() == 1);
        KJ_ASSERT(kj::str(result.chunks[0].asChars()) == "data");
        KJ_ASSERT(!result.done);
        firstReadDone = true;
      });

      js.runMicrotasks();
      KJ_ASSERT(firstReadDone);

      // Second read triggers the close.
      bool secondReadDone = false;
      auto p2 = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        KJ_ASSERT(result.done);
        secondReadDone = true;
      });

      js.runMicrotasks();
      KJ_ASSERT(secondReadDone);

      reader->releaseLock(js);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

// Regression test: DrainingReader with pull that synchronously cancels the controller.
// When cancel is called on the controller from within the pull callback, the controller's
// doCancel() transitions its impl state to Closed and destroys the Queue. The QueueImpl
// destructor detaches consumers (sets queue = kj::none) but does NOT cancel them — the
// consumer state remains Active. Without the fix, drainingRead falls through to the
// pending-read path and queues a ReadRequest that will never be fulfilled (promise hangs).
// The fix detects the detached queue and returns done immediately.
KJ_TEST("DrainingReader: pull that synchronously cancels does not hang (value stream)") {
  preamble([](jsg::Lock& js) {
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {
            // Synchronously cancel without enqueuing any data.
            auto promise KJ_UNUSED = c->cancel(js, kj::none);
            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {}
        }
        KJ_UNREACHABLE;
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      bool readCompleted = false;
      auto promise = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        // Stream canceled immediately with no data — should resolve with done=true.
        KJ_ASSERT(result.done);
        KJ_ASSERT(result.chunks.size() == 0);
        readCompleted = true;
      });

      js.runMicrotasks();
      KJ_ASSERT(readCompleted);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader: pull that synchronously cancels does not hang (byte stream)") {
  preamble([](jsg::Lock& js) {
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .type = kj::str("bytes"),
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {}
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {
            auto promise KJ_UNUSED = c->cancel(js, kj::none);
            return js.resolvedPromise();
          }
        }
        KJ_UNREACHABLE;
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      bool readCompleted = false;
      auto promise = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        KJ_ASSERT(result.done);
        KJ_ASSERT(result.chunks.size() == 0);
        readCompleted = true;
      });

      js.runMicrotasks();
      KJ_ASSERT(readCompleted);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

// Test drainingRead when pull enqueues data then cancels on the next pull.
// The first read should deliver the enqueued data, and the second read
// (which triggers the cancel) should resolve with done=true and no data.
KJ_TEST("DrainingReader: pull enqueues then cancels on next pull (value stream)") {
  preamble([](jsg::Lock& js) {
    uint pullCount = 0;
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {
            pullCount++;
            if (pullCount == 1) {
              c->enqueue(js, toBytes(js, kj::str("data")));
            } else {
              // Second pull: cancel synchronously without enqueuing.
              auto promise KJ_UNUSED = c->cancel(js, kj::none);
            }
            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {}
        }
        KJ_UNREACHABLE;
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      // First read should get the data.
      bool firstReadDone = false;
      auto p1 = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        KJ_ASSERT(result.chunks.size() == 1);
        KJ_ASSERT(kj::str(result.chunks[0].asChars()) == "data");
        KJ_ASSERT(!result.done);
        firstReadDone = true;
      });

      js.runMicrotasks();
      KJ_ASSERT(firstReadDone);

      // Second read triggers the cancel — should resolve with done=true.
      bool secondReadDone = false;
      auto p2 = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        KJ_ASSERT(result.done);
        secondReadDone = true;
      });

      js.runMicrotasks();
      KJ_ASSERT(secondReadDone);

      reader->releaseLock(js);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

// Test that a pending error applied during wrapDrainingRead's endOperation() propagates
// as a rejection rather than silently returning data. This exercises the defense-in-depth
// fix in wrapDrainingRead where endOperation() applies a deferred Errored state.
//
// Scenario: Pull enqueues data synchronously but returns a rejected promise. The rejection
// handler (which errors the stream) runs as a microtask between drainingRead's resolved
// promise and wrapDrainingRead's .then() callback. The data collected by drainingRead should
// be discarded because the error was applied during the operation.
KJ_TEST("DrainingReader: pending error in endOperation rejects read (value stream)") {
  preamble([](jsg::Lock& js) {
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {
            // Enqueue data synchronously — drainingRead will collect it.
            c->enqueue(js, toBytes(js, kj::str("should-be-discarded")));
            // Return rejected promise — the pull failure handler runs as a microtask
            // and calls doError(), which defers the error because beginOperation() is
            // active. When wrapDrainingRead's endOperation() fires, it applies the
            // pending error and should throw rather than returning the data.
            return js.rejectedPromise<void>(js.typeError("pull failed"_kj));
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {}
        }
        KJ_UNREACHABLE;
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      bool readRejected = false;
      auto promise = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        KJ_FAIL_ASSERT("Should have rejected, not resolved with data");
      }, [&](jsg::Lock& js, jsg::Value&& err) { readRejected = true; });

      js.runMicrotasks();
      KJ_ASSERT(readRejected, "Read should have rejected due to pending error");

      reader->releaseLock(js);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader: pending error in endOperation rejects read (byte stream)") {
  preamble([](jsg::Lock& js) {
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .type = kj::str("bytes"),
      .pull = [](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {}
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {
            c->enqueue(js, toBufferSource(js, kj::str("should-be-discarded")));
            return js.rejectedPromise<void>(js.typeError("pull failed"_kj));
          }
        }
        KJ_UNREACHABLE;
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      bool readRejected = false;
      auto promise = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        KJ_FAIL_ASSERT("Should have rejected, not resolved with data");
      }, [&](jsg::Lock& js, jsg::Value&& err) { readRejected = true; });

      js.runMicrotasks();
      KJ_ASSERT(readRejected, "Read should have rejected due to pending error");

      reader->releaseLock(js);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

// Regression test: After drainingRead returns done=true because the stream was closed,
// the controller-level close should also be finalized (not deferred until GC).
//
// When pull enqueues data AND closes in the same call, the sequence is:
//   1. c->enqueue() pushes data to consumer buffer
//   2. c->close() → ConsumerImpl::close() pushes Close marker, calls maybeDrainAndSetState()
//   3. maybeDrainAndSetState() finds queueTotalSize > 0 (data still in buffer), can't finalize
//   4. Back in drainingRead, drainBuffer() drains the data and sees the Close marker
//   5. drainingRead returns done=true, but the consumer is still Active
//
// Without the fix, the consumer Close marker is never popped and maybeDrainAndSetState()
// is never called again, so onConsumerClose never fires and the controller stays open.
// The fix calls impl.maybeDrainAndSetState(js) after draining when isClosing is true.
KJ_TEST("DrainingReader: controller closes promptly after drainingRead done (value stream)") {
  preamble([](jsg::Lock& js) {
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {
            // Enqueue data and close in the same pull. This causes
            // ConsumerImpl::close() → maybeDrainAndSetState() to find non-empty
            // buffer, preventing immediate finalization.
            c->enqueue(js, toBytes(js, kj::str("hello")));
            c->close(js);
            return js.resolvedPromise();
          }
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {}
        }
        KJ_UNREACHABLE;
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      bool readDone = false;
      auto promise = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        // Should get data with done=true (data + close in same batch).
        KJ_ASSERT(result.done);
        KJ_ASSERT(result.chunks.size() == 1);
        KJ_ASSERT(kj::str(result.chunks[0].asChars()) == "hello");
        readDone = true;
      });
      js.runMicrotasks();
      KJ_ASSERT(readDone);

      // The controller should now be in the Closed state — not deferred.
      KJ_ASSERT(rs->getController().isClosed(),
          "controller should be closed after drainingRead returns done");

      reader->releaseLock(js);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("DrainingReader: controller closes promptly after drainingRead done (byte stream)") {
  preamble([](jsg::Lock& js) {
    auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
    // clang-format off
    rs->getController().setup(js, UnderlyingSource{
      .type = kj::str("bytes"),
      .pull = [&](jsg::Lock& js, UnderlyingSource::Controller controller) {
        KJ_SWITCH_ONEOF(controller) {
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableStreamDefaultController>) {}
          KJ_CASE_ONEOF(c, jsg::Ref<ReadableByteStreamController>) {
            // Enqueue data and close in the same pull.
            c->enqueue(js, toBufferSource(js, kj::str("world")));
            c->close(js);
            return js.resolvedPromise();
          }
        }
        KJ_UNREACHABLE;
      }
    }, StreamQueuingStrategy{.highWaterMark = 0});
    // clang-format on

    KJ_IF_SOME(reader, DrainingReader::create(js, *rs)) {
      bool readDone = false;
      auto promise = reader->read(js).then(js, [&](jsg::Lock& js, DrainingReadResult&& result) {
        KJ_ASSERT(result.done);
        KJ_ASSERT(result.chunks.size() == 1);
        KJ_ASSERT(kj::str(result.chunks[0].asChars()) == "world");
        readDone = true;
      });
      js.runMicrotasks();
      KJ_ASSERT(readDone);

      // The controller should now be in the Closed state — not deferred.
      KJ_ASSERT(rs->getController().isClosed(),
          "controller should be closed after drainingRead returns done");

      reader->releaseLock(js);
    } else {
      KJ_FAIL_ASSERT("Failed to create DrainingReader");
    }
  });
}

KJ_TEST("ReadableStream pumpTo cancels a pending sink write when the pump is dropped") {
  // Dropping the pumpTo() promise while a write to the sink is pending frees the sink. If the
  // pending write were not canceled first, the sink's destructor would shut down the write side
  // with that write still outstanding.

  struct TestSink final: public WritableStreamSink {
    kj::TwoWayPipe pipe;
    kj::PromiseFulfillerPair<void> paf;
    kj::Vector<kj::String>& events;
    TestSink(kj::Vector<kj::String>& events)
        : pipe(kj::newTwoWayPipe()),
          paf(kj::newPromiseAndFulfiller<void>()),
          events(events) {}

    ~TestSink() {
      events.add(kj::str("sink was destroyed"));
      pipe.ends[0]->shutdownWrite();
    }

    kj::Promise<void> write(kj::ArrayPtr<const byte> buffer) override {
      events.add(kj::str("got the write"));
      paf.fulfiller->fulfill();
      return pipe.ends[0]->write(buffer).attach(
          kj::defer([this] { events.add(kj::str("write promise was dropped")); }));
    }

    kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const byte>> pieces) override {
      events.add(kj::str("got the write"));
      paf.fulfiller->fulfill();
      kj::Vector<byte> data;
      for (auto& piece: pieces) {
        data.addAll(piece);
      }
      auto arr = data.releaseAsArray();
      return pipe.ends[0]->write(arr).attach(
          kj::mv(arr), kj::defer([this] { events.add(kj::str("write promise was dropped")); }));
    }

    kj::Promise<void> end() override {
      return kj::READY_NOW;
    }

    void abort(kj::Exception reason) override {}
  };

  kj::Vector<kj::String> events;
  capnp::MallocMessageBuilder flagsBuilder;
  auto featureFlags = flagsBuilder.initRoot<CompatibilityFlags>();
  featureFlags.setStreamsJavaScriptControllers(true);
  TestFixture testFixture({.featureFlags = featureFlags.asReader()});

  testFixture.runInIoContext([&](const TestFixture::Environment& env) -> kj::Promise<void> {
    auto& js = env.js;
    auto stream = ReadableStream::constructor(js,
        UnderlyingSource{.start =
                             [](jsg::Lock& js, auto controller) {
      auto& c = KJ_REQUIRE_NONNULL(
          controller.template tryGet<jsg::Ref<ReadableStreamDefaultController>>());
      c->enqueue(js, jsg::JsValue(v8::ArrayBuffer::New(js.v8Isolate, 10)));
      c->close(js);
      return js.resolvedPromise();
    }},
        kj::none);

    auto sink = kj::heap<TestSink>(events);
    auto writePromise = kj::mv(sink->paf.promise);
    auto promise = stream->pumpTo(js, kj::mv(sink), true);

    return writePromise.attach(kj::mv(promise));
  });

  KJ_ASSERT(events.size() == 3);
  KJ_ASSERT(events[0] == "got the write");
  KJ_ASSERT(events[1] == "write promise was dropped");
  KJ_ASSERT(events[2] == "sink was destroyed");
}

struct NoopSink final: public WritableStreamSink {
  kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> onWrite;

  void signalWrite() {
    KJ_IF_SOME(f, onWrite) {
      f->fulfill();
      onWrite = kj::none;
    }
  }
  kj::Promise<void> write(kj::ArrayPtr<const byte> buffer) override {
    signalWrite();
    return kj::READY_NOW;
  }
  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const byte>> pieces) override {
    signalWrite();
    return kj::READY_NOW;
  }
  kj::Promise<void> end() override {
    return kj::READY_NOW;
  }
  void abort(kj::Exception reason) override {}
};

kj::Own<TestFixture> makeJsStreamsFixture(capnp::MallocMessageBuilder& flagsBuilder) {
  auto featureFlags = flagsBuilder.initRoot<CompatibilityFlags>();
  featureFlags.setStreamsJavaScriptControllers(true);
  return kj::heap<TestFixture>(TestFixture::SetupParams{.featureFlags = featureFlags.asReader()});
}

KJ_TEST("ReadableStream pumpTo cancels the source when the pump is dropped mid-stream") {
  // When the consumer of a pump goes away (e.g. the client disconnects and the HTTP layer drops
  // the response-body pump) while the source is idle, the source's cancel algorithm must run so
  // that it stops producing data.
  capnp::MallocMessageBuilder flagsBuilder;
  auto fixture = makeJsStreamsFixture(flagsBuilder);

  uint cancelCount = 0;
  bool reasonWasUndefined = false;
  auto firstWrite = kj::newPromiseAndFulfiller<void>();
  kj::Maybe<kj::Promise<DeferredProxy<void>>> pump;

  auto request = fixture->newIncomingRequest();
  fixture->enterContext(*request, [&](const TestFixture::Environment& env) {
    auto& js = env.js;
    auto stream = ReadableStream::constructor(js,
        UnderlyingSource{
          .start =
              [](jsg::Lock& js, auto controller) {
      auto& c = KJ_REQUIRE_NONNULL(
          controller.template tryGet<jsg::Ref<ReadableStreamDefaultController>>());
      // One chunk so the pump makes progress; the stream stays open afterwards.
      c->enqueue(js, jsg::JsValue(v8::ArrayBuffer::New(js.v8Isolate, 10)));
      return js.resolvedPromise();
    },
          // Never enqueues, so after the first chunk the pump's read stays pending.
          .pull = [](jsg::Lock& js, auto controller) { return js.resolvedPromise(); },
          .cancel = [&](jsg::Lock& js, jsg::JsValue reason) -> jsg::Promise<void> {
      ++cancelCount;
      reasonWasUndefined = reason.isUndefined();
      return js.resolvedPromise();
    },
        },
        kj::none);

    auto sink = kj::heap<NoopSink>();
    sink->onWrite = kj::mv(firstWrite.fulfiller);
    pump = stream->pumpTo(js, kj::mv(sink), true);
  });

  firstWrite.promise.wait(fixture->getWaitScope());
  KJ_ASSERT(cancelCount == 0);

  // Drop the pump while it is suspended waiting for more data.
  pump = kj::none;

  fixture->drainAndDestroy(kj::mv(request));
  KJ_ASSERT(cancelCount == 1);
  KJ_ASSERT(reasonWasUndefined);
}

KJ_TEST("ReadableStream pumpTo does not cancel the source after the pump completes") {
  capnp::MallocMessageBuilder flagsBuilder;
  auto fixture = makeJsStreamsFixture(flagsBuilder);

  uint cancelCount = 0;
  kj::Maybe<kj::Promise<DeferredProxy<void>>> pump;

  auto request = fixture->newIncomingRequest();
  fixture->enterContext(*request, [&](const TestFixture::Environment& env) {
    auto& js = env.js;
    auto stream = ReadableStream::constructor(js,
        UnderlyingSource{
          .start =
              [](jsg::Lock& js, auto controller) {
      auto& c = KJ_REQUIRE_NONNULL(
          controller.template tryGet<jsg::Ref<ReadableStreamDefaultController>>());
      c->enqueue(js, jsg::JsValue(v8::ArrayBuffer::New(js.v8Isolate, 10)));
      c->close(js);
      return js.resolvedPromise();
    },
          .cancel = [&](jsg::Lock& js, jsg::JsValue) -> jsg::Promise<void> {
      ++cancelCount;
      return js.resolvedPromise();
    },
        },
        kj::none);
    pump = stream->pumpTo(js, kj::heap<NoopSink>(), true);
  });

  KJ_ASSERT_NONNULL(pump).wait(fixture->getWaitScope());
  pump = kj::none;

  fixture->drainAndDestroy(kj::mv(request));
  KJ_ASSERT(cancelCount == 0);
}

KJ_TEST("ReadableStream pumpTo dropped during IoContext teardown does not cancel") {
  // A pump can be owned by the IoContext's own task sets, in which case it is dropped while the
  // IoContext is being destroyed. There is nothing left to run the cancel algorithm in, so the
  // drop must be a safe no-op.
  capnp::MallocMessageBuilder flagsBuilder;
  auto fixture = makeJsStreamsFixture(flagsBuilder);

  uint cancelCount = 0;
  auto firstWrite = kj::newPromiseAndFulfiller<void>();

  auto request = fixture->newIncomingRequest();
  fixture->enterContext(*request, [&](const TestFixture::Environment& env) {
    auto& js = env.js;
    auto stream = ReadableStream::constructor(js,
        UnderlyingSource{
          .start =
              [](jsg::Lock& js, auto controller) {
      auto& c = KJ_REQUIRE_NONNULL(
          controller.template tryGet<jsg::Ref<ReadableStreamDefaultController>>());
      c->enqueue(js, jsg::JsValue(v8::ArrayBuffer::New(js.v8Isolate, 10)));
      return js.resolvedPromise();
    },
          .pull = [](jsg::Lock& js, auto controller) { return js.resolvedPromise(); },
          .cancel = [&](jsg::Lock& js, jsg::JsValue) -> jsg::Promise<void> {
      ++cancelCount;
      return js.resolvedPromise();
    },
        },
        kj::none);

    auto sink = kj::heap<NoopSink>();
    sink->onWrite = kj::mv(firstWrite.fulfiller);
    env.context.addTask(stream->pumpTo(js, kj::mv(sink), true).then([](DeferredProxy<void> p) {
      return kj::mv(p.proxyTask);
    }));
  });

  firstWrite.promise.wait(fixture->getWaitScope());

  // Destroying the request destroys the IoContext, and with it the task that owns the pump.
  fixture->drainAndDestroy(kj::mv(request));
  KJ_ASSERT(cancelCount == 0);
}

// Controller whose PipeController::read() throws before tryPipeFrom() can attach its pipeLoop
// continuations, leaving WritableStreamJsController::lock.state in PipeLocked with no pipeLoop
// references pinning the destination WritableStream.
class ThrowingPipeSourceController final: public ReadableStreamController {
 public:
  explicit ThrowingPipeSourceController(kj::Function<void(jsg::Lock&)> onCancel)
      : onCancel(kj::mv(onCancel)) {}

  void setOwnerRef(kj::Weak<ReadableStream> stream) override {
    owner = kj::mv(stream);
  }
  jsg::Ref<ReadableStream> addRef() override {
    return owner.assertLive().addRef();
  }
  bool isByteOriented() const override {
    return false;
  }
  kj::Maybe<jsg::Promise<ReadResult>> read(jsg::Lock&, kj::Maybe<ByobOptions>) override {
    KJ_UNIMPLEMENTED("not used");
  }
  kj::Maybe<jsg::Promise<DrainingReadResult>> drainingRead(jsg::Lock&, size_t) override {
    KJ_UNIMPLEMENTED("not used");
  }
  jsg::Promise<void> pipeTo(
      jsg::Lock& js, WritableStreamController& destination, PipeToOptions options) override {
    return KJ_ASSERT_NONNULL(destination.tryPipeFrom(js, addRef(), kj::mv(options)));
  }
  jsg::Promise<void> cancel(jsg::Lock& js, jsg::Optional<jsg::JsValue>) override {
    onCancel(js);
    return js.resolvedPromise();
  }
  Tee tee(jsg::Lock&) override {
    KJ_UNIMPLEMENTED("not used");
  }
  bool isClosedOrErrored() const override {
    return false;
  }
  bool isClosed() const override {
    return false;
  }
  bool isDisturbed() override {
    return pipeLocked;
  }
  bool isLockedToReader() const override {
    return pipeLocked;
  }
  bool lockReader(jsg::Lock&, kj::Ptr<Reader>) override {
    return false;
  }
  void releaseReader(kj::Ptr<Reader>, kj::Maybe<jsg::Lock&>) override {}
  kj::Maybe<kj::Ptr<PipeController>> tryPipeLock() override {
    if (pipeLocked) return kj::none;
    pipeLocked = true;
    pipe.emplace();
    return KJ_ASSERT_NONNULL(pipe).getPtr();
  }
  void releasePipeLock(jsg::Lock& js, kj::Maybe<jsg::JsValue> maybeError) override {
    if (!pipeLocked) return;
    if (maybeError != kj::none) {
      onCancel(js);
    }
    pipe = kj::none;
    pipeLocked = false;
  }
  jsg::Promise<jsg::JsRef<jsg::JsArrayBuffer>> readAllBytes(jsg::Lock&, uint64_t) override {
    KJ_UNIMPLEMENTED("not used");
  }
  jsg::Promise<kj::String> readAllText(jsg::Lock&, uint64_t) override {
    KJ_UNIMPLEMENTED("not used");
  }
  kj::Maybe<uint64_t> tryGetLength(StreamEncoding) override {
    return kj::none;
  }
  kj::Promise<DeferredProxy<void>> pumpTo(jsg::Lock&, kj::Own<WritableStreamSink>, bool) override {
    KJ_UNIMPLEMENTED("not used");
  }
  kj::Own<ReadableStreamController> detach(jsg::Lock&, bool) override {
    KJ_UNIMPLEMENTED("not used");
  }
  void setPendingClosure() override {}
  kj::StringPtr jsgGetMemoryName() const override {
    return "ThrowingPipeSourceController"_kj;
  }
  size_t jsgGetMemorySelfSize() const override {
    return sizeof(*this);
  }
  void jsgGetMemoryInfo(jsg::MemoryTracker&) const override {}

 private:
  struct Pipe final: public PipeController {
    bool isClosed() override {
      return false;
    }
    kj::Maybe<jsg::JsValue> tryGetErrored(jsg::Lock&) override {
      return kj::none;
    }
    void close(jsg::Lock&) override {}
    void error(jsg::Lock&, jsg::JsValue) override {}
    kj::Maybe<kj::Promise<void>> tryPumpTo(kj::Ptr<WritableStreamSink>, bool) override {
      return kj::none;
    }
    jsg::Promise<ReadResult> read(jsg::Lock&) override {
      KJ_FAIL_REQUIRE("abort pipeLoop before tryPipeFrom attaches continuations");
    }
    kj::Ptr<PipeController> getPtr() override {
      return addPtrToThis();
    }
  };

  kj::Weak<ReadableStream> owner;
  kj::Function<void(jsg::Lock&)> onCancel;
  kj::Maybe<Pipe> pipe;
  bool pipeLocked = false;
};

KJ_TEST("WritableStream doError survives last stream reference dropping in piped source cancel") {
  preamble([](jsg::Lock& js) {
    kj::Maybe<jsg::Ref<WritableStream>> maybeWs;
    kj::Maybe<jsg::Ref<ReadableStream>> maybeRs;
    kj::Maybe<jsg::WeakRef<WritableStream>> maybeWeakWs;
    kj::Maybe<jsg::Ref<WritableStreamDefaultController>> sinkController;
    auto startPrp = js.newPromiseAndResolver<void>();
    bool cancelCalled = false;
    bool aliveDuringCancel = false;

    auto rs = js.alloc<ReadableStream>(kj::heap<ThrowingPipeSourceController>([&](jsg::Lock& js) {
      cancelCalled = true;
      // Drop the remaining external stream references while WritableStreamJsController::doError()
      // -> PipeLocked::shutDown() is on the stack.
      maybeWs = kj::none;
      maybeRs = kj::none;
      aliveDuringCancel = KJ_ASSERT_NONNULL(maybeWeakWs).tryAddRef(js) != kj::none;
    }));

    auto ws = js.alloc<WritableStream>(newWritableStreamJsController());
    maybeWeakWs = ws.getWeakRef(js);
    ws->getController().setup(js,
        UnderlyingSink{
          .start = [&](jsg::Lock& js,
                       jsg::Ref<WritableStreamDefaultController> controller) -> jsg::Promise<void> {
      sinkController = controller.addRef();
      return kj::mv(startPrp.promise);
    },
        },
        StreamQueuingStrategy{});

    maybeRs = kj::mv(rs);
    maybeWs = kj::mv(ws);

    KJ_EXPECT_THROW_MESSAGE("abort pipeLoop",
        KJ_ASSERT_NONNULL(maybeRs)->pipeTo(js, KJ_ASSERT_NONNULL(maybeWs).addRef(), {}));

    KJ_ASSERT_NONNULL(sinkController)->error(js, jsg::JsValue(js.str("sink-boom"_kj)));
    sinkController = kj::none;
    startPrp.resolver.resolve(js);
    js.runMicrotasks();

    KJ_ASSERT(cancelCalled);
    KJ_ASSERT(aliveDuringCancel);
    KJ_ASSERT(KJ_ASSERT_NONNULL(maybeWeakWs).tryAddRef(js) == kj::none);
  });
}

KJ_TEST("WritableStream doClose survives last stream reference dropping in piped source cancel") {
  preamble([](jsg::Lock& js) {
    kj::Maybe<jsg::Ref<WritableStream>> maybeWs;
    kj::Maybe<jsg::Ref<ReadableStream>> maybeRs;
    kj::Maybe<jsg::WeakRef<WritableStream>> maybeWeakWs;
    auto startPrp = js.newPromiseAndResolver<void>();
    bool cancelCalled = false;
    bool aliveDuringCancel = false;

    auto rs = js.alloc<ReadableStream>(kj::heap<ThrowingPipeSourceController>([&](jsg::Lock& js) {
      cancelCalled = true;
      maybeWs = kj::none;
      maybeRs = kj::none;
      aliveDuringCancel = KJ_ASSERT_NONNULL(maybeWeakWs).tryAddRef(js) != kj::none;
    }));

    auto ws = js.alloc<WritableStream>(newWritableStreamJsController());
    maybeWeakWs = ws.getWeakRef(js);
    ws->getController().setup(js,
        UnderlyingSink{
          .start = [&](jsg::Lock& js, jsg::Ref<WritableStreamDefaultController>)
              -> jsg::Promise<void> { return kj::mv(startPrp.promise); },
        },
        StreamQueuingStrategy{});

    // Queue a close while start() is pending, then release the writer so pipeTo() can lock ws.
    {
      auto writer = ws->getWriter(js);
      auto closePromise = writer->close(js);
      closePromise.markAsHandled(js);
      writer->releaseLock(js);
    }

    maybeRs = kj::mv(rs);
    maybeWs = kj::mv(ws);

    KJ_EXPECT_THROW_MESSAGE("abort pipeLoop",
        KJ_ASSERT_NONNULL(maybeRs)->pipeTo(js, KJ_ASSERT_NONNULL(maybeWs).addRef(), {}));

    startPrp.resolver.resolve(js);
    js.runMicrotasks();

    KJ_ASSERT(cancelCalled);
    KJ_ASSERT(aliveDuringCancel);
    KJ_ASSERT(KJ_ASSERT_NONNULL(maybeWeakWs).tryAddRef(js) == kj::none);
  });
}

KJ_TEST("ReadableStream drainingRead survives pull dropping last stream reference") {
  preamble([](jsg::Lock& js) {
    for (bool isByteStream: {false, true}) {
      kj::Maybe<jsg::Ref<ReadableStream>> maybeRs;
      kj::Maybe<kj::Own<DrainingReader>> maybeReader;
      bool pullRan = false;

      auto rs = js.alloc<ReadableStream>(newReadableStreamJsController());
      auto weakRs = rs.getWeakRef(js);
      UnderlyingSource source{
        .pull =
            [&](jsg::Lock& js, UnderlyingSource::Controller) {
        pullRan = true;
        KJ_ASSERT_NONNULL(maybeReader)->releaseLock(js);
        maybeReader = kj::none;
        maybeRs = kj::none;
        return js.newPromiseAndResolver<void>().promise;
      },
      };
      if (isByteStream) {
        source.type = kj::str("bytes");
      }
      rs->getController().setup(js, kj::mv(source), StreamQueuingStrategy{.highWaterMark = 0});

      maybeReader = KJ_ASSERT_NONNULL(DrainingReader::create(js, *rs));
      maybeRs = kj::mv(rs);

      auto promise = KJ_ASSERT_NONNULL(maybeReader)->read(js);
      js.runMicrotasks();
      KJ_ASSERT(pullRan);
      KJ_ASSERT(promise.getState(js) == jsg::Promise<DrainingReadResult>::State::PENDING);
      KJ_ASSERT(weakRs.tryAddRef(js) != kj::none);
    }
  });
}

}  // namespace
}  // namespace workerd::api

// NOLINTEND(workerd-legacy-stream-alloc)
