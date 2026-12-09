// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/io/worker-source.h>

#include <kj/test.h>

namespace workerd {
namespace {

KJ_TEST("WorkerSource::Module::clone() keeps borrowed EsModule bodies as external pointers") {
  static constexpr kj::StringPtr kBody = "export default 2;"_kj;

  // An EsModule that borrows its body from external memory (the common case:
  // the body points into a long-lived capnp config buffer). Per the
  // WorkerSource::clone() contract, external pointers are kept as-is.
  WorkerSource::Module borrowed{
    .name = "borrowed.js"_kj,
    .content = WorkerSource::EsModule{.body = kBody.asArray()},
  };

  auto clone = borrowed.clone();

  auto& cloneContent = clone.content.get<WorkerSource::EsModule>();
  KJ_ASSERT(cloneContent.body.begin() == kBody.begin());
  KJ_ASSERT(cloneContent.body.size() == kBody.size());
}

KJ_TEST("WorkerSource::Module::clone() keeps EsModule compile hints") {
  static constexpr kj::StringPtr kBody = "export function f() {}"_kj;
  static constexpr int kHints[] = {17};

  WorkerSource::Module borrowed{
    .name = "borrowed.js"_kj,
    .content = WorkerSource::EsModule{.body = kBody.asArray(), .compileHints = kHints},
  };
  auto borrowedClone = borrowed.clone();
  KJ_ASSERT(borrowedClone.content.get<WorkerSource::EsModule>().compileHints.begin() == kHints);
}

KJ_TEST("WorkerSource::Module::clone() copies EsModule function spans") {
  static constexpr kj::StringPtr kBody = "export function f() { return 1; }"_kj;
  v8::FunctionSpan span{.start_position = 17,
    .end_position = 33,
    .num_parameters = 0,
    .function_length = 0,
    .flags = 1};
  WorkerSource::Module original{
    .name = "main.js"_kj,
    .content = WorkerSource::EsModule{.body = kBody.asArray(), .functionSpans = kj::arr(span)},
  };
  auto clone = original.clone();
  auto& cloneSpans = clone.content.get<WorkerSource::EsModule>().functionSpans;
  KJ_ASSERT(cloneSpans.size() == 1);
  KJ_EXPECT(cloneSpans[0].start_position == 17);
  KJ_EXPECT(cloneSpans[0].end_position == 33);
  KJ_EXPECT(cloneSpans[0].flags == 1);
}

}  // namespace
}  // namespace workerd
