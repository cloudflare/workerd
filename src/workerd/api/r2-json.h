// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/api/r2-api.capnp.h>
#include <workerd/api/r2_api_serde_json_ffi.rs.h>
#include <workerd/util/autogate.h>
#include <workerd/util/sentry.h>

#include <kj-rs/convert.h>

#include <capnp/compat/json.h>
#include <capnp/message.h>
#include <capnp/schema.h>
#include <kj/debug.h>
#include <kj/exception.h>

// Decodes R2 binding responses with both JsonCodec and capnp-serde-json while the R2_SERDE_JSON
// autogate rolls out, logging where they disagree.
//
// Once R2_SERDE_JSON is enabled everywhere, remove the dual decoding:
// * withR2JsonResponse() reduces to parsing with capnp-serde-json and calling consume, without the
//   JsonCodec fallback on Serde rejection. Its call sites, in r2-bucket.c++, r2-multipart.c++ and
//   r2-rpc.c++, keep their callbacks, which can then take the Serde types rather than
//   `const auto&`.
// * Delete findR2JsonDifference() and r2-json.c++, _::logR2JsonParity(), and the comparison and
//   logging tests in r2-json-test.c++, keeping the redaction test.
// * Delete the R2_SERDE_JSON autogate, and drop the json and sentry dependencies of :r2-json in
//   BUILD.bazel. The request encoders in r2-bucket.c++ and r2-multipart.c++ still use JsonCodec,
//   which :r2 now reaches only through :r2-json, so move that dependency to :r2.

namespace workerd::api::public_beta {

// Each overload reports the first differing field as a path relative to the root. Paths can
// be logged without exposing values from R2 responses.
kj::Maybe<kj::String> findR2JsonDifference(
    R2HeadResponse::Reader capnp, const serde::R2HeadResponse& serde);
kj::Maybe<kj::String> findR2JsonDifference(
    R2ListResponse::Reader capnp, const serde::R2ListResponse& serde);
kj::Maybe<kj::String> findR2JsonDifference(R2CreateMultipartUploadResponse::Reader capnp,
    const serde::R2CreateMultipartUploadResponse& serde);
kj::Maybe<kj::String> findR2JsonDifference(
    R2UploadPartResponse::Reader capnp, const serde::R2UploadPartResponse& serde);
kj::Maybe<kj::String> findR2JsonDifference(
    R2ErrorResponse::Reader capnp, const serde::R2ErrorResponse& serde);

namespace _ {  // private

// Only fixed labels may cross the boundary from decoder errors to logs.
struct R2RejectionHints {
  kj::StringPtr reason = "unknown"_kj;
  kj::StringPtr token = "unknown"_kj;
};
R2RejectionHints classifyR2Rejection(kj::StringPtr message);

// Logs how the two decoders' results for one response differ. A systematic difference, such as
// integers above 2^53, would recur on every R2 call, so each kind of report is limited to one per
// hour per process. The limit is keyed by response type because each instantiation of this
// template has its own LOG_PERIODICALLY state; keying by field as well would be unbounded, since
// paths carry list indices. While one field keeps differing, a later difference in another field
// of the same response type goes unreported until the hour has passed.
//
// Diagnostics are best-effort: a failed log write must leave the decode outcome intact.
template <typename Capnp, typename Serde>
void logR2JsonParity(bool capnpRejected,
    const kj::Maybe<kj::Exception>& serdeError,
    typename Capnp::Reader capnpResponse,
    const kj::Maybe<::rust::Box<Serde>>& serdeResponse) {
  const auto responseType = capnp::Schema::from<Capnp>().getShortDisplayName();
  (void)kj::runCatchingExceptions([&] {
    bool serdeRejected = serdeError != kj::none;
    if (capnpRejected != serdeRejected) {
      auto rejectedBy = serdeRejected ? "capnp-serde-json" : "JsonCodec";
      // Rate-limit before scanning potentially large error messages.
      static const LogPeriodically limiter;
      if (!limiter.shouldLog()) return;
      R2RejectionHints hints;
      KJ_IF_SOME(error, serdeError) {
        hints = classifyR2Rejection(error.getDescription());
      }
      auto [reason, token] = hints;
      KJ_LOG(ERROR, "R2 JSON decoder disagreement", responseType, rejectedBy, reason, token);
    } else if (!serdeRejected) {
      kj::Maybe<kj::String> difference;
      auto comparisonError = kj::runCatchingExceptions([&] {
        difference = findR2JsonDifference(capnpResponse, *KJ_ASSERT_NONNULL(serdeResponse));
      });
      if (comparisonError != kj::none) {
        LOG_ERROR_PERIODICALLY("R2 JSON response comparison failed", responseType);
      } else KJ_IF_SOME(field, difference) {
        LOG_ERROR_PERIODICALLY("R2 JSON response mismatch", responseType, field);
      }
    }
  });
}

}  // namespace _

// Calls consume with the authoritative reader while its message is alive. Each decoder is
// attempted independently so that a rejection by either one can be detected in both gate states.
// When R2_SERDE_JSON is enabled and Serde rejects a payload that JsonCodec accepted, falls back
// to JsonCodec after logging the disagreement. The callback must return an owned result, since
// either reader can borrow from local storage.
template <typename Capnp, typename Serde, typename Consume>
auto withR2JsonResponse(kj::ArrayPtr<const char> payload,
    ::rust::Box<Serde> (*parseSerde)(::rust::Slice<const uint8_t>),
    Consume&& consume) {
  capnp::MallocMessageBuilder message;
  typename Capnp::Reader capnpResponse;
  auto capnpError = kj::runCatchingExceptions([&] {
    capnp::JsonCodec codec;
    codec.handleByAnnotation<Capnp>();
    auto root = message.initRoot<Capnp>();
    codec.decode(payload, root);
    capnpResponse = root.asReader();
  });
  kj::Maybe<::rust::Box<Serde>> serdeResponse;
  // Serde's error description can contain values from the response.
  auto serdeError = kj::runCatchingExceptions(
      [&] { serdeResponse = parseSerde(payload.asBytes().as<kj_rs::Rust>()); });

  // Called through a helper templated only on the response types, so that call sites decoding
  // the same response type share one rate limit.
  _::logR2JsonParity<Capnp, Serde>(
      capnpError != kj::none, serdeError, capnpResponse, serdeResponse);

  if (util::Autogate::isEnabled(util::AutogateKey::R2_SERDE_JSON)) {
    if (serdeError == kj::none) {
      return consume(*KJ_ASSERT_NONNULL(serdeResponse));
    }
    if (capnpError != kj::none) {
      kj::throwFatalException(KJ_EXCEPTION(FAILED, "Failed to decode R2 JSON response with Serde",
          capnp::Schema::from<Capnp>().getShortDisplayName()));
    }
    // Fall back to JsonCodec when only Serde rejects, so a stricter Serde rule does not break
    // live R2 responses (including structured errors in toError()) while parity is observed.
    return consume(capnpResponse);
  }
  KJ_IF_SOME(error, capnpError) {
    kj::throwFatalException(kj::mv(error));
  }
  return consume(capnpResponse);
}

}  // namespace workerd::api::public_beta
