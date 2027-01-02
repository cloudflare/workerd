// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/api/queue.h>
#include <workerd/tests/test-fixture.h>

#include <kj/test.h>

namespace workerd::api {
namespace {

// Fetcher.queue() can't give an IncomingQueueMessage a content type, so no .wd-test reaches this.
KJ_TEST("QueueMessage reads the text of an IncomingQueueMessage as UTF-8") {
  TestFixture fixture;
  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto& js = env.js;
    auto message = js.alloc<QueueMessage>(js,
        IncomingQueueMessage{
          .id = kj::str("id"),
          .timestamp = kj::UNIX_EPOCH,
          .body = kj::heapArray("héllo"_kjb),
          .contentType = kj::str(IncomingQueueMessage::ContentType::TEXT),
          .attempts = 1,
        },
        env.context.addObject(kj::rc<QueueEventResult>()));
    auto body = message->getBody(js).toString(js);
    KJ_EXPECT(body == "héllo"_kj, body);
  });
}

}  // namespace
}  // namespace workerd::api
