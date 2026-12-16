// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "r2-json.h"

#include <workerd/util/autogate.h>

#include <capnp/dynamic.h>
#include <kj/test.h>

namespace workerd::api::public_beta {
namespace {

class FailingR2DiagnosticLogger final: public kj::ExceptionCallback {
 public:
  kj::uint attempts = 0;

 private:
  // Count diagnostic writes and fail them, leaving test framework logging available.
  void logMessage(kj::LogSeverity severity,
      const char* file,
      int line,
      int contextDepth,
      kj::String&& text) override {
    if (text.startsWith("R2 JSON "_kj)) {
      ++attempts;
      kj::throwFatalException(KJ_EXCEPTION(FAILED, "diagnostic output unavailable"));
    }
    kj::ExceptionCallback::logMessage(severity, file, line, contextDepth, kj::mv(text));
  }
};

// Every test uses its own response types: each kind of report is logged at most once per hour
// per response type, and all tests in this file share one process.

KJ_TEST("R2 JSON logs nested field differences and returns the selected decoder's value") {
  // JsonCodec reads JSON numbers as doubles. Serde preserves all the bits of an integer.
  auto decodeSize = [] {
    return withR2JsonResponse<R2ListResponse>(R"({"objects":[{"size":9007199254740993}]})"_kj,
        serde::parseR2ListResponse,
        [](const auto& response) { return response.getObjects()[0].getSize(); });
  };

  util::Autogate::initAutogateNamesForTest({}, util::IgnoreAllAutogatesEnv::YES);
  KJ_DEFER(util::Autogate::deinitAutogate());
  {
    KJ_EXPECT_LOG(ERROR, ".Objects[0].Size");
    KJ_EXPECT(decodeSize() == 9007199254740992ull);
  }
  util::Autogate::initAutogateForTest({util::AutogateKey::R2_SERDE_JSON});
  {
    // The difference was just reported, so repeating it is rate limited.
    FailingR2DiagnosticLogger logger;
    KJ_EXPECT(decodeSize() == 9007199254740993ull);
    KJ_EXPECT(logger.attempts == 0);
  }
}

KJ_TEST("R2 JSON falls back to JsonCodec when only Serde rejects") {
  // JsonCodec takes the last value of a repeated key. Serde rejects the message.
  auto decodeEtag = [](kj::StringPtr payload) {
    return withR2JsonResponse<R2UploadPartResponse>(payload, serde::parseR2UploadPartResponse,
        [](const auto& response) { return kj::str(response.getEtag()); });
  };
  constexpr auto duplicateKey = R"({"etag":"first","etag":"last"})"_kj;

  util::Autogate::initAutogateNamesForTest({}, util::IgnoreAllAutogatesEnv::YES);
  KJ_DEFER(util::Autogate::deinitAutogate());
  {
    KJ_EXPECT_LOG(ERROR, "rejectedBy = capnp-serde-json; reason = duplicate-field");
    KJ_EXPECT(decodeEtag(duplicateKey) == "last");
  }
  util::Autogate::initAutogateForTest({util::AutogateKey::R2_SERDE_JSON});
  {
    // The disagreement was just reported, so repeating it is rate limited, and gate-on falls back
    // to JsonCodec rather than failing a response JsonCodec accepted.
    FailingR2DiagnosticLogger logger;
    KJ_EXPECT(decodeEtag(duplicateKey) == "last");
    KJ_EXPECT(logger.attempts == 0);
    // When both decoders reject, gate-on throws the redacted Serde error.
    KJ_EXPECT_THROW_MESSAGE("R2UploadPartResponse", decodeEtag(R"({"etag":123})"_kj));
    // When only JsonCodec rejects (array form of a struct), gate-on uses Serde's result.
    KJ_EXPECT(decodeEtag(R"(["array-etag"])"_kj) == "array-etag");
  }
  util::Autogate::initAutogateNamesForTest({}, util::IgnoreAllAutogatesEnv::YES);
  {
    // With the gate off, JsonCodec remains authoritative and its rejection propagates.
    FailingR2DiagnosticLogger logger;
    KJ_EXPECT_THROW_RECOVERABLE_MESSAGE("", decodeEtag(R"(["array-etag"])"_kj));
    KJ_EXPECT(logger.attempts == 0);
  }
}

KJ_TEST("R2 JSON decode outcome survives a failed diagnostic write") {
  util::Autogate::initAutogateForTest({util::AutogateKey::R2_SERDE_JSON});
  KJ_DEFER(util::Autogate::deinitAutogate());
  {
    FailingR2DiagnosticLogger logger;
    auto size = withR2JsonResponse<R2HeadResponse>(R"({"size":9007199254740993})"_kj,
        serde::parseR2HeadResponse, [](const auto& response) { return response.getSize(); });
    KJ_EXPECT(size == 9007199254740993ull);
    KJ_EXPECT(logger.attempts == 1);
  }

  auto decodeUploadId = [] {
    return withR2JsonResponse<R2CreateMultipartUploadResponse>(
        R"({"uploadId":"first","uploadId":"last"})"_kj, serde::parseR2CreateMultipartUploadResponse,
        [](const auto& response) { return kj::str(response.getUploadId()); });
  };
  {
    FailingR2DiagnosticLogger logger;
    KJ_EXPECT(decodeUploadId() == "last");
    KJ_EXPECT(logger.attempts == 1);
  }
  util::Autogate::initAutogateNamesForTest({}, util::IgnoreAllAutogatesEnv::YES);
  {
    // The failed write still started the rate limit's hour.
    FailingR2DiagnosticLogger logger;
    KJ_EXPECT(decodeUploadId() == "last");
    KJ_EXPECT(logger.attempts == 0);
  }
}

// Lists the fields that findR2JsonDifference compares as values, each as the chain of fields
// from the root. Struct fields and lists of structs are descended into rather than listed, so a
// field added to a nested struct is listed too. Unions and groups fail the test, since
// initParents() cannot reach their fields.
kj::Vector<kj::Array<capnp::StructSchema::Field>> collectLeafPaths(capnp::StructSchema schema) {
  kj::Vector<kj::Array<capnp::StructSchema::Field>> paths;
  KJ_REQUIRE(schema.getUnionFields().size() == 0, "extend this test for unions", schema);
  for (auto field: schema.getFields()) {
    KJ_REQUIRE(field.getProto().isSlot(), "extend this test for groups", field);
    auto type = field.getType();
    kj::Maybe<capnp::StructSchema> nested;
    if (type.isStruct()) {
      nested = type.asStruct();
    } else if (type.isList() && type.asList().getElementType().isStruct()) {
      nested = type.asList().getElementType().asStruct();
    }
    KJ_IF_SOME(child, nested) {
      for (auto& childPath: collectLeafPaths(child)) {
        auto path = kj::heapArrayBuilder<capnp::StructSchema::Field>(childPath.size() + 1);
        path.add(field);
        path.addAll(childPath);
        paths.add(path.finish());
      }
    } else {
      paths.add(kj::arr(field));
    }
  }
  return paths;
}

// Initializes the structs along path, using the first element of a list of structs, and returns
// the struct holding path's last field. Returns the difference findR2JsonDifference reports when
// only that field differs through `difference`, less the leaf's suffix.
capnp::DynamicStruct::Builder initParents(capnp::DynamicStruct::Builder builder,
    kj::ArrayPtr<const capnp::StructSchema::Field> path,
    kj::String& difference) {
  // findR2JsonDifference names fields by their C++ accessors, as in getUploadId().
  auto accessor = [](capnp::StructSchema::Field field) {
    auto name = field.getProto().getName();
    return kj::str('.', static_cast<char>(toupper(name[0])), name.slice(1));
  };
  for (auto field: path.first(path.size() - 1)) {
    if (field.getType().isStruct()) {
      builder = builder.init(field).as<capnp::DynamicStruct>();
      difference = kj::str(difference, accessor(field));
    } else {
      builder = builder.init(field, 1).as<capnp::DynamicList>()[0].as<capnp::DynamicStruct>();
      difference = kj::str(difference, accessor(field), "[0]");
    }
  }
  difference = kj::str(difference, accessor(path.back()));
  return builder;
}

// Sets field to a value other than its default. Returns the suffix findR2JsonDifference appends
// to the field's path: pointer fields first differ in presence. Other types fail the test, so
// that a field of a new type is not silently skipped.
kj::StringPtr setNonDefault(
    capnp::DynamicStruct::Builder builder, capnp::StructSchema::Field field) {
  switch (field.getType().which()) {
    case capnp::schema::Type::BOOL:
      builder.set(field, true);
      return ""_kj;
    case capnp::schema::Type::UINT32:
      builder.set(field, static_cast<uint32_t>(builder.get(field).as<uint32_t>() + 1));
      return ""_kj;
    case capnp::schema::Type::UINT64:
      // Wraps for fields that default to UINT64_MAX, which still changes the value.
      builder.set(field, builder.get(field).as<uint64_t>() + 1);
      return ""_kj;
    case capnp::schema::Type::TEXT:
      builder.set(field, capnp::Text::Reader("x"));
      return " (presence)"_kj;
    case capnp::schema::Type::DATA:
      builder.set(field, capnp::Data::Reader("x"_kjb));
      return " (presence)"_kj;
    case capnp::schema::Type::LIST:
      builder.init(field, 1);
      return " (presence)"_kj;
    default:
      KJ_FAIL_REQUIRE("extend this test for the field's type", field);
  }
}

// For every field of Capnp, nested ones included, checks that findR2JsonDifference reports the
// field when it is the only difference. Both sides start from the same message with the field's
// parents initialized: the Serde side decodes its JSON, and the Cap'n Proto side additionally
// sets the field. JsonCodec omits default values, so the JSON holds only empty parents and the
// check does not depend on the decoders agreeing about any value.
template <typename Capnp, typename Serde>
void expectEveryFieldCompared(::rust::Box<Serde> (*parseSerde)(::rust::Slice<const uint8_t>)) {
  capnp::JsonCodec codec;
  codec.handleByAnnotation<Capnp>();
  codec.setHasMode(capnp::HasMode::NON_DEFAULT);
  for (auto& path: collectLeafPaths(capnp::Schema::from<Capnp>())) {
    capnp::MallocMessageBuilder unsetMessage;
    auto unset = unsetMessage.initRoot<Capnp>();
    kj::String unused;
    initParents(capnp::toDynamic(unset), path, unused);
    auto json = codec.encode(unset.asReader());
    auto serde = parseSerde(json.asBytes().template as<kj_rs::Rust>());
    KJ_EXPECT(findR2JsonDifference(unset.asReader(), *serde) == kj::none, json);

    capnp::MallocMessageBuilder setMessage;
    auto set = setMessage.initRoot<Capnp>();
    auto difference = kj::str();
    auto parent = initParents(capnp::toDynamic(set), path, difference);
    difference = kj::str(difference, setNonDefault(parent, path.back()));
    KJ_IF_SOME(reported, findR2JsonDifference(set.asReader(), *serde)) {
      KJ_EXPECT(reported == difference, reported, json);
    } else {
      KJ_FAIL_EXPECT("findR2JsonDifference ignores a field", difference);
    }
  }
}

KJ_TEST("R2 JSON comparison covers every response field") {
  expectEveryFieldCompared<R2HeadResponse>(serde::parseR2HeadResponse);
  expectEveryFieldCompared<R2ListResponse>(serde::parseR2ListResponse);
  expectEveryFieldCompared<R2CreateMultipartUploadResponse>(
      serde::parseR2CreateMultipartUploadResponse);
  expectEveryFieldCompared<R2UploadPartResponse>(serde::parseR2UploadPartResponse);
  expectEveryFieldCompared<R2ErrorResponse>(serde::parseR2ErrorResponse);
}

KJ_TEST("R2 JSON rejection hints use fixed labels, not metadata or error text") {
  auto classify = [](kj::StringPtr json) {
    auto error = kj::runCatchingExceptions(
        [&] { (void)serde::parseR2HeadResponse(json.asBytes().as<kj_rs::Rust>()); });
    return _::classifyR2Rejection(KJ_ASSERT_NONNULL(error).getDescription());
  };
  auto expiry =
      classify(R"({"httpFields":{"cacheExpiry":"duplicate field \"size\": private"}})"_kj);
  KJ_EXPECT(expiry.reason == "invalid-u64"_kj);
  KJ_EXPECT(expiry.token == "string"_kj);

