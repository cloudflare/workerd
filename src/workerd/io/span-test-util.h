// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// Helpers shared by the tests of span names and tags.

#include <workerd/io/trace.h>

#include <kj/string.h>

namespace workerd {

// `values` as `[a, b]`, strings quoted and missing elements as `null`.
template <typename T>
kj::String describeTagArray(const kj::Array<kj::Maybe<T>>& values) {
  auto elements = KJ_MAP(value, values) -> kj::String {
    KJ_IF_SOME(v, value) {
      if constexpr (kj::isSameType<T, kj::ConstString>()) {
        return kj::str("\"", v, "\"");
      } else {
        return kj::str(v);
      }
    }
    return kj::str("null");
  };
  return kj::str("[", kj::strArray(elements, ", "), "]");
}

// A tag as `key = value`, strings quoted.
inline kj::String describeTag(kj::StringPtr key, const Span::TagValue& value) {
  KJ_SWITCH_ONEOF(value) {
    KJ_CASE_ONEOF(s, kj::ConstString) {
      return kj::str(key, " = \"", s, "\"");
    }
    KJ_CASE_ONEOF(b, bool) {
      return kj::str(key, " = ", b);
    }
    KJ_CASE_ONEOF(i, int64_t) {
      return kj::str(key, " = ", i);
    }
    KJ_CASE_ONEOF(d, double) {
      return kj::str(key, " = ", d);
    }
    KJ_CASE_ONEOF(a, tracing::AttributeStringArray) {
      return kj::str(key, " = ", describeTagArray(a));
    }
    KJ_CASE_ONEOF(a, tracing::AttributeBoolArray) {
      return kj::str(key, " = ", describeTagArray(a));
    }
    KJ_CASE_ONEOF(a, tracing::AttributeDoubleArray) {
      return kj::str(key, " = ", describeTagArray(a));
    }
  }
  KJ_UNREACHABLE;
}

// Records the span's name and the tags it closes with.
class RecordingObserver final: public SpanObserver {
 public:
  kj::Rc<SpanObserver> newChild() override {
    return kj::rc<RecordingObserver>();
  }
  void onOpen(kj::ConstString operationName, kj::Date) override {
    name = kj::mv(operationName);
  }
  void onUpdateName(kj::ConstString operationName) override {
    name = kj::mv(operationName);
  }
  void onClose(kj::Date, Span::TagMap&& closedTags, kj::Vector<Span::Log>&&) override {
    tags = kj::mv(closedTags);
  }
  kj::Date getTime() override {
    return kj::UNIX_EPOCH;
  }

  kj::ConstString name;
  Span::TagMap tags;
};

}  // namespace workerd