  auto checksum = classify(R"({"checksums":{"2":"not-hex"}})"_kj);
  KJ_EXPECT(checksum.reason == "invalid-hex"_kj);
  KJ_EXPECT(checksum.token == "string"_kj);

  auto unknown =
      _::classifyR2Rejection("invalid type: null, expected private at line 1 column 19"_kj);
  KJ_EXPECT(unknown.reason == "wrong-type"_kj);
  KJ_EXPECT(unknown.token == "null"_kj);

  auto malformed = _::classifyR2Rejection("private"_kj);
  KJ_EXPECT(malformed.reason == "unknown"_kj);
  KJ_EXPECT(malformed.token == "unknown"_kj);
}

KJ_TEST("R2 JSON Serde errors redact rejected response values") {
  util::Autogate::initAutogateForTest({util::AutogateKey::R2_SERDE_JSON});
  KJ_DEFER(util::Autogate::deinitAutogate());

  // A string in place of the metadata list causes Serde to quote the value in its error.
  auto error = kj::runCatchingExceptions([] {
    withR2JsonResponse<R2HeadResponse>(R"({"customFields":"private-metadata-value"})"_kj,
        serde::parseR2HeadResponse, [](const auto&) {});
  });
  auto description = KJ_ASSERT_NONNULL(error).getDescription();
  KJ_EXPECT(description.contains("R2HeadResponse"_kj));
  KJ_EXPECT(!description.contains("private-metadata-value"_kj));
}

}  // namespace
}  // namespace workerd::api::public_beta
