// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "http.h"

#include "data-url.h"
#include "headers.h"
#include "queue.h"
#include "sockets.h"
#include "system-streams.h"
#include "util.h"
#include "worker-rpc.h"

#include <workerd/io/features.h>
#include <workerd/io/io-context.h>
#include <workerd/io/span-url-tags.h>
#include <workerd/io/stored-value.h>
#include <workerd/jsg/exception.h>
#include <workerd/jsg/ser.h>
#include <workerd/jsg/url.h>
#include <workerd/util/abortable.h>
#include <workerd/util/entropy.h>
#include <workerd/util/mimetype.h>
#include <workerd/util/stream-utils.h>
#include <workerd/util/strings.h>
#include <workerd/util/thread-scopes.h>

#include <capnp/compat/byte-stream.h>
#include <capnp/compat/http-over-capnp.capnp.h>
#include <kj/compat/url.h>
#include <kj/encoding.h>
#include <kj/memory.h>
#include <kj/parse/char.h>

#include <random>
#include <typeinfo>

namespace workerd::api {

namespace {
Request::Redirect parseRedirect(jsg::Lock& js, kj::StringPtr value) {
  KJ_IF_SOME(redirect, Request::tryParseRedirect(value)) {
    return redirect;
  }
  if (FeatureFlags::get(js).getFetchRedirectError()) {
    // Only "follow" and "manual" ignore case for compatibility; "error" follows the Fetch spec.
    if (value == "error"_kj) return Request::Redirect::ERROR;
    JSG_FAIL_REQUIRE(
        TypeError, "Invalid redirect value, must be one of \"follow\", \"manual\", or \"error\".");
  }
  JSG_FAIL_REQUIRE(TypeError,
      "Invalid redirect value. Use \"follow\" or \"manual\". To use \"error\", enable the "
      "fetch_redirect_error compatibility flag.");
}

Request::CacheMode getCacheModeFromName(kj::StringPtr value) {
  if (value == "no-store") return Request::CacheMode::NOSTORE;
  if (value == "no-cache") return Request::CacheMode::NOCACHE;
  if (value == "reload") return Request::CacheMode::RELOAD;
  JSG_FAIL_REQUIRE(TypeError, kj::str("Unsupported cache mode: ", value));
}

jsg::Optional<kj::StringPtr> getCacheModeName(Request::CacheMode mode) {
  switch (mode) {
    case (Request::CacheMode::NONE):
      return kj::none;
    case (Request::CacheMode::NOCACHE):
      return "no-cache"_kj;
    case (Request::CacheMode::NOSTORE):
      return "no-store"_kj;
    case (Request::CacheMode::RELOAD):
      return "reload"_kj;
  }
  KJ_UNREACHABLE;
}

}  // namespace

// -----------------------------------------------------------------------------
// serialization of headers
//
// http-over-capnp.capnp has a nice list of common header names, taken from the HTTP/2 standard.
// We'll use it as an optimization.
//
// Note that using numeric IDs for headers implies we lose the original capitalization. However,
// the JS Headers API doesn't actually give the application any way to observe the capitalization
// of header names -- it only becomes relevant when serializing over HTTP/1.1. And at that point,
// we are actually free to change the capitalization anyway, and we commonly do (KJ itself will
// normalize capitalization of all registered headers, and http-over-capnp also loses
// capitalization). So, it's certainly not worth it to try to keep the original capitalization
// across serialization.

Body::ExtractedBody::ExtractedBody(
    jsg::Lock& js, JsReadableStream stream, kj::Maybe<kj::String> contentType)
    : stream(kj::mv(stream)),
      contentType(kj::mv(contentType)) {
  // This check is in the constructor rather than `extractBody()`, because we often construct
  // ExtractedBodys from ReadableStreams directly.
  JSG_REQUIRE(!this->stream.isDisturbed(js), TypeError,
      "This ReadableStream is disturbed (has already been read from), and cannot "
      "be used as a body.");
}

Body::ExtractedBody Body::extractBody(jsg::Lock& js, Initializer init) {
  // The buffer-like cases below construct buffer-backed (rewindable) JsReadableStreams. The
  // buffer handling -- including copying JsBufferSource inputs (a Fetch spec requirement that
  // also severs any dependency on a detachable V8 backing store) and the no-deferred-proxying
  // rule for data with V8 heap provenance -- lives in JsReadableStream's converting constructors.
  KJ_SWITCH_ONEOF(init) {
    KJ_CASE_ONEOF(stream, JsReadableStream) {
      // ExtractedBody's constructor rejects a disturbed stream, and its message takes precedence
      // for a stream that is both, such as one tee() has left behind.
      JSG_REQUIRE(stream.isDisturbed(js) || !stream.isLocked(js), TypeError,
          "This ReadableStream is locked to a reader, and cannot be used as a body.");
      return ExtractedBody(js, kj::mv(stream));
    }
    KJ_CASE_ONEOF(gen, jsg::AsyncGeneratorIgnoringStrings<jsg::Value>) {
      return ExtractedBody(js, JsReadableStream::from(js, gen.release()));
    }
    KJ_CASE_ONEOF(text, kj::String) {
      auto contentType = kj::str(MimeType::PLAINTEXT_STRING);
      return ExtractedBody(js, JsReadableStream(js, kj::mv(text)), kj::mv(contentType));
    }
    KJ_CASE_ONEOF(bytesRef, jsg::JsRef<jsg::JsBufferSource>) {
      return ExtractedBody(js, JsReadableStream(js, kj::mv(bytesRef)));
    }
    KJ_CASE_ONEOF(blob, jsg::Ref<Blob>) {
      // Blobs always have a type, but it defaults to an empty string. We should NOT set
      // Content-Type when the blob type is empty.
      kj::Maybe<kj::String> contentType;
      kj::StringPtr blobType = blob->getType();
      if (blobType != nullptr) {
        contentType = kj::str(blobType);
      }
      return ExtractedBody(js, JsReadableStream(js, kj::mv(blob)), kj::mv(contentType));
    }
    KJ_CASE_ONEOF(formData, jsg::Ref<FormData>) {
      // Make an array of characters containing random hexadecimal digits.
      //
      // Note: Rather than use random hex digits, we could generate the hex digits by hashing the
      //   form-data content itself! This would give us pleasing assurance that our boundary string
      //   is not present in the content being divided. The downside is CPU usage if, say, a user
      //   uploads an enormous file.
      kj::FixedArray<kj::byte, 16> boundaryBuffer;
      workerd::getEntropy(boundaryBuffer);
      auto boundary = kj::encodeHex(boundaryBuffer);
      auto contentType = MimeType::formDataWithBoundary(boundary);
      return ExtractedBody(
          js, JsReadableStream(js, formData->serialize(js, boundary)), kj::mv(contentType));
    }
    KJ_CASE_ONEOF(searchParams, JsUrlSearchParams) {
      return ExtractedBody(js, JsReadableStream(js, searchParams.serialize(js)),
          MimeType::formUrlEncodedWithCharset("UTF-8"_kj));
    }
  }
  KJ_UNREACHABLE;
}

Body::Body(jsg::Lock& js, kj::Maybe<ExtractedBody> init, Headers& headers): headersRef(headers) {
  KJ_IF_SOME(i, init) {
    KJ_IF_SOME(ct, i.contentType) {
      if (!headers.hasCommon(capnp::CommonHeaderName::CONTENT_TYPE)) {
        // The spec allows the user to override the Content-Type, if they wish, so we only set
        // the Content-Type if it doesn't already exist.
        headers.setCommon(capnp::CommonHeaderName::CONTENT_TYPE, kj::mv(ct));
      } else KJ_IF_SOME(parsed, MimeType::tryParse(ct)) {
        if (MimeType::FORM_DATA == parsed) {
          // Custom content-type request/responses with FormData are broken since they require a
          // boundary parameter only the FormData serializer can provide. Let's warn if a dev does this.
          IoContext::current().logWarning(
              "A FormData body was provided with a custom Content-Type header when constructing "
              "a Request or Response object. This will prevent the recipient of the Request or "
              "Response from being able to parse the body. Consider omitting the custom "
              "Content-Type header.");
        }
      }
    }
    bodyStream = kj::mv(i.stream);
  }
}

bool Body::canRewindBody() {
  // We can only rewind null or buffer-backed bodies.
  return bodyStream.isNull() || bodyStream.isBufferBacked();
}

void Body::rewindBody(jsg::Lock& js) {
  KJ_DASSERT(canRewindBody());

  KJ_IF_SOME(rewound, bodyStream.tryClone(js)) {
    bodyStream = kj::mv(rewound);
  }
  // A null body is trivially "rewound" (there is nothing to do).
}

void Body::nullifyBody() {
  bodyStream.nullify();
}

uint64_t Body::bufferingLimit() {
  return IoContext::current().getLimitEnforcer().getBufferingLimit();
}

kj::Maybe<JsReadableStream> Body::getBody(jsg::Lock& js) {
  if (bodyStream.isNull()) {
    return kj::none;
  }
  return bodyStream.addRef(js);
}
bool Body::getBodyUsed(jsg::Lock& js) {
  return bodyStream.isDisturbed(js);
}
jsg::Promise<jsg::JsRef<jsg::JsArrayBuffer>> Body::arrayBuffer(jsg::Lock& js) {
  // A null body yields an empty result without consulting the IoContext (see bufferingLimit()).
  // See https://fetch.spec.whatwg.org/#concept-body-consume-body
  if (bodyStream.isNull()) {
    return bodyStream.arrayBuffer(js, 0);
  }
  return js.evalNow([&] { return bodyStream.arrayBuffer(js, bufferingLimit()); });
}

jsg::Promise<jsg::JsRef<jsg::JsUint8Array>> Body::bytes(jsg::Lock& js) {
  if (bodyStream.isNull()) {
    return bodyStream.bytes(js, 0);
  }
  return js.evalNow([&] { return bodyStream.bytes(js, bufferingLimit()); });
}

jsg::Promise<kj::String> Body::text(jsg::Lock& js) {
  // A null body yields an empty string without consulting the IoContext.
  // See https://fetch.spec.whatwg.org/#concept-body-consume-body
  if (bodyStream.isNull()) {
    return bodyStream.text(js, 0);
  }

  return js.evalNow([&] {
    // Check for a disturbed body before emitting the non-text warning below. (bodyStream.text()
    // performs the same check with the same error message; this one just runs first.)
    JSG_REQUIRE(!bodyStream.isDisturbed(js), TypeError,
        "Body has already been used. "
        "It can only be used once. Use tee() first if you need to read it twice.");

    // A common mistake is to call .text() on non-text content, e.g. because you're implementing a
    // search-and-replace across your whole site and you forgot that it'll apply to images too.
    // When running with a warning handler, let's warn the developer if they do this.
    auto& context = IoContext::current();
    if (context.hasWarningHandler()) {
      KJ_IF_SOME(type, headersRef.getCommon(js, capnp::CommonHeaderName::CONTENT_TYPE)) {
        maybeWarnIfNotText(js, type);
      }
    }

    return bodyStream.text(js, context.getLimitEnforcer().getBufferingLimit());
  });
}

jsg::Promise<jsg::Ref<FormData>> Body::formData(jsg::Lock& js) {
  auto formData = js.alloc<FormData>();

  return js.evalNow([&] {
    JSG_REQUIRE(!getBodyUsed(js), TypeError,
        "Body has already been used. "
        "It can only be used once. Use tee() first if you need to read it twice.");

    KJ_ASSERT(!bodyStream.isDisturbed(js));
    auto maybeContentType = headersRef.getCommon(js, capnp::CommonHeaderName::CONTENT_TYPE);

    // The body is read before the Content-Type is checked, so that an error from the body stream
    // takes precedence. A null body reads as the empty string, which FormData::parse() accepts as
    // application/x-www-form-urlencoded but not as multipart/form-data.
    // See https://fetch.spec.whatwg.org/#concept-body-consume-body
    auto limit = bodyStream.isNull() ? 0 : bufferingLimit();
    return bodyStream.text(js, limit).then(js,
        [maybeContentType = kj::mv(maybeContentType), formData = kj::mv(formData)](
            auto& js, kj::String rawText) mutable {
      auto& contentType = JSG_REQUIRE_NONNULL(maybeContentType, TypeError,
          "Parsing a Body as FormData requires a Content-Type header.");
      formData->parse(js, kj::mv(rawText), contentType,
          !FeatureFlags::get(js).getFormDataParserSupportsFiles());
      return kj::mv(formData);
    });
  });
}

jsg::Promise<jsg::Value> Body::json(jsg::Lock& js) {
  return text(js).then(js, [](jsg::Lock& js, kj::String text) { return js.parseJson(text); });
}

jsg::Promise<jsg::Ref<Blob>> Body::blob(jsg::Lock& js) {
  // Note: `self` (jsg::Ref) is captured to prevent GC from collecting this object while
  // the promise continuation is pending. Without it, the bare `this` pointer dangles.
  return arrayBuffer(js).then(
      js, [self = JSG_THIS](jsg::Lock& js, jsg::JsRef<jsg::JsArrayBuffer> buffer) mutable {
    kj::String contentType =
        kj::Maybe<kj::String>(self->headersRef.getCommon(js, capnp::CommonHeaderName::CONTENT_TYPE))
            .orDefault(nullptr);

    if (FeatureFlags::get(js).getBlobStandardMimeType()) {
      contentType = MimeType::extract(contentType)
                        .map([](MimeType&& mt) -> kj::String {
        return mt.toString();
      }).orDefault(nullptr);
    }

    return js.alloc<Blob>(js, jsg::JsBufferSource(buffer.getHandle(js)), kj::mv(contentType));
  });
}

kj::Maybe<Body::ExtractedBody> Body::clone(jsg::Lock& js) {
  if (bodyStream.isNull()) {
    return kj::none;
  }

  // tee() nullifies bodyStream and hands back two branches, each of which carries the retransmit
  // buffer (if any). We keep one branch and give the other to the new Body.
  auto tee = bodyStream.tee(js);
  bodyStream = kj::mv(tee.branch1);
  return ExtractedBody(js, kj::mv(tee.branch2));
}

// =======================================================================================

jsg::Ref<Request> Request::coerce(
    jsg::Lock& js, Request::Info input, jsg::Optional<Request::Initializer> init) {
  return input.is<jsg::Ref<Request>>() && init == kj::none
      ? kj::mv(input.get<jsg::Ref<Request>>())
      : Request::constructor(js, kj::mv(input), kj::mv(init));
}

jsg::Optional<kj::StringPtr> Request::getCache(jsg::Lock& js) {
  return getCacheModeName(cacheMode);
}
Request::CacheMode Request::getCacheMode() {
  return cacheMode;
}

jsg::Ref<Request> Request::constructor(
    jsg::Lock& js, Request::Info input, jsg::Optional<Request::Initializer> init) {
  kj::String url;
  kj::HttpMethod method = kj::HttpMethod::GET;
  kj::Maybe<jsg::Ref<Headers>> headers;
  kj::Maybe<ServiceStub> fetcher;
  kj::Maybe<jsg::Ref<AbortSignal>> signal;
  CfProperty cf;
  kj::Maybe<Body::ExtractedBody> body;
  // The body of an `input` Request, when `init` doesn't replace it.
  kj::Maybe<JsReadableStream> inputBody;
  Redirect redirect = Redirect::FOLLOW;
  CacheMode cacheMode = CacheMode::NONE;
  Response_BodyEncoding responseBodyEncoding = Response_BodyEncoding::AUTO;

  KJ_SWITCH_ONEOF(input) {
    KJ_CASE_ONEOF(u, kj::String) {
      url = kj::mv(u);

      // TODO(later): This is rather unfortunate. The original implementation of
      // this used non-standard URL parsing in violation of the spec. Unfortunately
      // some users have come to depend on the non-standard behavior so we have to
      // gate the standard behavior with a compat flag. Ideally we'd just be able to
      // use the standard parsed URL throughout all of the code but in order to
      // minimize the number of changes, we're going to ultimately end up double
      // parsing (and serializing) the URL... here we parse it with the standard
      // parser, reserialize it back into a string for the sake of not modifying
      // the rest of the implementation. Fortunately the standard parser is fast
      // but it would eventually be nice to eliminate the double parsing.
      if (FeatureFlags::get(js).getFetchStandardUrl()) {
        auto parsed = JSG_REQUIRE_NONNULL(
            jsg::Url::tryParse(url.asPtr()), TypeError, kj::str("Invalid URL: ", url));
        url = kj::str(parsed.getHref());
      }
    }
    KJ_CASE_ONEOF(r, jsg::Ref<Request>) {
      // Check to see if we're getting a new body from `init`. If so, we want to ignore `input`'s
      // body. Note that this is technically non-conformant behavior, but the spec is broken:
      // https://github.com/whatwg/fetch/issues/674
      //
      // TODO(cleanup): The body extraction logic is getting difficult to follow with the current
      //   2-pass initialization we perform (first `input`, then `init`). It'd be nice to defer
      //   checks like the one we're avoiding here until the very end, so the `init` pass has a
      //   chance to override `input`'s members *before* we check if the body we're extracting is
      //   disturbed.
      bool ignoreInputBody = false;
      KJ_IF_SOME(i, init) {
        KJ_SWITCH_ONEOF(i) {
          KJ_CASE_ONEOF(initDict, InitializerDict) {
            if (initDict.body != kj::none) {
              ignoreInputBody = true;
            }
          }
          KJ_CASE_ONEOF(otherRequest, jsg::Ref<Request>) {
            // If our initializer dictionary is another Request object, it will always have a `body`
            // property. Even if it's null, we should treat it as an explicit body rewrite.
            ignoreInputBody = true;
          }
        }
      }

      jsg::Ref<Request> oldRequest = kj::mv(r);
      url = kj::str(oldRequest->getUrl());
      method = oldRequest->method;
      headers = js.alloc<Headers>(js, *oldRequest->headers);
      cf = oldRequest->cf.deepClone(js);
      if (!ignoreInputBody) {
        JSG_REQUIRE(!oldRequest->getBodyUsed(js), TypeError,
            "Cannot reconstruct a Request with a used body.");
        inputBody = oldRequest->getBody(js);
      }
      cacheMode = oldRequest->getCacheMode();
      redirect = oldRequest->getRedirectEnum();
      fetcher = oldRequest->getFetcher();
      signal = oldRequest->getSignal(js);
    }
  }

  KJ_IF_SOME(i, init) {
    KJ_SWITCH_ONEOF(i) {
      KJ_CASE_ONEOF(initDict, InitializerDict) {
        KJ_IF_SOME(integrity, initDict.integrity) {
          JSG_REQUIRE(integrity.size() == 0, TypeError,
              "Subrequest integrity checking is not implemented. "
              "The integrity option must be either undefined or an empty string.");
        }

        KJ_IF_SOME(m, initDict.method) {
          // The Fetch spec forbids CONNECT, in any case.
          JSG_REQUIRE(
              toUpper(m) != "CONNECT", TypeError, kj::str("Invalid HTTP method string: ", m));
          KJ_IF_SOME(code, tryParseHttpMethod(m)) {
            method = code;
          } else KJ_IF_SOME(code, kj::tryParseHttpMethod(toUpper(m))) {
            method = code;
            if (!FeatureFlags::get(js).getUpperCaseAllHttpMethods()) {
              // This is actually the spec defined behavior. We're expected to only
              // upper case get, post, put, delete, head, and options per the spec.
              // Other methods, even if they would be recognized if they were uppercased,
              // are supposed to be rejected.
              // Refs: https://fetch.spec.whatwg.org/#methods
              switch (method.known()) {
                case kj::HttpMethod::Known::GET:
                case kj::HttpMethod::Known::POST:
                case kj::HttpMethod::Known::PUT:
                case kj::HttpMethod::Known::DELETE:
                case kj::HttpMethod::Known::HEAD:
                case kj::HttpMethod::Known::OPTIONS:
                  break;
                default:
                  JSG_FAIL_REQUIRE(TypeError, kj::str("Invalid HTTP method string: ", m));
              }
            }
          } else {
            JSG_FAIL_REQUIRE(TypeError, kj::str("Invalid HTTP method string: ", m));
          }
        }

        KJ_IF_SOME(h, initDict.headers) {
          headers = Headers::constructor(js, kj::mv(h));
        }

        KJ_IF_SOME(p, initDict.fetcher) {
          fetcher = kj::mv(p);
        }

        KJ_IF_SOME(s, initDict.signal) {
          // Note that since this is an optional-maybe, `s` is type Maybe<AbortSignal>. It could
          // be null. But that seems like what we want. If someone doesn't specify `signal` at all,
          // they want to inherit the `signal` property from the original request. But if they
          // explicitly say `signal: null`, they must want to drop the signal that was on the
          // original request.
          signal = kj::mv(s);
          initDict.signal = kj::none;
        }

        KJ_IF_SOME(newCf, initDict.cf) {
          // TODO(cleanup): When initDict.cf is updated to use jsg::JsRef instead
          // of jsg::V8Ref, we can clean this up a bit further.
          auto cloned = newCf.deepClone(js);
          cf = CfProperty(js, jsg::JsObject(cloned.getHandle(js)));
        }

        KJ_IF_SOME(b, kj::mv(initDict.body).orDefault(kj::none)) {
          body = Body::extractBody(js, kj::mv(b));
          JSG_REQUIRE(method != kj::HttpMethod::GET && method != kj::HttpMethod::HEAD, TypeError,
              "Request with a GET or HEAD method cannot have a body.");
        }

        KJ_IF_SOME(r, initDict.redirect) {
          redirect = parseRedirect(js, r);
        }

        KJ_IF_SOME(c, initDict.cache) {
          cacheMode = getCacheModeFromName(c);
        }

        KJ_IF_SOME(e, initDict.encodeResponseBody) {
          if (e == "manual"_kj) {
            responseBodyEncoding = Response_BodyEncoding::MANUAL;
          } else if (e == "automatic"_kj) {
            responseBodyEncoding = Response_BodyEncoding::AUTO;
          } else {
            JSG_FAIL_REQUIRE(TypeError, kj::str("encodeResponseBody: unexpected value: ", e));
          }
        }

        if (initDict.method != kj::none || initDict.body != kj::none) {
          // We modified at least one of the method or the body. In this case, we enforce the
          // spec rule that GET/HEAD requests cannot have bodies. (On the other hand, if neither
          // of these fields was modified, but the original Request object that we're rewriting
          // already represented a GET/HEAD method with a body, we allow that to pass through.
          // We support proxying such requests and rewriting their URL/headers/etc.)
          JSG_REQUIRE((method != kj::HttpMethod::GET && method != kj::HttpMethod::HEAD) ||
                  (body == kj::none && inputBody == kj::none),
              TypeError, "Request with a GET or HEAD method cannot have a body.");
        }
      }
      KJ_CASE_ONEOF(otherRequest, jsg::Ref<Request>) {
        method = otherRequest->method;
        redirect = otherRequest->redirect;
        cacheMode = otherRequest->cacheMode;
        responseBodyEncoding = otherRequest->responseBodyEncoding;
        fetcher = otherRequest->getFetcher();
        signal = otherRequest->getSignal(js);
        headers = js.alloc<Headers>(js, *otherRequest->headers);
        cf = otherRequest->cf.deepClone(js);
        KJ_IF_SOME(b, otherRequest->getBody(js)) {
          // Note that unlike when `input` (Request ctor's 1st parameter) is a Request object, here
          // we're NOT stealing the other request's body, because we're supposed to pretend that the
          // other request is just a dictionary.
          body = Body::ExtractedBody(js, kj::mv(b));
        }
      }
    }
  }

  if (headers == kj::none) {
    headers = js.alloc<Headers>();
  }

  KJ_IF_SOME(oldJsBody, inputBody) {
    // This runs after every check that can throw, so a failed construction leaves `input`
    // usable.
    //
    // The stream spec says to "create a proxy" for the passed in readable, which it
    // defines generically as creating a TransformStream and using pipeThrough to pass
    // the input stream through, giving the TransformStream's readable to the extracted
    // body below. We don't need to do that. Instead, we just create a new stream that
    // takes over ownership of the internals of the given stream (carrying the retransmit
    // buffer forward, if any). The given stream is left in a locked/disturbed mode so
    // that it can no longer be used.
    body = Body::ExtractedBody(js, oldJsBody.detach(js));
  }

  // TODO(conform): If `init` has a keepalive flag, pass it to the Body constructor.
  return js.alloc<Request>(js, method, url, redirect, KJ_ASSERT_NONNULL(kj::mv(headers)),
      kj::mv(fetcher), kj::mv(signal), kj::mv(cf), kj::mv(body), /* thisSignal */ kj::none,
      cacheMode, responseBodyEncoding);
}

jsg::Ref<Request> Request::clone(jsg::Lock& js) {
  auto headersClone = headers->clone(js);

  auto cfClone = cf.deepClone(js);
  auto bodyClone = Body::clone(js);

  return js.alloc<Request>(js, method, url, redirect, kj::mv(headersClone), getFetcher(),
      /* signal */ getSignal(js), kj::mv(cfClone), kj::mv(bodyClone), /* thisSignal */ kj::none,
      cacheMode, responseBodyEncoding);
}

kj::ArrayPtr<const char> Request::getMethod() {
  return kj::toCharSequence(method);
}
kj::StringPtr Request::getUrl() {
  return url;
}
jsg::Ref<Headers> Request::getHeaders(jsg::Lock& js) {
  return headers.addRef();
}
kj::StringPtr Request::getRedirect() {
  // TODO(cleanup): Web IDL enum <-> JS string conversion boilerplate is a common need and could be
  //   factored out.

  switch (redirect) {
    case Redirect::FOLLOW:
      return "follow";
    case Redirect::MANUAL:
      return "manual";
    case Redirect::ERROR:
      return "error";
  }

  KJ_UNREACHABLE;
}
kj::Maybe<ServiceStub> Request::getFetcher() {
  return fetcher.map([](ServiceStub& f) { return f.addRef(); });
}
kj::Maybe<jsg::Ref<AbortSignal>> Request::materializeLazySignal(jsg::Lock& js) {
  KJ_IF_SOME(lazy, lazySignal) {
    auto state = lazy->state.load(std::memory_order_acquire);
    if (state == LazyIncomingSignal::State::COMPLETED) {
      lazySignal = kj::none;
      return kj::none;
    }
    if (state == LazyIncomingSignal::State::DISCONNECTED) {
      auto s = js.alloc<AbortSignal>(kj::none, kj::none, lazy->flag);
      s->triggerAbort(
          js, JSG_KJ_EXCEPTION(DISCONNECTED, DOMAbortError, "The client has disconnected"));
      this->signal = s.addRef();
      lazySignal = kj::none;
      return kj::mv(s);
    }
    // Synchronize with WorkerEntrypoint's disconnect handler via seq_cst store(hasSignal) /
    // load(state) while holding lazy->signal lock so we can never miss a concurrent disconnect.
    auto lock = lazy->signal.lockExclusive();
    KJ_IF_SOME(existing, *lock) {
      this->signal = existing.addRef();
      lazySignal = kj::none;
      return existing.addRef();
    }
    lazy->hasSignal.store(true, std::memory_order_seq_cst);
    state = lazy->state.load(std::memory_order_seq_cst);
    if (state == LazyIncomingSignal::State::COMPLETED) {
      lazySignal = kj::none;
      return kj::none;
    }
    auto s = js.alloc<AbortSignal>(kj::none, kj::none, lazy->flag);
    if (state == LazyIncomingSignal::State::DISCONNECTED) {
      s->triggerAbort(
          js, JSG_KJ_EXCEPTION(DISCONNECTED, DOMAbortError, "The client has disconnected"));
    } else {
      *lock = s.addRef();
    }
    this->signal = s.addRef();
    lazySignal = kj::none;
    return kj::mv(s);
  }
  return kj::none;
}

kj::Maybe<jsg::Ref<AbortSignal>> Request::getSignal(jsg::Lock& js) {
  KJ_IF_SOME(s, signal) {
    return s.addRef();
  }
  return materializeLazySignal(js);
}

jsg::Optional<jsg::JsObject> Request::getCf(jsg::Lock& js) {
  return cf.get(js);
}

// If signal is given, getThisSignal returns a reference to it.
// Otherwise, we lazily create a new never-aborts AbortSignal that will not
// be used for anything because the spec wills it so.
// Note: To be pedantic, the spec actually calls for us to create a
// second AbortSignal in addition to the one being passed in, but
// that's a bit silly and unnecessary.
// The name "thisSignal" is derived from the fetch spec, which draws a
// distinction between the "signal" and "this' signal".
jsg::Ref<AbortSignal> Request::getThisSignal(jsg::Lock& js) {
  KJ_IF_SOME(s, getSignal(js)) {
    return kj::mv(s);
  }
  KJ_IF_SOME(s, thisSignal) {
    return s.addRef();
  }
  auto newSignal = js.alloc<AbortSignal>(kj::none, kj::none, AbortSignal::Flag::NEVER_ABORTS);
  thisSignal = newSignal.addRef();
  return newSignal;
}

void Request::clearSignalIfIgnoredForSubrequest(jsg::Lock& js) {
  KJ_IF_SOME(s, signal) {
    if (s->isIgnoredForSubrequests(js)) {
      signal = kj::none;
    }
  }
  KJ_IF_SOME(lazy, lazySignal) {
    if (lazy->flag == AbortSignal::Flag::IGNORE_FOR_SUBREQUESTS) {
      lazySignal = kj::none;
    }
  }
}

kj::Maybe<Request::Redirect> Request::tryParseRedirect(kj::StringPtr redirect) {
  if (strcasecmp(redirect.cStr(), "follow") == 0) {
    return Redirect::FOLLOW;
  }
  if (strcasecmp(redirect.cStr(), "manual") == 0) {
    return Redirect::MANUAL;
  }
  return kj::none;
}

void Request::shallowCopyHeadersTo(kj::HttpHeaders& out) {
  headers->shallowCopyTo(out);
}

kj::Maybe<kj::String> Request::serializeCfBlobJson(jsg::Lock& js) {
  // We need to clone the cf object if we're going to modify it. We modify it when:
  // 1. cacheMode != NONE (existing behavior: map cache option to cacheTtl/cacheLevel/etc.)
  // 2. cacheControl is not explicitly set and we need to synthesize it from cacheTtl or cacheMode
  //
  // For backward compatibility during migration, we dual-write: keep cacheTtl as-is but also
  // synthesize cacheControl so downstream services can start consuming the unified field.
  // Once downstream fully migrates to cacheControl, cacheTtl can be removed.

  bool hasCacheMode = (cacheMode != CacheMode::NONE);
  bool needsSynthesizedCacheControl = false;

  if (!hasCacheMode) {
    // Check if cf has cacheTtl but no cacheControl — we'll need to synthesize cacheControl.
    KJ_IF_SOME(cfObj, cf.get(js)) {
      if (!cfObj.has(js, "cacheControl") && cfObj.has(js, "cacheTtl")) {
        auto ttlVal = cfObj.get(js, "cacheTtl");
        needsSynthesizedCacheControl = !ttlVal.isUndefined();
      }
    }
  }

  if (!hasCacheMode && !needsSynthesizedCacheControl) {
    return cf.serialize(js);
  }

  CfProperty clone;
  KJ_IF_SOME(obj, cf.get(js)) {
    (void)obj;
    clone = cf.deepClone(js);
  } else {
    clone = CfProperty(js, js.obj());
  }
  auto obj = KJ_ASSERT_NONNULL(clone.get(js));

  constexpr int NOCACHE_TTL = -1;
  if (hasCacheMode) {
    switch (cacheMode) {
      case CacheMode::NOSTORE:
        if (obj.has(js, "cacheTtl")) {
          jsg::JsValue oldTtl = obj.get(js, "cacheTtl");
          JSG_REQUIRE(oldTtl.strictEquals(js.num(NOCACHE_TTL)), TypeError,
              kj::str("CacheTtl: ", oldTtl, ", is not compatible with cache: ",
                  getCacheModeName(cacheMode).orDefault("none"_kj), " header."));
        } else {
          obj.set(js, "cacheTtl", js.num(NOCACHE_TTL));
        }
        KJ_FALLTHROUGH;
      case CacheMode::RELOAD:
        obj.set(js, "cacheLevel", js.str("bypass"_kjc));
        break;
      case CacheMode::NOCACHE:
        obj.set(js, "cacheForceRevalidate", js.boolean(true));
        break;
      case CacheMode::NONE:
        KJ_UNREACHABLE;
    }
  }

  // Synthesize cacheControl from cacheTtl or cacheMode when cacheControl is not explicitly set.
  // This dual-writes both fields so downstream can migrate to cacheControl incrementally.
  if (!obj.has(js, "cacheControl")) {
    if (hasCacheMode) {
      // Synthesize from the cache request option.
      if (!FeatureFlags::get(js).getCacheOptionPreservesCacheControl()) {
        switch (cacheMode) {
          case CacheMode::NOSTORE:
            obj.set(js, "cacheControl", js.str("no-store"_kjc));
            break;
          case CacheMode::NOCACHE:
            obj.set(js, "cacheControl", js.str("no-cache"_kjc));
            break;
          case CacheMode::RELOAD:
            break;
          case CacheMode::NONE:
            KJ_UNREACHABLE;
        }
      }
    } else if (obj.has(js, "cacheTtl")) {
      // Synthesize from cacheTtl value: positive/zero → max-age=N, -1 → no-store.
      jsg::JsValue ttlVal = obj.get(js, "cacheTtl");
      if (ttlVal.strictEquals(js.num(NOCACHE_TTL))) {
        obj.set(js, "cacheControl", js.str("no-store"_kjc));
      } else KJ_IF_SOME(ttlInt, ttlVal.tryCast<jsg::JsInt32>()) {
        auto ttl = KJ_ASSERT_NONNULL(ttlInt.value(js));
        obj.set(js, "cacheControl", js.str(kj::str("max-age=", ttl)));
      }
    }
  }

  return clone.serialize(js);
}

void RequestInitializerDict::validate(jsg::Lock& js) {
  KJ_IF_SOME(c, cache) {
    // Check compatibility flag
    JSG_REQUIRE(FeatureFlags::get(js).getCacheOptionEnabled(), Error,
        kj::str("The 'cache' field on 'RequestInitializerDict' is not implemented."));

    // Validate that the cache type is valid
    auto cacheMode = getCacheModeFromName(c);

    bool invalidNoCache =
        !FeatureFlags::get(js).getCacheNoCache() && (cacheMode == Request::CacheMode::NOCACHE);
    bool invalidReload =
        !FeatureFlags::get(js).getCacheReload() && (cacheMode == Request::CacheMode::RELOAD);
    JSG_REQUIRE(
        !invalidNoCache && !invalidReload, TypeError, kj::str("Unsupported cache mode: ", c));
  }

  // Validate mutual exclusion of cf.cacheControl with cf.cacheTtl and the cache request option.
  // cacheControl provides explicit Cache-Control header override and cannot be combined with
  // cacheTtl (which sets a simplified TTL) or the cache option (which maps to cacheTtl internally).
  // cacheTtlByStatus is allowed alongside cacheControl since they serve different purposes.
  KJ_IF_SOME(cfRef, cf) {
    auto cfObj = jsg::JsObject(cfRef.getHandle(js));
    if (cfObj.has(js, "cacheControl")) {
      auto cacheControlVal = cfObj.get(js, "cacheControl");
      if (!cacheControlVal.isUndefined()) {
        // cacheControl + cacheTtl → throw
        if (cfObj.has(js, "cacheTtl")) {
          auto cacheTtlVal = cfObj.get(js, "cacheTtl");
          JSG_REQUIRE(cacheTtlVal.isUndefined(), TypeError,
              "The 'cacheControl' and 'cacheTtl' options on cf are mutually exclusive. "
              "Use 'cacheControl' for explicit Cache-Control header directives, "
              "or 'cacheTtl' for a simplified TTL, but not both.");
        }
        // cacheControl + cache option (no-store/no-cache) → throw
        // The cache request option maps to cacheTtl internally, so they conflict.
        JSG_REQUIRE(cache == kj::none, TypeError,
            "The 'cacheControl' option on cf cannot be used together with the 'cache' "
            "request option. The 'cache' option ('no-store'/'no-cache') maps to cache TTL "
            "behavior internally, which conflicts with explicit Cache-Control directives.");
      }
    }
  }

  KJ_IF_SOME(e, encodeResponseBody) {
    JSG_REQUIRE(e == "manual"_kj || e == "automatic"_kj, TypeError,
        kj::str("encodeResponseBody: unexpected value: ", e));
  }
}

void Request::serialize(jsg::Lock& js,
    jsg::Serializer& serializer,
    const jsg::TypeHandler<RequestInitializerDict>& initDictHandler) {
  serializer.writeLengthDelimited(url);

  // Our strategy is to construct an initializer dict object and serialize that as a JS object.
  // This makes the deserialization end really simple (just call the constructor), and it also
  // gives us extensibility: we can add new fields without having to bump the serialization tag.
  // clang-format off
  serializer.write(js, jsg::JsValue(initDictHandler.wrap(js, RequestInitializerDict{
    // GET is the default, so only serialize the method if it's something else.
    .method = method == kj::HttpMethod::GET ? jsg::Optional<kj::String>() : kj::str(method),

    .headers = headers.addRef(),

    .body = getBody(js).map([](JsReadableStream stream) -> Body::Initializer {
      // JsReadableStream is one of the possible variants of Body::Initializer.
      return kj::mv(stream);
    }),

    // The deserializing constructor defaults to "follow".
    .redirect = redirect == Redirect::FOLLOW ? kj::Maybe<kj::String>(kj::none)
                                             : kj::str(getRedirect()),

    // We have to ignore .fetcher for serialization. We can't simply fail if a fetcher is present
    // because requests received by the top-level fetch handler actually have .fetcher set to
    // the hidden "next" binding, which historically could be different from null (although in
    // practice these days it is always the same). We obviously want to be able to serialize
    // requests received by the top-level fetch handler so... we have to ignore this. This
    // property should probably go away in any case.

    .cf = cf.getRef(js),

    .cache = getCacheModeName(cacheMode).map(
        [](kj::StringPtr name) -> kj::String { return kj::str(name); }),

    // .mode is unimplemented
    // .credentials is unimplemented
    // .referrer is unimplemented
    // .referrerPolicy is unimplemented
    // .integrity is required to be empty

    // If an AbortSignal is present, we'll try to serialize it. As of this writing, AbortSignal
    // is not serializable, but we could add support for sending it over RPC in the future.
    //
    // Note we have to double-Maybe this, so that if no signal is present, the property is absent
    // instead of `null`.
    .signal =
        signal.map([&js](jsg::Ref<AbortSignal>& s) -> kj::Maybe<jsg::Ref<AbortSignal>> {
      if (s->isIgnoredForSubrequests(js)) {
        return kj::none;
      }

      return s.addRef();
    }),

    // Only serialize responseBodyEncoding if it's not the default AUTO
    .encodeResponseBody = responseBodyEncoding == Response_BodyEncoding::AUTO
        ? jsg::Optional<kj::String>()
        : kj::str("manual")
  })));
}

jsg::Ref<Request> Request::deserialize(jsg::Lock& js,
    rpc::SerializationTag tag,
    jsg::Deserializer& deserializer,
    const jsg::TypeHandler<RequestInitializerDict>& initDictHandler) {
  auto url = deserializer.readLengthDelimitedString();
  auto init = KJ_UNWRAP_OR(initDictHandler.tryUnwrap(js, deserializer.readValue(js)), {
    JSG_FAIL_REQUIRE(DOMDataCloneError,
        "Deserialization failed: could not deserialize Request initializer");
  });
  // The constructor clones `cf` with JSON.stringify(), which can run JavaScript, and none can run
  // while V8 reads a value. So the request is made without it, and given the clone once the value
  // has been read.
  auto cf = kj::mv(init.cf);
  init.cf = kj::none;
  auto request = Request::constructor(js, kj::mv(url), kj::mv(init));
  KJ_IF_SOME(c, cf) {
    deserializer.afterRead([request = request.addRef(), cf = kj::mv(c)](jsg::Lock& js) mutable {
      auto cloned = cf.deepClone(js);
      request->cf = CfProperty(js, jsg::JsObject(cloned.getHandle(js)));
    });
  }
  return request;
}

// =======================================================================================

namespace {
constexpr kj::StringPtr defaultStatusText(uint statusCode) {
  // RFC 7231 recommendations, unless otherwise specified.
  // https://tools.ietf.org/html/rfc7231#section-6.1
#define STATUS(code, text) case code: return text##_kj
  switch (statusCode) {
    // Status code 0 is used exclusively with error responses
    // created using Response.error()
    STATUS(0, "");
    STATUS(100, "Continue");
    STATUS(101, "Switching Protocols");
    STATUS(102, "Processing");   // RFC 2518, WebDAV
    STATUS(103, "Early Hints");  // RFC 8297
    STATUS(200, "OK");
    STATUS(201, "Created");
    STATUS(202, "Accepted");
    STATUS(203, "Non-Authoritative Information");
    STATUS(204, "No Content");
    STATUS(205, "Reset Content");
    STATUS(206, "Partial Content");
    STATUS(207, "Multi-Status");      // RFC 4918, WebDAV
    STATUS(208, "Already Reported");  // RFC 5842, WebDAV
    STATUS(226, "IM Used");           // RFC 3229
    STATUS(300, "Multiple Choices");
    STATUS(301, "Moved Permanently");
    STATUS(302, "Found");
    STATUS(303, "See Other");
    STATUS(304, "Not Modified");
    STATUS(305, "Use Proxy");

    STATUS(307, "Temporary Redirect");
    STATUS(308, "Permanent Redirect");  // RFC 7538
    STATUS(400, "Bad Request");
    STATUS(401, "Unauthorized");
    STATUS(402, "Payment Required");
    STATUS(403, "Forbidden");
    STATUS(404, "Not Found");
    STATUS(405, "Method Not Allowed");
    STATUS(406, "Not Acceptable");
    STATUS(407, "Proxy Authentication Required");
    STATUS(408, "Request Timeout");
    STATUS(409, "Conflict");
    STATUS(410, "Gone");
    STATUS(411, "Length Required");
    STATUS(412, "Precondition Failed");
    STATUS(413, "Payload Too Large");
    STATUS(414, "URI Too Long");
    STATUS(415, "Unsupported Media Type");
    STATUS(416, "Range Not Satisfiable");
    STATUS(417, "Expectation Failed");
    STATUS(418, "I'm a teapot");          // RFC 2324
    STATUS(421, "Misdirected Request");   // RFC 7540
    STATUS(422, "Unprocessable Entity");  // RFC 4918, WebDAV
    STATUS(423, "Locked");                // RFC 4918, WebDAV
    STATUS(424, "Failed Dependency");     // RFC 4918, WebDAV
    STATUS(426, "Upgrade Required");
    STATUS(428, "Precondition Required");            // RFC 6585
    STATUS(429, "Too Many Requests");                // RFC 6585
    STATUS(431, "Request Header Fields Too Large");  // RFC 6585
    STATUS(451, "Unavailable For Legal Reasons");    // RFC 7725
    STATUS(500, "Internal Server Error");
    STATUS(501, "Not Implemented");
    STATUS(502, "Bad Gateway");
    STATUS(503, "Service Unavailable");
    STATUS(504, "Gateway Timeout");
    STATUS(505, "HTTP Version Not Supported");
    STATUS(506, "Variant Also Negotiates");          // RFC 2295
    STATUS(507, "Insufficient Storage");             // RFC 4918, WebDAV
    STATUS(508, "Loop Detected");                    // RFC 5842, WebDAV
    STATUS(510, "Not Extended");                     // RFC 2774
    STATUS(511, "Network Authentication Required");  // RFC 6585
    default:
      // If we don't recognize the status code, check which range it falls into and use the status
      // code class defined by RFC 7231, section 6, as the status text.
      if (statusCode >= 200 && statusCode < 300) {
        return "Successful"_kj;
      } else if (statusCode >= 300 && statusCode < 400) {
        return "Redirection"_kj;
      } else if (statusCode >= 400 && statusCode < 500) {
        return "Client Error"_kj;
      } else if (statusCode >= 500 && statusCode < 600) {
        return "Server Error"_kj;
      } else {
        return ""_kj;
      }
  }
#undef STATUS
}

constexpr bool isNullBodyStatusCode(uint statusCode) {
  switch (statusCode) {
    // Fetch spec section 2.2.3 defines these status codes as null body statuses:
    // https://fetch.spec.whatwg.org/#null-body-status
    case 101:
    case 204:
    case 205:
    case 304:
      return true;
    default:
      return false;
  }
}

constexpr bool isRedirectStatusCode(uint statusCode) {
  switch (statusCode) {
    // Fetch spec section 2.2.3 defines these status codes as redirect statuses:
    // https://fetch.spec.whatwg.org/#redirect-status
    case 301:
    case 302:
    case 303:
    case 307:
    case 308:
      return true;
    default:
      return false;
  }
}

// Throws TypeError if `statusText` is not acceptable as a Response's status message.
void validateStatusText(jsg::Lock& js, kj::StringPtr statusText) {
  if (FeatureFlags::get(js).getPedanticWpt()) {
    // ResponseInit.statusText is a WebIDL ByteString, so each UTF-16 code unit must be at most
    // 0xFF, and the Fetch spec additionally requires it to match the HTTP reason-phrase
    // production, *( HTAB / SP / VCHAR / obs-text ).
    // https://fetch.spec.whatwg.org/#initialize-a-response
    auto utf16 = kj::encodeUtf16(statusText);
    for (char16_t c: utf16) {
      JSG_REQUIRE(c <= 0xFF && (c == '\t' || (c >= 0x20 && c != 0x7F)), TypeError,
          "Invalid statusText");
    }
    return;
  }

  // Disallow control characters (especially \r and \n) in statusText since it could allow
  // header injection.
  //
  // TODO(cleanup): Once this is deployed, update open-source KJ HTTP to do this automatically.
  for (char c: statusText) {
    if (static_cast<byte>(c) < 0x20u) {
      JSG_FAIL_REQUIRE(TypeError, "Invalid statusText");
    }
  }
}
}  // namespace

Response::Response(jsg::Lock& js,
    int statusCode,
    kj::Maybe<kj::String> statusText,
    jsg::Ref<Headers> headers,
    CfProperty&& cf,
    kj::Maybe<Body::ExtractedBody> body,
    kj::Array<kj::String> urlList,
    kj::Maybe<jsg::Ref<WebSocket>> webSocket,
    Response::BodyEncoding bodyEncoding)
    : Body(js, kj::mv(body), *headers),
      statusCode(statusCode),
      statusText(kj::mv(statusText)),
      headers(kj::mv(headers)),
      cf(kj::mv(cf)),
      urlList(kj::mv(urlList)),
      webSocket(kj::mv(webSocket)),
      bodyEncoding(bodyEncoding),
      asyncContext(jsg::AsyncContextFrame::currentRef(js)) {}

jsg::Ref<Response> Response::error(jsg::Lock& js) {
  auto guard =
      FeatureFlags::get(js).getPedanticWpt() ? Headers::Guard::IMMUTABLE : Headers::Guard::NONE;
  return js.alloc<Response>(js, 0, kj::none, js.alloc<Headers>(guard), CfProperty(), kj::none);
}

jsg::Ref<Response> Response::constructor(jsg::Lock& js,
    jsg::Optional<kj::Maybe<Body::Initializer>> optionalBodyInit,
    jsg::Optional<Initializer> maybeInit) {
  auto bodyInit = kj::mv(optionalBodyInit).orDefault(kj::none);
  Initializer init = kj::mv(maybeInit).orDefault(InitializerDict());

  int statusCode = 200;
  BodyEncoding bodyEncoding = Response::BodyEncoding::AUTO;

  kj::Maybe<kj::String> statusText;
  kj::Maybe<Body::ExtractedBody> body = kj::none;
  jsg::Ref<Headers> headers = nullptr;
  CfProperty cf;
  kj::Maybe<jsg::Ref<WebSocket>> webSocket = kj::none;

  KJ_SWITCH_ONEOF(init) {
    KJ_CASE_ONEOF(initDict, InitializerDict) {
      KJ_IF_SOME(status, initDict.status) {
        statusCode = status;
      }
      KJ_IF_SOME(t, initDict.statusText) {
        statusText = kj::mv(t);
      }
      KJ_IF_SOME(v, initDict.encodeBody) {
        if (v == "manual"_kj) {
          bodyEncoding = Response::BodyEncoding::MANUAL;
        } else if (v == "automatic"_kj) {
          bodyEncoding = Response::BodyEncoding::AUTO;
        } else {
          JSG_FAIL_REQUIRE(TypeError, kj::str("encodeBody: unexpected value: ", v));
        }
      }

      KJ_IF_SOME(initHeaders, initDict.headers) {
        headers = Headers::constructor(js, kj::mv(initHeaders));
      } else {
        headers = js.alloc<Headers>();
      }

      KJ_IF_SOME(newCf, initDict.cf) {
        // TODO(cleanup): When initDict.cf is updated to use jsg::JsRef instead
        // of jsg::V8Ref, we can clean this up a bit further.
        auto cloned = newCf.deepClone(js);
        cf = CfProperty(js, jsg::JsObject(cloned.getHandle(js)));
      }

      KJ_IF_SOME(ws, initDict.webSocket) {
        KJ_IF_SOME(ws2, ws) {
          webSocket = ws2.addRef();
        }
      }
    }
    KJ_CASE_ONEOF(otherResponse, jsg::Ref<Response>) {
      // Note that in a true Fetch-conformant implementation, this entire case is enabled by Web IDL
      // treating objects as dictionaries. However, some of our Response class's properties are
      // jsg::WontImplement, which prevent us from relying on that Web IDL behavior ourselves.

      statusCode = otherResponse->statusCode;
      bodyEncoding = otherResponse->bodyEncoding;
      statusText = otherResponse->statusText.clone();
      headers = js.alloc<Headers>(js, *otherResponse->headers);
      cf = otherResponse->cf.deepClone(js);
      KJ_IF_SOME(otherWs, otherResponse->webSocket) {
        webSocket = otherWs.addRef();
      }
    }
  }

  if (webSocket == kj::none) {
    JSG_REQUIRE(statusCode >= 200 && statusCode <= 599, RangeError,
        "Responses may only be constructed with status codes in the range 200 to 599, inclusive.");
  } else {
    JSG_REQUIRE(
        statusCode == 101, RangeError, "Responses with a WebSocket must have status code 101.");
  }

  KJ_IF_SOME(s, statusText) {
    validateStatusText(js, s);
  }

  KJ_IF_SOME(bi, bodyInit) {
    body = Body::extractBody(js, kj::mv(bi));
    if (isNullBodyStatusCode(statusCode)) {
      // TODO(conform): We *should* fail unconditionally here, but during the Workers beta we
      //   allowed Responses to have null body statuses with non-null, zero-length bodies. In order
      //   not to break anything in production, for now we allow the author to construct a Response
      //   with a zero-length buffer, but we give them a console warning. If we can ever verify that
      //   no one relies on this behavior, we should remove this non-conformity.

      // Fail if the body is not backed by a buffer (i.e., it's an opaque ReadableStream).
      auto& extractedBody = KJ_ASSERT_NONNULL(body);
      JSG_REQUIRE(extractedBody.stream.isBufferBacked(), TypeError,
          "Response with null body status (101, 204, 205, or 304) cannot have a body.");

      // Fail if the body is backed by a non-zero-length buffer.
      JSG_REQUIRE(KJ_ASSERT_NONNULL(extractedBody.stream.tryGetLength(js)) == 0, TypeError,
          "Response with null body status (101, 204, 205, or 304) cannot have a body.");

      auto& context = IoContext::current();
      if (context.hasWarningHandler()) {
        context.logWarning(kj::str("Constructing a Response with a null body status (", statusCode,
            ") and a non-null, "
            "zero-length body. This is technically incorrect, and we recommend you update your "
            "code to explicitly pass in a `null` body, e.g. `new Response(null, { status: ",
            statusCode,
            ", ... })`. (We continue to allow the zero-length body behavior because it "
            "was previously the only way to construct a Response with a null body status. This "
            "behavior may change in the future.)"));
      }

      // Treat the zero-length body as a null body.
      body = kj::none;
    }
  }

  return js.alloc<Response>(js, statusCode, kj::mv(statusText), kj::mv(headers),
      kj::mv(cf), kj::mv(body), nullptr, kj::mv(webSocket), bodyEncoding);
}

jsg::Ref<Response> Response::redirect(jsg::Lock& js, kj::String url, jsg::Optional<int> status) {
  auto statusCode = status.orDefault(302);
  if (!isRedirectStatusCode(statusCode)) {
    JSG_FAIL_REQUIRE(RangeError,
        kj::str(statusCode,
            " is not a redirect status code. "
            "It must be one of: 301, 302, 303, 307, or 308."));
  }

  // TODO(conform): The URL is supposed to be parsed relative to the "current setting's object's API
  //   base URL".
  kj::String parsedUrl = nullptr;
  if (FeatureFlags::get(js).getSpecCompliantResponseRedirect()) {
    auto parsed = JSG_REQUIRE_NONNULL(
        jsg::Url::tryParse(url.asPtr()), TypeError, "Unable to parse URL: ", url);
    parsedUrl = kj::str(parsed.getHref());
  } else {
    auto urlOptions = kj::Url::Options{.percentDecode = false, .allowEmpty = true};
    auto maybeParsedUrl = kj::Url::tryParse(url.asPtr(), kj::Url::REMOTE_HREF, urlOptions);
    if (maybeParsedUrl == kj::none) {
      JSG_FAIL_REQUIRE(TypeError, kj::str("Unable to parse URL: ", url));
    }
    parsedUrl = KJ_ASSERT_NONNULL(kj::mv(maybeParsedUrl)).toString();
  }

  if (!kj::HttpHeaders::isValidHeaderValue(parsedUrl)) {
    JSG_FAIL_REQUIRE(
        TypeError, kj::str("Redirect URL cannot contain '\\r', '\\n', or '\\0': ", url));
  }

  // Build our headers object with `Location` set to the parsed URL.
  kj::HttpHeaders kjHeaders(IoContext::current().getHeaderTable());
  kjHeaders.set(kj::HttpHeaderId::LOCATION, kj::mv(parsedUrl));
  auto headers = js.alloc<Headers>(js, kjHeaders, Headers::Guard::IMMUTABLE);

  return js.alloc<Response>(js, statusCode, kj::none, kj::mv(headers), nullptr, kj::none);
}

jsg::Ref<Response> Response::json_(
    jsg::Lock& js, jsg::JsValue any, jsg::Optional<Initializer> maybeInit) {

  const auto maybeSetContentType = [](jsg::Lock& js, auto headers) {
    if (!headers->hasCommon(capnp::CommonHeaderName::CONTENT_TYPE)) {
      headers->setCommon(capnp::CommonHeaderName::CONTENT_TYPE, MimeType::JSON.toString());
    }
    return kj::mv(headers);
  };

  // While this all looks a bit complicated, all the following is doing is checking
  // to see if maybeInit contains a content-type header. If it does, the existing
  // value is left alone. If it does not, then we set the value of content-type
  // to the default content type for JSON payloads. The reason this all looks a bit
  // complicated is that maybeInit is an optional kj::OneOf that might be either
  // a dict or a jsg::Ref<Response>. If it is a dict, then the optional headers
  // field is also an optional kj::OneOf that can be either a dict or a jsg::Ref<Headers>.
  // We have to deal with all of the various possibilities here to set the content-type
  // appropriately.
  KJ_IF_SOME(init, maybeInit) {
    KJ_SWITCH_ONEOF(init) {
      KJ_CASE_ONEOF(dict, InitializerDict) {
        KJ_IF_SOME(headers, dict.headers) {
          dict.headers = maybeSetContentType(js, Headers::constructor(js, kj::mv(headers)));
        } else {
          dict.headers = maybeSetContentType(js, js.alloc<Headers>());
        }
      }
      KJ_CASE_ONEOF(res, jsg::Ref<Response>) {
        auto newInit = InitializerDict{
          .status = res->statusCode,
          .statusText = res->statusText.clone(),
          .headers = maybeSetContentType(js, Headers::constructor(js, res->headers.addRef())),
          .cf = res->cf.getRef(js),
          .encodeBody =
              kj::str(res->bodyEncoding == Response::BodyEncoding::MANUAL ? "manual" : "automatic"),
        };

        KJ_IF_SOME(otherWs, res->webSocket) {
          newInit.webSocket = otherWs.addRef();
        }

        maybeInit = kj::mv(newInit);
      }
    }
  } else {
    maybeInit = InitializerDict{
      .headers = maybeSetContentType(js, js.alloc<Headers>()),
    };
  }

  auto json = any.toJson(js);
  if (FeatureFlags::get(js).getPedanticWpt()) {
    // JSON.stringify() returns undefined for values that have no JSON representation, such as a
    // symbol, a function, undefined, or an object whose toJSON() returns one of these. V8's
    // JSON::Stringify() API converts that result to the string "undefined", which is never valid
    // JSON text, so it identifies these values unambiguously.
    JSG_REQUIRE(json != "undefined"_kj, TypeError,
        "Response.json() requires a value that can be serialized to JSON.");
  }
  return constructor(js, kj::Maybe(kj::mv(json)), kj::mv(maybeInit));
}

jsg::Ref<Response> Response::clone(jsg::Lock& js) {
  JSG_REQUIRE(
      webSocket == kj::none, TypeError, "Cannot clone a response to a WebSocket handshake.");

  auto headersClone = headers->clone(js);
  auto cfClone = cf.deepClone(js);

  auto bodyClone = Body::clone(js);

  auto urlListClone = KJ_MAP(url, urlList) { return kj::str(url); };

  return js.alloc<Response>(js, statusCode,
      statusText.clone(),
      kj::mv(headersClone), kj::mv(cfClone), kj::mv(bodyClone), kj::mv(urlListClone));
}

namespace {

// Optional fast-path output stream interface implemented by in-memory response pipes so
// Response::send() can deliver a buffered identity body synchronously without creating a
// WritableStreamSink, pumpTo coroutine, or DeferredProxy promise chain.
class DirectBufferedResponseOutputStream: public kj::AsyncOutputStream {
 public:
  virtual bool tryWriteComplete(kj::ArrayPtr<const kj::byte> data) = 0;
};

}  // namespace

kj::Promise<DeferredProxy<void>> Response::send(jsg::Lock& js,
    kj::HttpService::Response& outer,
    SendOptions options,
    kj::Maybe<const kj::HttpHeaders&> maybeReqHeaders) {
  JSG_REQUIRE(!getBodyUsed(js), TypeError,
      "Body has already been used. "
      "It can only be used once. Use tee() first if you need to read it twice.");

  // Careful: Keep in mind that the promise we return could be canceled in which case `outer` will
  // be destroyed. Additionally, the response body stream we get from calling send() must itself
  // be destroyed before `outer` is destroyed. So, it's important to make sure that only the
  // promise we return encapsulates any task that might write to the response body. We can't, for
  // example, put the response body into a JS heap object. That should all be fine as long as we
  // use a pumpTo() that can be canceled.

  auto& context = IoContext::current();
  kj::HttpHeaders outHeaders(context.getHeaderTable());
  headers->shallowCopyTo(outHeaders);

  KJ_IF_SOME(ws, webSocket) {
    // `Response::acceptWebSocket()` can throw if we did not ask for a WebSocket. This
    // would promote a js client error into an uncatchable server error. Thus, we throw early here
    // if we do not expect a WebSocket. This could also be a 426 status code response, but we think
    // that the majority of our users expect us to throw on a client-side fetch error instead of
    // returning a 4xx status code. A 426 status code error _might_ be more appropriate if the
    // request headers originate from outside the worker developer's control (e.g. a client
    // application by some other party).
    JSG_REQUIRE(options.allowWebSocket, TypeError,
        "Worker tried to return a WebSocket in a response to a request "
        "which did not contain the header \"Upgrade: websocket\".");

    const bool hasEnabledWebSocketCompression = FeatureFlags::get(js).getWebSocketCompression();

    if (hasEnabledWebSocketCompression &&
        outHeaders.get(kj::HttpHeaderId::SEC_WEBSOCKET_EXTENSIONS) == kj::none) {
      // Since workerd uses `MANUAL_COMPRESSION` mode for websocket compression, we need to
      // pass the headers we want to support to `acceptWebSocket()`.
      KJ_IF_SOME(config, ws->getPreferredExtensions(kj::WebSocket::ExtensionsContext::RESPONSE)) {
        // We try to get extensions for use in a response (i.e. for a server side websocket).
        // This allows us to `optimizedPumpTo()` `webSocket`.
        outHeaders.set(kj::HttpHeaderId::SEC_WEBSOCKET_EXTENSIONS, kj::mv(config));
      } else {
        // `webSocket` is not a WebSocketImpl, we want to support whatever valid config the client
        // requested, so we'll just use the client's requested headers.
        KJ_IF_SOME(reqHeaders, maybeReqHeaders) {
          KJ_IF_SOME(value, reqHeaders.get(kj::HttpHeaderId::SEC_WEBSOCKET_EXTENSIONS)) {
            outHeaders.setPtr(kj::HttpHeaderId::SEC_WEBSOCKET_EXTENSIONS, value);
          }
        }
      }
    } else if (!hasEnabledWebSocketCompression) {
      // While we guard against an origin server including `Sec-WebSocket-Extensions` in a Response
      // (we don't send the extension in an offer, and if the server includes it in a response we
      // will reject the connection), a Worker could still explicitly add the header to a Response.
      outHeaders.unset(kj::HttpHeaderId::SEC_WEBSOCKET_EXTENSIONS);
    }

    auto clientSocket = outer.acceptWebSocket(outHeaders);
    auto wsPromise = ws->couple(js, kj::mv(clientSocket), context.getMetrics());

    KJ_IF_SOME(a, context.getActor()) {
      KJ_IF_SOME(hib, a.getHibernationManager()) {
        // We attach a reference to the deferred proxy task so the HibernationManager lives at least
        // as long as the websocket connection.
        // The actor still retains its reference to the manager, so any subsequent requests prior
        // to hibernation will not need to re-obtain a reference.
        wsPromise = wsPromise.attach(kj::mv(hib));
      }
    }
    return wsPromise;
  } else KJ_IF_SOME(jsBody, getBody(js)) {
    auto encoding = getContentEncoding(context, outHeaders, bodyEncoding, FeatureFlags::get(js));
    auto flushAfterWrite = FlushCompressionAfterWrite::NO;
    if (encoding != StreamEncoding::IDENTITY) {
      KJ_IF_SOME(contentType, outHeaders.get(kj::HttpHeaderId::CONTENT_TYPE)) {
        KJ_IF_SOME(mimeType, MimeType::extract(contentType)) {
          if (mimeType == MimeType::EVENT_STREAM) {
            flushAfterWrite = FlushCompressionAfterWrite::YES;
          }
        }
      }
    }
    if (encoding == StreamEncoding::IDENTITY) {
      KJ_IF_SOME(buffer, jsBody.tryConsumeBuffer(js)) {
        auto bodyOut = outer.send(
            statusCode, getReasonPhrase(), outHeaders, static_cast<uint64_t>(buffer->view.size()));
        KJ_IF_SOME(directOut,
            kj::dynamicDowncastIfAvailable<DirectBufferedResponseOutputStream>(*bodyOut)) {
          if (directOut.tryWriteComplete(buffer->view)) {
            return newNoopDeferredProxy();
          }
        }
        auto finishBodyOut = [](kj::Own<kj::AsyncOutputStream> bodyOut) -> kj::Promise<void> {
          KJ_IF_SOME(ee, kj::dynamicDowncastIfAvailable<capnp::ExplicitEndOutputStream>(*bodyOut)) {
            return ee.end().attach(kj::mv(bodyOut));
          } else KJ_IF_SOME(aio, kj::dynamicDowncastIfAvailable<kj::AsyncIoStream>(*bodyOut)) {
            aio.shutdownWrite();
          }
          return kj::READY_NOW;
        };
        if (buffer->view.size() == 0) {
          return DeferredProxy<void>{finishBodyOut(kj::mv(bodyOut))};
        }
        auto view = buffer->view;
        bool needsExplicitEnd =
            kj::dynamicDowncastIfAvailable<capnp::ExplicitEndOutputStream>(*bodyOut) != kj::none ||
            kj::dynamicDowncastIfAvailable<kj::AsyncIoStream>(*bodyOut) != kj::none;
        auto writePromise = bodyOut->write(view);
        if (!needsExplicitEnd) {
          return DeferredProxy<void>{writePromise.attach(kj::mv(bodyOut), kj::mv(buffer))};
        }
        return DeferredProxy<void>{writePromise.then(
            [bodyOut = kj::mv(bodyOut), buffer = kj::mv(buffer), finishBodyOut]() mutable {
              return finishBodyOut(kj::mv(bodyOut));
            })};
      }
    }
    auto maybeLength = jsBody.tryGetLength(js, encoding);
    auto stream = newSystemStream(
        outer.send(statusCode, getReasonPhrase(), outHeaders, maybeLength), encoding, context,
        flushAfterWrite);
    // We need to enter the AsyncContextFrame that was captured when the
    // Response was created before starting the loop.
    jsg::AsyncContextFrame::Scope scope(js, asyncContext);
    return jsBody.pumpTo(js, kj::mv(stream), EndStream::YES);
  } else {
    outer.send(statusCode, getReasonPhrase(), outHeaders, static_cast<uint64_t>(0));
    return newNoopDeferredProxy();
  }
}

int Response::getStatus() {
  return statusCode;
}
kj::StringPtr Response::getStatusText() {
  KJ_IF_SOME(text, statusText) {
    return text;
  }
  // The Fetch spec leaves the status message empty unless something sets it.
  return ""_kj;
}
kj::StringPtr Response::getReasonPhrase() {
  KJ_IF_SOME(text, statusText) {
    return text;
  }
  return defaultStatusText(statusCode);
}
jsg::Ref<Headers> Response::getHeaders(jsg::Lock& js) {
  return headers.addRef();
}

bool Response::getOk() {
  return statusCode >= 200 && statusCode < 300;
}
bool Response::getRedirected() {
  return urlList.size() > 1;
}
kj::StringPtr Response::getUrl() {
  if (urlList.size() > 0) {
    // We're supposed to drop any fragment from the URL. Instead of doing it here, we rely on the
    // code that calls the Response constructor (e.g. makeHttpResponse()) to drop the fragments
    // before giving the stringified URL to us.
    return urlList.back();
  } else {
    // Per spec, if the URL list is empty, we return an empty string. I dunno, man.
    return "";
  }
}

kj::Maybe<jsg::Ref<WebSocket>> Response::getWebSocket(jsg::Lock& js) {
  return webSocket.map([&](jsg::Ref<WebSocket>& ptr) { return ptr.addRef(); });
}

jsg::Optional<jsg::JsObject> Response::getCf(jsg::Lock& js) {
  return cf.get(js);
}

void Response::serialize(jsg::Lock& js,
    jsg::Serializer& serializer,
    const jsg::TypeHandler<InitializerDict>& initDictHandler,
    const jsg::TypeHandler<kj::Maybe<JsReadableStream>>& streamHandler) {
  serializer.write(js, jsg::JsValue(streamHandler.wrap(js, getBody(js))));

  // As with Request, we serialize the initializer dict as a JS object.
  serializer.write(js,
      jsg::JsValue(initDictHandler.wrap(js,
          InitializerDict{
            .status = statusCode == 200 ? jsg::Optional<int>() : statusCode,
            .statusText = statusText.map([](auto& txt) { return kj::str(txt); }),
            .headers = headers.addRef(),
            .cf = cf.getRef(js),

            // If a WebSocket is present, we'll try to serialize it. As of this writing, WebSocket
            // is not serializable, but we could add support for sending it over RPC in the future.
            //
            // Note we have to double-Maybe this, so that if no signal is present, the property is absent
            // instead of `null`.
            .webSocket =
                webSocket.map([](jsg::Ref<WebSocket>& s) -> kj::Maybe<jsg::Ref<WebSocket>> {
    return s.addRef();
  }),

            .encodeBody = bodyEncoding == BodyEncoding::AUTO ? jsg::Optional<kj::String>()
                                                             : kj::str("manual"),
          })));
}

jsg::Ref<Response> Response::deserialize(jsg::Lock& js,
    rpc::SerializationTag tag,
    jsg::Deserializer& deserializer,
    const jsg::TypeHandler<InitializerDict>& initDictHandler,
    const jsg::TypeHandler<kj::Maybe<JsReadableStream>>& streamHandler) {
  auto body = KJ_UNWRAP_OR(streamHandler.tryUnwrap(js, deserializer.readValue(js)), {
    JSG_FAIL_REQUIRE(DOMDataCloneError,
        "Deserialization failed: could not deserialize Response body");
  });
  auto init = KJ_UNWRAP_OR(initDictHandler.tryUnwrap(js, deserializer.readValue(js)), {
    JSG_FAIL_REQUIRE(DOMDataCloneError,
        "Deserialization failed: could not deserialize Response initializer");
  });

  // If the status code is zero, then it was an error response. We cannot
  // use the Response::constructor.
  KJ_IF_SOME(status, init.status) {
    if (status == 0) {
      return Response::error(js);
    }
  }

  // As for a Request (Request::deserialize()), `cf` is cloned once the value has been read.
  auto cf = kj::mv(init.cf);
  init.cf = kj::none;
  auto response = Response::constructor(js, kj::mv(body), kj::mv(init));
  KJ_IF_SOME(c, cf) {
    deserializer.afterRead([response = response.addRef(), cf = kj::mv(c)](jsg::Lock& js) mutable {
      auto cloned = cf.deepClone(js);
      response->cf = CfProperty(js, jsg::JsObject(cloned.getHandle(js)));
    });
  }
  return response;
}

// =======================================================================================

jsg::Ref<Request> FetchEvent::getRequest() {
  return request.addRef();
}

kj::Maybe<jsg::Promise<jsg::Ref<Response>>> FetchEvent::getResponsePromise(jsg::Lock& js) {
  KJ_SWITCH_ONEOF(state) {
    KJ_CASE_ONEOF(_, AwaitingRespondWith) {
      state = ResponseSent();
      return kj::none;
    }
    KJ_CASE_ONEOF(called, RespondWithCalled) {
      auto result = kj::mv(called.promise);
      state = ResponseSent();
      return kj::mv(result);
    }
    KJ_CASE_ONEOF(_, ResponseSent) {
      KJ_FAIL_REQUIRE("can only call getResponsePromise() once");
    }
  }
  KJ_UNREACHABLE;
}

void FetchEvent::respondWith(jsg::Lock& js, jsg::Promise<jsg::Ref<Response>> promise) {
  // The runtime uses the canceled flag to skip default handling once a response is provided.
  // A passive listener must still be able to respond, so this bypasses the passive check.
  forcePreventDefault();

  if (IoContext::current().hasOutputGate()) {
    // Once a Response is returned, we need to apply the output lock.
    promise = promise.then(js, [](jsg::Lock& js, jsg::Ref<Response>&& response) {
      auto& context = IoContext::current();
      return context.awaitIo(js, context.waitForOutputLocks(),
          [response = kj::mv(response)](jsg::Lock&) mutable { return kj::mv(response); });
    });
  }

  KJ_SWITCH_ONEOF(state) {
    KJ_CASE_ONEOF(_, AwaitingRespondWith) {
      state = RespondWithCalled{kj::mv(promise)};
    }
    KJ_CASE_ONEOF(called, RespondWithCalled) {
      JSG_FAIL_REQUIRE(DOMInvalidStateError,
          "FetchEvent.respondWith() has already been called; it can only be called once.");
    }
    KJ_CASE_ONEOF(_, ResponseSent) {
      JSG_FAIL_REQUIRE(DOMInvalidStateError,
          "Too late to call FetchEvent.respondWith(). It must be called synchronously in the "
          "event handler.");
    }
  }

  stopImmediatePropagation();
}

void FetchEvent::passThroughOnException() {
  IoContext::current().setFailOpen();
}

// =======================================================================================

namespace {

// Fetch spec requires (suggests?) 20: https://fetch.spec.whatwg.org/#http-redirect-fetch
constexpr auto MAX_REDIRECT_COUNT = 20;

// When the HTTP client failed to parse the response head, why. kj-hyper says so in an
// INVALID_RESPONSE_DETAIL_ID detail. kj's HttpClient, which sets no detail, fails with one of these
// descriptions, which an embedder's HttpClientErrorHandler may prefix.
kj::Maybe<kj::ArrayPtr<const char>> invalidResponseReason(const kj::Exception& exception) {
  KJ_IF_SOME(reason, exception.getDetail(jsg::INVALID_RESPONSE_DETAIL_ID)) {
    return reason.asChars();
  }
  static constexpr kj::StringPtr DESCRIPTIONS[] = {
    "Response headers have no terminal newline."_kj,
    "Invalid response status line"_kj,
    "The headers sent by the server are not valid."_kj,
  };
  auto description = exception.getDescription();
  for (const auto& text: DESCRIPTIONS) {
    KJ_IF_SOME(start, description.find(text)) {
      return description.slice(start).asArray();
    }
  }
  return kj::none;
}

// When the connection for a request couldn't be made, for example because its host didn't resolve
// or its TLS handshake failed, the cause, from kj-hyper's CONNECT_FAILED_DETAIL_ID detail.
kj::Maybe<kj::ArrayPtr<const char>> connectFailureReason(const kj::Exception& exception) {
  KJ_IF_SOME(reason, exception.getDetail(jsg::CONNECT_FAILED_DETAIL_ID)) {
    return reason.asChars();
  }
  return kj::none;
}

// Setup spans stay on the native stack so that they finish before fetch returns its JS promise.
// Keep the fetch span as the propagated parent of the outgoing request.
class FetchSetupTrace {
 public:
  void start(TraceContext& traceContext) {
    setup = traceContext.getInternalSpanParent().newOptionalChild("fetch_setup"_kjc);
    startPhase("fetch_get_client"_kjc);
  }

  void startPhase(kj::ConstString name) {
    phase.end();
    phase = setup.newChild(kj::mv(name));
  }

  void end() {
    phase.end();
    setup.end();
  }

 private:
  SpanBuilder setup{nullptr};
  SpanBuilder phase{nullptr};
};

struct PreparedFetchRequest {
  kj::HttpHeaders headers;
  kj::String url;
};

PreparedFetchRequest prepareFetchRequest(Request& request,
    kj::ArrayPtr<const kj::Url> urlList,
    kj::Maybe<TraceContext>& traceContext) {
  auto& ioContext = IoContext::current();
  kj::HttpHeaders headers(ioContext.getHeaderTable());
  request.shallowCopyHeadersTo(headers);

  auto headerIds = ioContext.getHeaderIds();
  switch (request.getCacheMode()) {
    case Request::CacheMode::RELOAD:
      KJ_FALLTHROUGH;
    case Request::CacheMode::NOSTORE:
      KJ_FALLTHROUGH;
    case Request::CacheMode::NOCACHE:
      if (headers.get(headerIds.cacheControl) == kj::none) {
        headers.setPtr(headerIds.cacheControl, "no-cache");
      }
      if (headers.get(headerIds.pragma) == kj::none) {
        headers.setPtr(headerIds.pragma, "no-cache");
      }
      KJ_FALLTHROUGH;
    case Request::CacheMode::NONE:
      break;
    default:
      KJ_UNREACHABLE;
  }

  auto url = uriEncodeControlChars(urlList.back().toString(kj::Url::HTTP_PROXY_REQUEST));

  KJ_IF_SOME(ctx, traceContext) {
    ctx.setTag("network.protocol.name"_kjc, "http"_kjc);
    ctx.setTag("network.protocol.version"_kjc, "HTTP/1.1"_kjc);
    ctx.setTag("http.request.method"_kjc, kj::str(request.getMethodEnum()));
    if (urlList.size() == 1) {
      // case: No redirect
      // The original URL also preserves legacy relative Durable Object requests.
      setUrlTags(ctx, request.getUrl());
    } else {
      // Use the dispatch URL so redirect userinfo is not added to telemetry. Fragments are
      // retained for tracing even though they are not transmitted.
      auto spanUrl = kj::str(url);
      KJ_IF_SOME(fragment, urlList.back().fragment) {
        spanUrl = kj::str(spanUrl, '#', uriEncodeControlChars(fragment.asBytes()));
      }
      setUrlTags(ctx, spanUrl);
    }

    KJ_IF_SOME(userAgent, headers.get(headerIds.userAgent)) {
      ctx.setTag("user_agent.original"_kjc, userAgent);
    }
    KJ_IF_SOME(contentType, headers.get(headerIds.contentType)) {
      ctx.setTag("http.request.header.content-type"_kjc, contentType);
    }
    KJ_IF_SOME(contentLength, headers.get(headerIds.contentLength)) {
      ctx.setTag("http.request.header.content-length"_kjc, contentLength);
    }
    KJ_IF_SOME(accept, headers.get(headerIds.accept)) {
      ctx.setTag("http.request.header.accept"_kjc, accept);
    }
    KJ_IF_SOME(acceptEncoding, headers.get(headerIds.acceptEncoding)) {
      ctx.setTag("http.request.header.accept-encoding"_kjc, acceptEncoding);
    }
  }

  return {kj::mv(headers), kj::mv(url)};
}

// Whether a fetch goes to the placeholder host of a binding that is implemented with an internal
// fetch (AI, D1, Workflows, Browser Rendering, Images, Vectorize). Such a fetch is an
// implementation detail of the binding: it opens no user span, so the binding's own span (e.g.
// `d1_run`) is the subrequest's user span parent. The hosts are the Workers Observability tail
// worker's, which used to drop these spans when they ended.
//
// TODO(cleanup): Remove once every binding talks to its backend over JSRPC. Workflows already
// do, so `workflow-binding.local` no longer occurs in workerd. Images and AI do for some methods.
// `fake.host` comes from Browser Rendering's `@cloudflare/puppeteer`, which ships in the user's
// bundle rather than in workerd. Matching by host also omits the span of a user's own fetch to
// one of these hosts.
bool isInternalBindingFetch(const kj::Url& url) {
  constexpr kj::StringPtr INTERNAL_HOSTS[] = {"workers-binding.ai"_kj, "d1"_kj,
    "workflow-binding.local"_kj, "fake.host"_kj, "js.images.cloudflare.com"_kj,
    "vector-search"_kj};
  kj::ArrayPtr<const char> host = url.host;
  KJ_IF_SOME(colon, url.host.findFirst(':')) {
    host = host.first(colon);
  }
  for (const auto& internalHost: INTERNAL_HOSTS) {
    if (host == internalHost.asArray()) return true;
  }
  return false;
}

struct ActorFetchFailure {
  kj::Exception exception;
};

template <typename T>
using ActorFetchAttemptResult = kj::OneOf<T, ActorFetchFailure>;

// The retry policy a fetch to `target` runs under, or none if the target does not support actor
// call retries. A stub's own policy applies when it was given one. Otherwise the runtime's default
// applies.
kj::Maybe<ActorRetryPolicy> tryGetActorRetryPolicy(ServiceTarget& target) {
  if (!target.supportsActorCallRetries()) return kj::none;
  KJ_IF_SOME(userPolicy, target.getUserDefinedRetryPolicy()) {
    return ActorRetryPolicy::userDefined(userPolicy);
  }
  return ActorRetryPolicy::systemDefault();
}

kj::Maybe<kj::Rc<ActorCallRetryState>> makeActorCallRetryState(
    ServiceTarget& target, Request& request, kj::TimePoint callStart) {
  auto policy = KJ_UNWRAP_OR_RETURN(tryGetActorRetryPolicy(target), kj::none);
  auto& context = IoContext::current();
  auto config = ActorCallRetryState::Config{
    .callType = ActorRetryCallType::FETCH,
    .enforcementEnabled = ActorRetryGateEnabled::YES,
    .payloadReplayable = ActorCallPayloadReplayable(request.canRewindBody()),
  };
  return kj::rc<ActorCallRetryState>(
      context.getIoChannelFactory().getTimer(), context.getMetrics(), config, policy, callStart);
}

template <typename T>
kj::Promise<ActorFetchAttemptResult<T>> captureActorFetchAttempt(jsg::Lock& js,
    kj::Maybe<jsg::Ref<AbortSignal>>& signal,
    kj::Promise<T> promise,
    kj::Rc<ActorCallRetryState> retryState) {
  auto result = kj::mv(promise)
      .then([](T&& result) -> ActorFetchAttemptResult<T> { return kj::mv(result); })
      .catch_([retryState = retryState.addRef()](
                  kj::Exception&& exception) mutable -> ActorFetchAttemptResult<T> {
    retryState->maybeStartRetryLatencyTimer(exception);
    return ActorFetchFailure{kj::mv(exception)};
  });
  return AbortSignal::maybeCancelWrap(js, signal, kj::mv(result))
      .catch_([retryState = kj::mv(retryState)](
                  kj::Exception&& exception) mutable -> kj::Promise<ActorFetchAttemptResult<T>> {
    retryState->recordCanceled();
    return kj::mv(exception);
  });
}

jsg::Promise<jsg::Ref<Response>> fetchImplNoOutputLockAttempt(jsg::Lock& js,
    ServiceStub fetcher,
    jsg::Ref<Request> jsRequest,
    kj::Vector<kj::Url> urlList,
    kj::Maybe<kj::Rc<ActorCallRetryState>> retryState);

// `callStart` is the actor call's start, carried so that a redirect shares the call's retry
// timeout. It is none for fetches that are not actor calls.
jsg::Promise<jsg::Ref<Response>> handleHttpResponse(jsg::Lock& js,
    ServiceStub fetcher,
    jsg::Ref<Request> jsRequest,
    kj::Vector<kj::Url> urlList,
    kj::HttpClient::Response&& response,
    kj::Maybe<kj::TimePoint> callStart);
jsg::Promise<jsg::Ref<Response>> handleHttpRedirectResponse(jsg::Lock& js,
    ServiceStub fetcher,
    jsg::Ref<Request> jsRequest,
    kj::Vector<kj::Url> urlList,
    uint status,
    kj::StringPtr location,
    kj::Maybe<kj::TimePoint> callStart);

jsg::Promise<jsg::Ref<Response>> handleWebSocketFetchResponse(jsg::Lock& js,
    ServiceStub fetcher,
    jsg::Ref<Request> jsRequest,
    kj::Vector<kj::Url> urlList,
    kj::Own<kj::HttpClient> client,
    kj::Maybe<jsg::Ref<AbortSignal>> signal,
    kj::HttpClient::WebSocketResponse response,
    kj::Maybe<kj::TimePoint> callStart) {
  KJ_SWITCH_ONEOF(response.webSocketOrBody) {
    KJ_CASE_ONEOF(body, kj::Own<kj::AsyncInputStream>) {
      body = body.attach(kj::mv(client));
      return handleHttpResponse(js, kj::mv(fetcher), kj::mv(jsRequest), kj::mv(urlList),
          {response.statusCode, response.statusText, response.headers, kj::mv(body)}, callStart);
    }
    KJ_CASE_ONEOF(webSocket, kj::Own<kj::WebSocket>) {
      KJ_ASSERT(response.statusCode == 101);
      webSocket = webSocket.attach(kj::mv(client));
      KJ_IF_SOME(s, signal) {
        if (s->getAborted(js)) {
          return js.rejectedPromise<jsg::Ref<Response>>(s->getReason(js));
        }
        auto cancellation = s->newCanceler(js);
        webSocket = kj::refcounted<AbortableWebSocket>(kj::mv(webSocket),
            kj::mv(cancellation.canceler), kj::mv(cancellation.registration));
      }
      return js.resolvedPromise(makeHttpResponse(js, jsRequest->getMethodEnum(), kj::mv(urlList),
          response.statusCode, response.statusText, *response.headers, newNullInputStream(),
          js.alloc<WebSocket>(js, kj::mv(webSocket)), jsRequest->getResponseBodyEncoding(),
          kj::mv(signal)));
    }
  }
  KJ_UNREACHABLE;
}

class DirectBufferedResponseStream: public kj::AsyncInputStream {
 public:
  // If the entire response body has already been received and the underlying HTTP service task
  // has completed without error, transfers ownership of the complete body bytes so the caller can
  // back the ReadableStream with a MemorySource (enabling synchronous tryGetBufferedBody() reads).
  virtual kj::Maybe<kj::Array<kj::byte>> tryTakeCompleteBuffer() = 0;
};

class EmptyAsyncInputStream final: public kj::AsyncInputStream {
 public:
  kj::Promise<size_t> tryRead(void*, size_t, size_t) override {
    return size_t(0);
  }
  kj::Maybe<uint64_t> tryGetLength() override {
    return uint64_t(0);
  }
};

class DiscardingAsyncOutputStream final: public kj::AsyncOutputStream {
 public:
  kj::Promise<void> write(kj::ArrayPtr<const kj::byte>) override {
    return kj::READY_NOW;
  }
  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>>) override {
    return kj::READY_NOW;
  }
  kj::Promise<void> whenWriteDisconnected() override {
    return kj::NEVER_DONE;
  }
};

class EmptyResponseInputStream final: public DirectBufferedResponseStream {
 public:
  explicit EmptyResponseInputStream(kj::Maybe<uint64_t> expectedSize): expectedSize(expectedSize) {}

  kj::Promise<size_t> tryRead(void*, size_t, size_t) override {
    return size_t(0);
  }
  kj::Maybe<uint64_t> tryGetLength() override {
    return expectedSize;
  }
  kj::Maybe<kj::Array<kj::byte>> tryTakeCompleteBuffer() override {
    // Only expose as a complete empty memory buffer when the stream is genuinely empty (not a HEAD
    // response carrying a non-zero Content-Length hint).
    if (expectedSize.orDefault(0) == 0) {
      return kj::Array<kj::byte>(nullptr);
    }
    return kj::none;
  }

 private:
  kj::Maybe<uint64_t> expectedSize;
};

// In-memory buffered one-way response pipe with a 64 KiB inline buffer. Small/fast responses
// complete synchronously into the buffer before the fetch() continuation wakes V8, letting
// makeHttpResponse() hand the bytes directly to newMemorySource() (zero extra event-loop
// round-trips or isolate re-locks for arrayBuffer()/text()/json()). Larger or slow/streaming
// responses seamlessly fall back to streaming with 64 KiB backpressure.
struct BufferedResponsePipe {
  static constexpr size_t kBufferCap = 65536;

  struct State final: public kj::Refcounted {
    kj::Vector<kj::byte> buf;
    size_t readPos = 0;
    kj::Maybe<uint64_t> expectedSize;
    bool writerEof = false;
    bool readerGone = false;
    bool taskDone = false;
    kj::Maybe<kj::Exception> taskError;
    kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> waitingReader;
    kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> waitingWriter;
    kj::Maybe<kj::Own<kj::PromiseFulfiller<void>>> disconnectFulfiller;

    explicit State(kj::Maybe<uint64_t> expectedSize): expectedSize(expectedSize) {
      KJ_IF_SOME(sz, expectedSize) {
        if (sz > 0 && sz <= kBufferCap) {
          buf.reserve(static_cast<size_t>(sz));
        }
      }
    }

    size_t unread() const {
      return buf.size() - readPos;
    }

    void compactIfEmpty() {
      if (readPos == buf.size() && readPos > 0) {
        buf.clear();
        readPos = 0;
      }
    }

    void wakeReader() {
      KJ_IF_SOME(f, waitingReader) {
        auto fulfiller = kj::mv(f);
        waitingReader = kj::none;
        fulfiller->fulfill();
      }
    }

    void wakeWriter() {
      KJ_IF_SOME(f, waitingWriter) {
        auto fulfiller = kj::mv(f);
        waitingWriter = kj::none;
        fulfiller->fulfill();
      }
    }

    void wakeDisconnect() {
      KJ_IF_SOME(f, disconnectFulfiller) {
        auto fulfiller = kj::mv(f);
        disconnectFulfiller = kj::none;
        fulfiller->fulfill();
      }
    }
  };

  class OutputEnd final: public DirectBufferedResponseOutputStream {
   public:
    explicit OutputEnd(kj::Own<State> state): state(kj::mv(state)) {}
    ~OutputEnd() noexcept(false) {
      state->writerEof = true;
      state->wakeReader();
    }

    bool tryWriteComplete(kj::ArrayPtr<const kj::byte> data) override {
      if (state->readerGone || state->unread() + data.size() > kBufferCap) {
        return false;
      }
      if (data.size() > 0) {
        state->compactIfEmpty();
        state->buf.addAll(data);
      }
      state->writerEof = true;
      state->wakeReader();
      return true;
    }

    kj::Promise<void> write(kj::ArrayPtr<const kj::byte> data) override {
      if (state->readerGone) {
        return KJ_EXCEPTION(DISCONNECTED, "HTTP response stream canceled by reader");
      }
      if (data.size() == 0) {
        return kj::READY_NOW;
      }
      if (state->unread() + data.size() <= kBufferCap) {
        state->compactIfEmpty();
        state->buf.addAll(data);
        state->wakeReader();
        return kj::READY_NOW;
      }
      return writeSlow(data);
    }

    kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override {
      if (state->readerGone) {
        return KJ_EXCEPTION(DISCONNECTED, "HTTP response stream canceled by reader");
      }
      size_t total = 0;
      for (auto piece: pieces) {
        total += piece.size();
      }
      if (total == 0) {
        return kj::READY_NOW;
      }
      if (state->unread() + total <= kBufferCap) {
        state->compactIfEmpty();
        for (auto piece: pieces) {
          state->buf.addAll(piece);
        }
        state->wakeReader();
        return kj::READY_NOW;
      }
      return writePiecesSlow(pieces);
    }

    kj::Promise<void> whenWriteDisconnected() override {
      if (state->readerGone) {
        return kj::READY_NOW;
      }
      auto paf = kj::newPromiseAndFulfiller<void>();
      state->disconnectFulfiller = kj::mv(paf.fulfiller);
      return kj::mv(paf.promise);
    }

   private:
    kj::Promise<void> writeSlow(kj::ArrayPtr<const kj::byte> data) {
      while (data.size() > 0) {
        if (state->readerGone) {
          kj::throwException(KJ_EXCEPTION(DISCONNECTED, "HTTP response stream canceled by reader"));
        }
        state->compactIfEmpty();
        size_t avail = kBufferCap > state->unread() ? kBufferCap - state->unread() : 0;
        if (avail == 0) {
          auto paf = kj::newPromiseAndFulfiller<void>();
          state->waitingWriter = kj::mv(paf.fulfiller);
          co_await paf.promise;
          continue;
        }
        size_t n = kj::min(data.size(), avail);
        state->buf.addAll(data.first(n));
        data = data.slice(n);
        state->wakeReader();
      }
    }

    kj::Promise<void> writePiecesSlow(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) {
      for (auto piece: pieces) {
        if (piece.size() > 0) {
          co_await writeSlow(piece);
        }
      }
    }

    kj::Own<State> state;
  };

  class InputEnd final: public DirectBufferedResponseStream {
   public:
    explicit InputEnd(kj::Own<State> state): state(kj::mv(state)) {}
    ~InputEnd() noexcept(false) {
      state->readerGone = true;
      state->wakeWriter();
      state->wakeDisconnect();
      // Destroy completionTask before `state` so the service task is canceled cleanly.
      completionTask = nullptr;
    }

    void setCompletionTask(kj::Promise<void> task) {
      completionTask = task.then(
                               [s = state.get()]() {
                                 s->taskDone = true;
                                 s->wakeReader();
                               },
                               [s = state.get()](kj::Exception&& e) {
                                 s->taskError = kj::mv(e);
                                 s->taskDone = true;
                                 s->wakeReader();
                               })
                           .eagerlyEvaluate(nullptr);
    }

    kj::Maybe<uint64_t> tryGetLength() override {
      return state->expectedSize;
    }

    kj::Maybe<kj::Array<kj::byte>> tryTakeCompleteBuffer() override {
      if (state->writerEof && state->taskDone && state->taskError == kj::none &&
          state->readPos == 0) {
        if (state->expectedSize.orDefault(state->buf.size()) == state->buf.size()) {
          return state->buf.releaseAsArray();
        }
      }
      return kj::none;
    }

    kj::Promise<size_t> tryRead(void* dst, size_t minBytes, size_t maxBytes) override {
      if (maxBytes == 0) {
        return size_t(0);
      }
      if (state->unread() >= minBytes) {
        size_t n = kj::min(state->unread(), maxBytes);
        memcpy(dst, state->buf.begin() + state->readPos, n);
        state->readPos += n;
        state->compactIfEmpty();
        state->wakeWriter();
        return n;
      }
      if (state->writerEof && state->taskDone) {
        KJ_IF_SOME(e, state->taskError) {
          return e.clone();
        }
        if (state->unread() > 0) {
          size_t n = kj::min(state->unread(), maxBytes);
          memcpy(dst, state->buf.begin() + state->readPos, n);
          state->readPos += n;
          state->compactIfEmpty();
          return n;
        }
        return size_t(0);
      }
      return tryReadSlow(static_cast<kj::byte*>(dst), minBytes, maxBytes);
    }

   private:
    kj::Promise<size_t> tryReadSlow(kj::byte* dst, size_t minBytes, size_t maxBytes) {
      size_t total = 0;
      while (total < minBytes) {
        if (state->unread() > 0) {
          size_t n = kj::min(state->unread(), maxBytes - total);
          memcpy(dst + total, state->buf.begin() + state->readPos, n);
          state->readPos += n;
          total += n;
          state->compactIfEmpty();
          state->wakeWriter();
          if (total >= minBytes) {
            break;
          }
        }
        if (state->writerEof && state->taskDone) {
          KJ_IF_SOME(e, state->taskError) {
            kj::throwException(e.clone());
          }
          break;
        }
        auto paf = kj::newPromiseAndFulfiller<void>();
        state->waitingReader = kj::mv(paf.fulfiller);
        co_await paf.promise;
      }
      co_return total;
    }

    // Declaration order matters: `completionTask` must be destroyed BEFORE `state`.
    kj::Own<State> state;
    kj::Promise<void> completionTask = nullptr;
  };
};

// Zero-copy AsyncInputStream backed directly by a buffer-backed JsReadableStream::Buffer.
// Avoids allocating a OneWayPipe, WritableStreamSink, pumpTo task, and waitUntil task for
// in-memory POST/PUT request bodies (strings, ArrayBuffers, TypedArrays, Blobs, etc.).
class BufferedRequestAsyncInputStream final: public kj::AsyncInputStream {
 public:
  explicit BufferedRequestAsyncInputStream(kj::Arc<JsReadableStream::Buffer> buffer)
      : buffer(kj::mv(buffer)) {}

  kj::Maybe<uint64_t> tryGetLength() override {
    return buffer->view.size();
  }

  kj::Promise<size_t> tryRead(void* dst, size_t minBytes, size_t maxBytes) override {
    size_t avail = buffer->view.size() - pos;
    size_t n = kj::min(avail, maxBytes);
    if (n > 0) {
      memcpy(dst, buffer->view.begin() + pos, n);
      pos += n;
    }
    return n;
  }

 private:
  kj::Arc<JsReadableStream::Buffer> buffer;
  size_t pos = 0;
};

// Direct HttpService::Response driver for HTTP fetch() calls, avoiding kj::HttpClientAdapter's
// redundant URL/header clones, request pipe allocation for empty bodies, and extra promise/adapter
// wrappers.
class DirectHttpFetchOperation final: public kj::HttpService::Response, public kj::Refcounted {
 public:
  DirectHttpFetchOperation(kj::Own<WorkerInterface> service,
      kj::HttpMethod method,
      kj::String url,
      kj::HttpHeaders headers,
      kj::Maybe<kj::Own<kj::AsyncInputStream>> requestBodyIn,
      kj::Own<kj::PromiseFulfiller<kj::HttpClient::Response>> fulfiller)
      : service(kj::mv(service)),
        url(kj::mv(url)),
        headers(kj::mv(headers)),
        requestBodyIn(kj::mv(requestBodyIn)),
        method(method),
        fulfiller(kj::mv(fulfiller)) {}

  static kj::AsyncInputStream& emptyInputStream() {
    static EmptyAsyncInputStream instance;
    return instance;
  }

  static kj::Own<kj::AsyncOutputStream> nullOutputStream() {
    static DiscardingAsyncOutputStream instance;
    return kj::Own<kj::AsyncOutputStream>(&instance, kj::NullDisposer::instance);
  }

  void start() {
    auto& bodyRef = requestBodyIn.map([](kj::Own<kj::AsyncInputStream>& s) -> kj::AsyncInputStream& {
      return *s;
    }).orDefault(emptyInputStream());
    auto p = service->request(method, url, headers, bodyRef, *this);
    taskCreated = true;

    auto wrapped = kj::mv(p).then([this]() {
      if (!sendCalled && fulfiller->isWaiting()) {
        fulfiller->reject(
            KJ_EXCEPTION(DISCONNECTED, "HTTP service returned without sending a response"));
      }
    });

    if (pendingInput != nullptr) {
      auto* input = pendingInput;
      pendingInput = nullptr;
      input->setCompletionTask(kj::mv(wrapped).attach(kj::addRef(*this)));
    } else KJ_IF_SOME(empty, pendingEmpty) {
      auto emptyResp = kj::mv(empty);
      pendingEmpty = kj::none;
      task = kj::mv(wrapped)
                 .then(
                     [this, emptyResp = kj::mv(emptyResp)]() mutable {
                       fulfiller->fulfill({
                         emptyResp.statusCode,
                         kj::mv(emptyResp.statusText),
                         kj::mv(emptyResp.headers),
                         kj::heap<EmptyResponseInputStream>(emptyResp.expectedBodySize),
                       });
                     },
                     [this](kj::Exception&& exception) {
                       if (fulfiller->isWaiting()) {
                         fulfiller->reject(kj::mv(exception));
                       }
                     })
                 .eagerlyEvaluate(nullptr);
    } else {
      task = kj::mv(wrapped).eagerlyEvaluate([this](kj::Exception&& exception) {
        if (fulfiller->isWaiting()) {
          fulfiller->reject(kj::mv(exception));
        } else {
          kj::throwRecoverableException(kj::mv(exception));
        }
      });
    }
  }

  kj::Own<kj::AsyncOutputStream> send(uint statusCode,
      kj::StringPtr statusText,
      const kj::HttpHeaders& responseHeaders,
      kj::Maybe<uint64_t> expectedBodySize = kj::none) override {
    sendCalled = true;
    auto statusTextCopy = kj::str(statusText);
    auto headersCopy = kj::heap(responseHeaders.clone());

    if (method == kj::HttpMethod::HEAD || expectedBodySize.orDefault(1) == 0) {
      if (!taskCreated) {
        pendingEmpty.emplace(PendingEmpty{
          statusCode, kj::mv(statusTextCopy), kj::mv(headersCopy), expectedBodySize});
      } else {
        task = kj::mv(task)
                   .then(
                       [this, statusCode, statusTextCopy = kj::mv(statusTextCopy),
                           headersCopy = kj::mv(headersCopy), expectedBodySize]() mutable {
                         fulfiller->fulfill({
                           statusCode,
                           kj::mv(statusTextCopy),
                           kj::mv(headersCopy),
                           kj::heap<EmptyResponseInputStream>(expectedBodySize),
                         });
                       },
                       [this](kj::Exception&& exception) {
                         if (fulfiller->isWaiting()) {
                           fulfiller->reject(kj::mv(exception));
                         }
                       })
                   .eagerlyEvaluate(nullptr);
      }
      return nullOutputStream();
    }

    auto state = kj::refcounted<BufferedResponsePipe::State>(expectedBodySize);
    auto input = kj::heap<BufferedResponsePipe::InputEnd>(kj::addRef(*state));
    if (!taskCreated) {
      pendingInput = input.get();
    } else {
      input->setCompletionTask(kj::mv(task).attach(kj::addRef(*this)));
    }
    fulfiller->fulfill({
      statusCode,
      kj::mv(statusTextCopy),
      kj::mv(headersCopy),
      kj::mv(input),
    });
    return kj::heap<BufferedResponsePipe::OutputEnd>(kj::mv(state));
  }

  kj::Own<kj::WebSocket> acceptWebSocket(const kj::HttpHeaders&) override {
    KJ_FAIL_REQUIRE("a WebSocket was not requested");
  }

 private:
  struct PendingEmpty {
    uint statusCode;
    kj::String statusText;
    kj::Own<kj::HttpHeaders> headers;
    kj::Maybe<uint64_t> expectedBodySize;
  };

  // Declaration order matters: `task` must be destroyed BEFORE `service`, `url`, `headers`,
  // and `requestBodyIn` because `service->request()` borrows them.
  kj::Own<WorkerInterface> service;
  kj::String url;
  kj::HttpHeaders headers;
  kj::Maybe<kj::Own<kj::AsyncInputStream>> requestBodyIn;
  kj::HttpMethod method;
  kj::Own<kj::PromiseFulfiller<kj::HttpClient::Response>> fulfiller;
  BufferedResponsePipe::InputEnd* pendingInput = nullptr;
  kj::Maybe<PendingEmpty> pendingEmpty;
  bool sendCalled = false;
  bool taskCreated = false;
  kj::Promise<void> task = nullptr;
};

jsg::Promise<jsg::Ref<Response>> handleHttpFetchResponse(jsg::Lock& js,
    ServiceStub fetcher,
    jsg::Ref<Request> jsRequest,
    kj::Vector<kj::Url> urlList,
    kj::Maybe<TraceContext>& traceContext,
    kj::HttpClient::Response response,
    kj::Maybe<kj::TimePoint> callStart) {
  KJ_IF_SOME(ctx, traceContext) {
    ctx.setTag("http.response.status_code"_kjc, static_cast<int64_t>(response.statusCode));
    KJ_IF_SOME(length, response.body->tryGetLength()) {
      ctx.setTag("http.response.body.size"_kjc, static_cast<int64_t>(length));
    }
    auto headerIds = IoContext::current().getHeaderIds();
    KJ_IF_SOME(cfRay, response.headers->get(headerIds.cfRay)) {
      ctx.setTag("cloudflare.ray_id"_kjc, cfRay);
    }
  }
  return handleHttpResponse(
      js, kj::mv(fetcher), kj::mv(jsRequest), kj::mv(urlList), kj::mv(response), callStart);
}

kj::Maybe<jsg::JsValue> getAbortReason(jsg::Lock& js, Request& request) {
  KJ_IF_SOME(signal, request.getSignal(js)) {
    if (signal->getAborted(js)) {
      return signal->getReason(js);
    }
  }
  return kj::none;
}

jsg::Promise<jsg::Ref<Response>> retryActorFetch(jsg::Lock& js,
    ServiceStub fetcher,
    jsg::Ref<Request> jsRequest,
    kj::Vector<kj::Url> urlList,
    kj::Rc<ActorCallRetryState> retryState,
    kj::Exception exception) {
  KJ_IF_SOME(reason, getAbortReason(js, *jsRequest)) {
    retryState->recordCanceled();
    return js.rejectedPromise<jsg::Ref<Response>>(kj::mv(reason));
  }
  auto delayOrException = retryState->handleAttemptFailure(kj::mv(exception));
  KJ_IF_SOME(exception, delayOrException.tryGet<kj::Exception>()) {
    // Let awaitIo() reject its existing promise rather than creating an intermediate rejected
    // promise, which could report an unhandled rejection before awaitIo() adopts it.
    js.throwException(kj::mv(exception));
  }
  auto delay = KJ_ASSERT_NONNULL(delayOrException.tryGet<kj::Duration>());
  fetcher.getServiceTarget().onActorCallRetry();
  auto& ioContext = IoContext::current();
  jsRequest->rewindBody(js);

  auto signal = jsRequest->getSignal(js);
  auto delayPromise = AbortSignal::maybeCancelWrap(js, signal, ioContext.afterLimitTimeout(delay))
                          .catch_([retryState = retryState.addRef()](
                                      kj::Exception&& exception) mutable -> kj::Promise<void> {
    retryState->recordCanceled();
    return kj::mv(exception);
  });
  return ioContext.awaitIo(js, kj::mv(delayPromise),
      [fetcher = kj::mv(fetcher), jsRequest = kj::mv(jsRequest), urlList = kj::mv(urlList),
          retryState = kj::Maybe(kj::mv(retryState))](jsg::Lock& js) mutable {
    return fetchImplNoOutputLockAttempt(
        js, kj::mv(fetcher), kj::mv(jsRequest), kj::mv(urlList), kj::mv(retryState));
  });
}

struct WebSocketFetchState {
  ServiceStub fetcher;
  jsg::Ref<Request> request;
  kj::Vector<kj::Url> urlList;
  kj::Own<kj::HttpClient> client;
  kj::Maybe<jsg::Ref<AbortSignal>> signal;
  kj::Maybe<kj::Rc<ActorCallRetryState>> retryState;
  kj::Maybe<kj::TimePoint> callStart;
};

jsg::Promise<jsg::Ref<Response>> awaitWebSocketFetchResponse(jsg::Lock& js,
    WebSocketFetchState state,
    kj::Promise<kj::HttpClient::WebSocketResponse> responsePromise) {
  auto& ioContext = IoContext::current();
  KJ_IF_SOME(retryState, state.retryState) {
    if (retryState->isRetryEnabled()) {
      auto resultPromise = captureActorFetchAttempt(js, state.signal,
          retryState->enforceRetryTimeout(kj::mv(responsePromise)), retryState.addRef());
      return ioContext.awaitIo(js, kj::mv(resultPromise),
          [state = kj::mv(state)](jsg::Lock& js,
              ActorFetchAttemptResult<kj::HttpClient::WebSocketResponse>&& result) mutable
          -> jsg::Promise<jsg::Ref<Response>> {
        KJ_SWITCH_ONEOF(result) {
          KJ_CASE_ONEOF(response, kj::HttpClient::WebSocketResponse) {
            KJ_ASSERT_NONNULL(state.retryState)->recordRecovered();
            return handleWebSocketFetchResponse(js, kj::mv(state.fetcher), kj::mv(state.request),
                kj::mv(state.urlList), kj::mv(state.client), kj::mv(state.signal),
                kj::mv(response), state.callStart);
          }
          KJ_CASE_ONEOF(failure, ActorFetchFailure) {
            return retryActorFetch(js, kj::mv(state.fetcher), kj::mv(state.request),
                kj::mv(state.urlList), kj::mv(KJ_ASSERT_NONNULL(state.retryState)),
                kj::mv(failure.exception));
          }
        }
        KJ_UNREACHABLE;
      });
    }
  }
  responsePromise = AbortSignal::maybeCancelWrap(js, state.signal, kj::mv(responsePromise));
  return ioContext.awaitIo(js, kj::mv(responsePromise),
      [state = kj::mv(state)](jsg::Lock& js, kj::HttpClient::WebSocketResponse&& response) mutable {
    return handleWebSocketFetchResponse(js, kj::mv(state.fetcher), kj::mv(state.request),
        kj::mv(state.urlList), kj::mv(state.client), kj::mv(state.signal), kj::mv(response),
        state.callStart);
  });
}

// `callStart` is set when a redirect continues an earlier call. A new call starts now, after any
// output-gate wait.
jsg::Promise<jsg::Ref<Response>> fetchImplNoOutputLock(jsg::Lock& js,
    ServiceStub fetcher,
    jsg::Ref<Request> jsRequest,
    kj::Vector<kj::Url> urlList,
    kj::Maybe<kj::TimePoint> callStart = kj::none) {
  auto retryState = makeActorCallRetryState(fetcher.getServiceTarget(), *jsRequest,
      callStart.orDefault(
          [] { return IoContext::current().getIoChannelFactory().getTimer().nowForLimitTimeout(); }));
  return fetchImplNoOutputLockAttempt(
      js, kj::mv(fetcher), kj::mv(jsRequest), kj::mv(urlList), kj::mv(retryState));
}

jsg::Promise<jsg::Ref<Response>> fetchImplNoOutputLockAttempt(jsg::Lock& js,
    ServiceStub fetcher,
    jsg::Ref<Request> jsRequest,
    kj::Vector<kj::Url> urlList,
    kj::Maybe<kj::Rc<ActorCallRetryState>> retryState) {
  KJ_ASSERT(!urlList.empty());

  auto& ioContext = IoContext::current();

  auto signal = jsRequest->getSignal(js);
  KJ_IF_SOME(reason, getAbortReason(js, *jsRequest)) {
    KJ_IF_SOME(state, retryState) {
      state->recordCanceled();
    }
    return js.rejectedPromise<jsg::Ref<Response>>(kj::mv(reason));
  }
  kj::Maybe<ActorCallRetryState::Attempt> actorCallAttempt;
  KJ_IF_SOME(state, retryState) {
    auto attemptOrException = state->startAttempt();
    KJ_IF_SOME(exception, attemptOrException.tryGet<kj::Exception>()) {
      js.throwException(kj::mv(exception));
    }
    actorCallAttempt =
        kj::mv(KJ_ASSERT_NONNULL(attemptOrException.tryGet<ActorCallRetryState::Attempt>()));
  }
  auto callStart = retryState.map([](auto& state) { return state->getCallStart(); });

  // Stash the payload and target retryability before we lose access to the JS-level request. This
  // is consumed only when the target is an actor; for other fetches the value is overwritten by the
  // next call. The set->getClientWithTracing->wrap*SubrequestClient sequence is synchronous.
  auto targetRetryable = fetcher.getServiceTarget().getActorTargetRetryability()
                             .orDefault(ActorCallTargetRetryable::NO);
  ioContext.getMetrics().setNextSubrequestRetryEligibility(
      SubrequestBodyRewindable(jsRequest->canRewindBody()), targetRetryable);

  // Get client and trace context (if needed) in one clean call.
  auto cfBlobJson = jsRequest->serializeCfBlobJson(js);
  FetchSetupTrace setupTrace;
  kj::Maybe<Fetcher::ClientWithTracing> maybeClientWithTracing;
  KJ_IF_SOME(attempt, actorCallAttempt) {
    maybeClientWithTracing = fetcher.getServiceTarget().getClientForActorCallAttempt(
        ioContext, kj::mv(cfBlobJson), "fetch"_kjc, kj::mv(attempt),
        [&setupTrace](TraceContext& traceContext) -> kj::Maybe<SpanParent> {
      setupTrace.start(traceContext);
      return traceContext.getUserSpanParent();
    });
  } else {
    maybeClientWithTracing =
        fetcher.getServiceTarget().getClientWithTracing(ioContext, kj::mv(cfBlobJson), "fetch"_kjc,
            [&setupTrace](TraceContext& traceContext) -> kj::Maybe<SpanParent> {
      setupTrace.start(traceContext);
      return kj::none;
    }, OmitUserSpan(isInternalBindingFetch(urlList.back())));
  }
  auto clientWithTracing = kj::mv(KJ_ASSERT_NONNULL(maybeClientWithTracing));
  auto traceContext = kj::mv(clientWithTracing.traceContext);
  // Finish setup before the local fetch span unwinds on a synchronous failure.
  KJ_DEFER(setupTrace.end());
  setupTrace.startPhase("fetch_prepare_request"_kjc);

  auto [headers, url] = prepareFetchRequest(*jsRequest, urlList.asPtr(), traceContext);

  if (headers.isWebSocket()) {
    kj::Own<kj::HttpClient> client = asHttpClient(kj::mv(clientWithTracing.client));
    if (!FeatureFlags::get(js).getWebSocketCompression()) {
      // If we haven't enabled the websocket compression compatibility flag, strip the header from the
      // subrequest.
      headers.unset(kj::HttpHeaderId::SEC_WEBSOCKET_EXTENSIONS);
    }
    setupTrace.startPhase("fetch_dispatch"_kjc);
    auto webSocketResponse = client->openWebSocket(url, headers);
    setupTrace.startPhase("fetch_promise_setup"_kjc);
    webSocketResponse = webSocketResponse.attach(kj::mv(traceContext));
    return awaitWebSocketFetchResponse(js,
        {.fetcher = kj::mv(fetcher), .request = kj::mv(jsRequest), .urlList = kj::mv(urlList),
          .client = kj::mv(client), .signal = kj::mv(signal), .retryState = kj::mv(retryState),
          .callStart = callStart},
        kj::mv(webSocketResponse));
  } else {
    auto paf = kj::newPromiseAndFulfiller<kj::HttpClient::Response>();
    kj::Maybe<kj::Own<kj::AsyncOutputStream>> requestBodyOut;
    kj::Maybe<kj::Own<kj::AsyncInputStream>> requestBodyIn;
    kj::Maybe<JsReadableStream> pendingJsBody;

    KJ_IF_SOME(jsBody, jsRequest->getBody(js)) {
      // Note that for requests, we do not automatically handle Content-Encoding, because the fetch()
      // standard does not say that we should. Hence, we always use StreamEncoding::IDENTITY.
      // https://github.com/whatwg/fetch/issues/589
      auto maybeLength = jsBody.tryGetLength(js, StreamEncoding::IDENTITY);
      KJ_IF_SOME(ctx, traceContext) {
        KJ_IF_SOME(length, maybeLength) {
          ctx.setTag("http.request.body.size"_kjc, static_cast<int64_t>(length));
        }
      }

      if (maybeLength.orDefault(1) == 0 &&
          headers.get(kj::HttpHeaderId::CONTENT_LENGTH) == kj::none &&
          headers.get(kj::HttpHeaderId::TRANSFER_ENCODING) == kj::none) {
        // Request has a non-null but explicitly empty body, and has neither a Content-Length nor
        // a Transfer-Encoding header. If we don't set one of those two, and the receiving end is
        // another worker (especially within a pipeline or reached via RPC, not real HTTP), then
        // the code in global-scope.c++ on the receiving end will decide the body should be null.
        // We'd like to avoid this weird discontinuity, so let's set Content-Length explicitly to
        // 0.
        headers.setPtr(kj::HttpHeaderId::CONTENT_LENGTH, "0"_kj);
      }

      KJ_IF_SOME(buffer, jsBody.tryConsumeBuffer(js)) {
        requestBodyIn = kj::heap<BufferedRequestAsyncInputStream>(kj::mv(buffer));
      } else {
        auto pipe = kj::newOneWayPipe(maybeLength);
        requestBodyIn = kj::mv(pipe.in);
        requestBodyOut = kj::mv(pipe.out);
        pendingJsBody = kj::mv(jsBody);
      }
    }

    setupTrace.startPhase("fetch_dispatch"_kjc);
    auto op = kj::refcounted<DirectHttpFetchOperation>(kj::mv(clientWithTracing.client),
        jsRequest->getMethodEnum(), kj::mv(url), kj::mv(headers), kj::mv(requestBodyIn),
        kj::mv(paf.fulfiller));
    op->start();
    setupTrace.startPhase("fetch_promise_setup"_kjc);

    KJ_IF_SOME(bodyOut, requestBodyOut) {
      auto& jsBody = KJ_ASSERT_NONNULL(pendingJsBody);
      auto stream = newSystemStream(kj::mv(bodyOut), StreamEncoding::IDENTITY);

      // We want to support bidirectional streaming, so we actually don't want to wait for the
      // request to finish before we deliver the response to the app.

      // jsBody is not used directly within the function but is passed in so that
      // the coroutine frame keeps it alive.
      static constexpr auto handleCancelablePump = [](kj::Promise<void> promise,
                                                       auto jsBody) -> kj::Promise<void> {
        try {
          co_await promise;
        } catch (...) {
          auto exception = kj::getCaughtExceptionAsKj();
          if (exception.getType() != kj::Exception::Type::DISCONNECTED) {
            kj::throwException(kj::mv(exception));
          }
          // Ignore DISCONNECTED exceptions thrown by the writePromise, so that we always
          // return the server's response, which should identify if any issue occurred with
          // the body stream anyway.
        }
      };

      // TODO(someday): Allow deferred proxying for bidirectional streaming.
      ioContext.addWaitUntil(handleCancelablePump(
          AbortSignal::maybeCancelWrap(js, signal,
              ioContext.waitForDeferredProxy(jsBody.pumpTo(js, kj::mv(stream), EndStream::YES))),
          jsBody.addRef(js)));
    }
    auto responsePromise =
        kj::mv(paf.promise)
            .attach(kj::mv(op))
            .catch_([typeError = FeatureFlags::get(js).getFetchInvalidResponseTypeError()](
                        kj::Exception&& exception) -> kj::Promise<kj::HttpClient::Response> {
      if (exception.getDescription().startsWith("invalid Content-Length header value")) {
        return JSG_KJ_EXCEPTION(FAILED, Error, exception.getDescription());
      } else if (exception.getDescription().contains("NOSENTRY script not found")) {
        return JSG_KJ_EXCEPTION(FAILED, Error, "Worker not found.");
      }
      // Fetch treats a response that doesn't parse, or a connection that couldn't be made, as a
      // network error, which rejects with a TypeError.
      auto networkError = [typeError](kj::StringPtr what, kj::ArrayPtr<const char> reason) {
        if (typeError) {
          return JSG_KJ_EXCEPTION(FAILED, TypeError, what, reason);
        }
        return JSG_KJ_EXCEPTION(FAILED, Error, what, reason);
      };
      KJ_IF_SOME(reason, invalidResponseReason(exception)) {
        return networkError("Server returned invalid HTTP response: "_kj, reason);
      }
      KJ_IF_SOME(reason, connectFailureReason(exception)) {
        return networkError("Network connection failed: "_kj, reason);
      }
      return kj::mv(exception);
    });
    KJ_IF_SOME(state, retryState) {
      if (state->isRetryEnabled()) {
        auto resultPromise = captureActorFetchAttempt(
            js, signal, state->enforceRetryTimeout(kj::mv(responsePromise)), state.addRef());
        return ioContext.awaitIo(js, kj::mv(resultPromise),
              [fetcher = kj::mv(fetcher), jsRequest = kj::mv(jsRequest),
                  urlList = kj::mv(urlList),
                  traceContext = kj::mv(traceContext), retryState = kj::mv(retryState), callStart](
                  jsg::Lock& js, ActorFetchAttemptResult<kj::HttpClient::Response>&& result) mutable
              -> jsg::Promise<jsg::Ref<Response>> {
            KJ_SWITCH_ONEOF(result) {
              KJ_CASE_ONEOF(response, kj::HttpClient::Response) {
              KJ_ASSERT_NONNULL(retryState)->recordRecovered();
              return handleHttpFetchResponse(js, kj::mv(fetcher), kj::mv(jsRequest),
                  kj::mv(urlList), traceContext, kj::mv(response), callStart);
            }
            KJ_CASE_ONEOF(failure, ActorFetchFailure) {
              return retryActorFetch(js, kj::mv(fetcher), kj::mv(jsRequest), kj::mv(urlList),
                  kj::mv(KJ_ASSERT_NONNULL(retryState)), kj::mv(failure.exception));
            }
            }
            KJ_UNREACHABLE;
          });
      }
    }
    responsePromise = AbortSignal::maybeCancelWrap(js, signal, kj::mv(responsePromise));
    return ioContext.awaitIo(js, kj::mv(responsePromise),
        [fetcher = kj::mv(fetcher), jsRequest = kj::mv(jsRequest), urlList = kj::mv(urlList),
            traceContext = kj::mv(traceContext), callStart](
            jsg::Lock& js, kj::HttpClient::Response&& response) mutable {
      return handleHttpFetchResponse(js, kj::mv(fetcher), kj::mv(jsRequest), kj::mv(urlList),
          traceContext, kj::mv(response), callStart);
    });
  }
}

jsg::Promise<jsg::Ref<Response>> fetchImpl(jsg::Lock& js,
    ServiceStub fetcher,
    jsg::Ref<Request> jsRequest,
    kj::Vector<kj::Url> urlList) {
  auto& context = IoContext::current();
  // Optimization: For non-actors, which never have output locks, avoid the overhead of
  // awaitIo() and such by not going back to the event loop at all.
  KJ_IF_SOME(promise, context.waitForOutputLocksIfNecessary()) {
    return context.awaitIo(js, kj::mv(promise),
        [fetcher = kj::mv(fetcher), jsRequest = kj::mv(jsRequest), urlList = kj::mv(urlList)](
            jsg::Lock& js) mutable {
      return fetchImplNoOutputLock(js, kj::mv(fetcher), kj::mv(jsRequest), kj::mv(urlList));
    });
  } else {
    return fetchImplNoOutputLock(js, kj::mv(fetcher), kj::mv(jsRequest), kj::mv(urlList));
  }
}

jsg::Promise<jsg::Ref<Response>> handleHttpResponse(jsg::Lock& js,
    ServiceStub fetcher,
    jsg::Ref<Request> jsRequest,
    kj::Vector<kj::Url> urlList,
    kj::HttpClient::Response&& response,
    kj::Maybe<kj::TimePoint> callStart) {
  auto signal = jsRequest->getSignal(js);

  KJ_IF_SOME(s, signal) {
    // If the AbortSignal has already been triggered, then we need to stop here.
    if (s->getAborted(js)) {
      return js.rejectedPromise<jsg::Ref<Response>>(s->getReason(js));
    }
    auto cancellation = s->newCanceler(js);
    response.body = kj::refcounted<AbortableInputStream>(
        kj::mv(response.body), kj::mv(cancellation.canceler), kj::mv(cancellation.registration));
  }

  if (isRedirectStatusCode(response.statusCode)) {
    switch (jsRequest->getRedirectEnum()) {
      case Request::Redirect::ERROR:
        return js.rejectedPromise<jsg::Ref<Response>>(
            js.typeError("Received a redirect response with redirect mode set to \"error\"."));
      case Request::Redirect::FOLLOW:
        KJ_IF_SOME(location, response.headers->get(kj::HttpHeaderId::LOCATION)) {
          // Pump the response body to a singleton null stream before following the redirect.
          auto& ioContext = IoContext::current();
          return ioContext.awaitIo(js,
              response.body->pumpTo(getGlobalNullOutputStream()).ignoreResult().attach(kj::mv(response.body)),
              [fetcher = kj::mv(fetcher), jsRequest = kj::mv(jsRequest), urlList = kj::mv(urlList),
               status = response.statusCode, location = kj::str(location), callStart](jsg::Lock& js) mutable {
            return handleHttpRedirectResponse(js, kj::mv(fetcher), kj::mv(jsRequest), kj::mv(urlList),
                status, kj::mv(location), callStart);
          });
        }
        break;
      case Request::Redirect::MANUAL:
        break;
    }
  }

  auto result = makeHttpResponse(js, jsRequest->getMethodEnum(), kj::mv(urlList),
      response.statusCode, response.statusText, *response.headers, kj::mv(response.body), kj::none,
      jsRequest->getResponseBodyEncoding(), kj::mv(signal));

  return js.resolvedPromise(kj::mv(result));
}

jsg::Promise<jsg::Ref<Response>> handleHttpRedirectResponse(jsg::Lock& js,
    ServiceStub fetcher,
    jsg::Ref<Request> jsRequest,
    kj::Vector<kj::Url> urlList,
    uint status,
    kj::StringPtr location,
    kj::Maybe<kj::TimePoint> callStart) {
  // Reconstruct the request body stream for retransmission in the face of a redirect. Before
  // reconstructing the stream, however, this function:
  //
  //   - Throws if `status` is non-303 and this request doesn't have a "rewindable" body.
  //   - Translates POST requests that hit 301, 302, or 303 into GET requests with null bodies.
  //   - Translates HEAD requests that hit 303 into HEAD requests with null bodies.
  //   - Translates all other requests that hit 303 into GET requests with null bodies.

  auto redirectedLocation = ([&]() -> kj::Maybe<kj::Url> {
    // TODO(later): This is a bit unfortunate. Per the fetch spec, we're supposed to be
    // using standard WHATWG URL parsing to resolve the redirect URL. However, changing it
    // now requires a compat flag. In order to minimize changes to the rest of the impl
    // we end up double parsing the URL here, once with the standard parser to produce the
    // correct result, and again with kj::Url in order to produce something that works with
    // the existing code. Fortunately the standard parser is fast but it would be nice to
    // be able to avoid the double parse at some point.
    if (FeatureFlags::get(js).getFetchStandardUrl()) {
      auto base = urlList.back().toString();
      KJ_IF_SOME(parsed, jsg::Url::tryParse(location, base.asPtr())) {
        auto str = kj::str(parsed.getHref());
        return kj::Url::tryParse(str.asPtr(), kj::Url::Context::REMOTE_HREF,
            kj::Url::Options{
              .percentDecode = false,
              .allowEmpty = true,
            });
      } else {
        return kj::none;
      }
    } else {
      return urlList.back().tryParseRelative(location);
    }
  })();

  if (redirectedLocation == kj::none) {
    auto exception =
        JSG_KJ_EXCEPTION(FAILED, TypeError, "Invalid Location header; unable to follow redirect.");
    return js.rejectedPromise<jsg::Ref<Response>>(kj::mv(exception));
  }

  // Note: RFC7231 says we should propagate fragments from the current request URL to the
  //   redirected URL. The Fetch spec seems to take the position that that's the navigator's
  //   job -- i.e., that you should be using redirect manual mode and deciding what to do with
  //   fragments in Location headers yourself. We follow the spec, and don't do any explicit
  //   fragment propagation.

  if (urlList.size() - 1 >= MAX_REDIRECT_COUNT) {
    auto exception = JSG_KJ_EXCEPTION(FAILED, TypeError, "Too many redirects.", urlList);
    return js.rejectedPromise<jsg::Ref<Response>>(kj::mv(exception));
  }

  if (FeatureFlags::get(js).getStripAuthorizationOnCrossOriginRedirect()) {
    auto base = urlList.back().toString();

    auto currentUrl = KJ_UNWRAP_OR(jsg::Url::tryParse(base.asPtr()), {
      auto exception =
        JSG_KJ_EXCEPTION(FAILED, TypeError, "Invalid current URL; unable to follow redirect.");
      return js.rejectedPromise<jsg::Ref<Response>>(kj::mv(exception));
    });

    auto locationUrl = KJ_UNWRAP_OR(jsg::Url::tryParse(location, base.asPtr()), {
      auto exception =
        JSG_KJ_EXCEPTION(FAILED, TypeError, "Invalid Location header; unable to follow redirect.");
      return js.rejectedPromise<jsg::Ref<Response>>(kj::mv(exception));
    });

    if (currentUrl.getOrigin() != locationUrl.getOrigin()) {
      // If request’s current URL’s origin is not same origin with locationURL’s origin, then
      // for each headerName of CORS non-wildcard request-header name, delete headerName from
      // request’s header list.
      // -- Fetch spec s. 4.4.13
      // <https://fetch.spec.whatwg.org/#http-redirect-fetch>
      //  (NB: "CORS non-wildcard request-header name" consists solely of "Authorization")

      jsRequest->getHeaders(js)->deleteCommon(capnp::CommonHeaderName::AUTHORIZATION);
    }
  }

  urlList.add(kj::mv(KJ_ASSERT_NONNULL(redirectedLocation)));

  // "If actualResponse’s status is not 303, request’s body is non-null, and
  //   request’s body’s source [buffer] is null, then return a network error."
  //   https://fetch.spec.whatwg.org/#http-redirect-fetch step 9.
  //
  // TODO(conform): this check pedantically enforces the spec, even if a POST hits a 301 or
  //   302. In that case, we're going to null out the body, anyway, so it feels strange to
  //   report an error. If we widen fetch()'s contract to allow POSTs with non-buffer-backed
  //   bodies to survive 301/302 redirects, our logic would get simpler here.
  //
  //   Follow up with the spec authors about this.
  if (status != 303 && !jsRequest->canRewindBody()) {
    auto exception = JSG_KJ_EXCEPTION(FAILED, TypeError,
        "A request with a one-time-use body (it was initialized from a stream, not a buffer) "
        "encountered a redirect requiring the body to be retransmitted. To avoid this error "
        "in the future, construct this request from a buffer-like body initializer.");
    return js.rejectedPromise<jsg::Ref<Response>>(kj::mv(exception));
  }

  auto method = jsRequest->getMethodEnum();

  // "If either actualResponse’s status is 301 or 302 and request’s method is
  //   `POST`, or actualResponse’s status is 303 and request's method is not `HEAD`, set request’s
  //   method to `GET` and request’s body to null."
  //   https://fetch.spec.whatwg.org/#http-redirect-fetch step 11.
  if (((status == 301 || status == 302) && method == kj::HttpMethod::POST) ||
      (status == 303 && method != kj::HttpMethod::HEAD)) {
    // TODO(conform): When translating a request with a body to a GET request, should we
    //   explicitly remove Content-* headers? See https://github.com/whatwg/fetch/issues/609
    jsRequest->setMethodEnum(kj::HttpMethod::GET);
    jsRequest->nullifyBody();
  } else {
    // Reconstruct the stream from our buffer. The spec does not specify that we should cancel the
    // current body transmission in HTTP/1.1, so I'm not neutering the stream. (For HTTP/2 it asks
    // us to send a RST_STREAM frame if possible.)
    //
    // We know `buffer` is non-null here because we checked `buffer`'s nullness when non-303, and
    // nulled out `impl` when 303. Combined, they guarantee that we have a backing buffer.
    jsRequest->rewindBody(js);
  }

  // No need to wait for output locks again when following a redirect, because we didn't interact
  // with the app state in any way.
  //
  // The redirected request is a new actor call with fresh retry state, but it keeps the original
  // callStart so one retry timeout covers the whole chain.
  return fetchImplNoOutputLock(js, kj::mv(fetcher), kj::mv(jsRequest), kj::mv(urlList), callStart);
}

}  // namespace

jsg::Ref<Response> makeHttpResponse(jsg::Lock& js,
    kj::HttpMethod method,
    kj::Vector<kj::Url> urlListParam,
    uint statusCode,
    kj::StringPtr statusText,
    const kj::HttpHeaders& headers,
    kj::Own<kj::AsyncInputStream> body,
    kj::Maybe<jsg::Ref<WebSocket>> webSocket,
    Response::BodyEncoding bodyEncoding,
    kj::Maybe<jsg::Ref<AbortSignal>> signal) {
  auto responseHeaders = js.alloc<Headers>(js, headers, Headers::Guard::RESPONSE);
  auto& context = IoContext::current();

  // The Fetch spec defines responses to HEAD or CONNECT requests, or responses with null body
  // statuses, as having null bodies.
  // See https://fetch.spec.whatwg.org/#main-fetch step 21.
  //
  // Note that we don't handle the CONNECT case here because kj-http handles CONNECT specially,
  // and the Fetch spec doesn't allow users to create Requests with CONNECT methods.
  kj::Maybe<Body::ExtractedBody> responseBody = kj::none;
  if (method != kj::HttpMethod::HEAD && !isNullBodyStatusCode(statusCode)) {
    auto encoding = getContentEncoding(context, headers, bodyEncoding, FeatureFlags::get(js));
    kj::Maybe<kj::Own<ReadableStreamSource>> source;
    if (encoding == StreamEncoding::IDENTITY) {
      if (auto* direct = dynamic_cast<DirectBufferedResponseStream*>(body.get())) {
        KJ_IF_SOME(buffered, direct->tryTakeCompleteBuffer()) {
          auto view = buffered.asPtr();
          source = newMemorySource(view, kj::heap(kj::mv(buffered)));
        }
      }
    }
    if (source == kj::none) {
      source = newSystemStream(kj::mv(body), encoding);
    }
    responseBody = Body::ExtractedBody(
        js, JsReadableStream::create(js, context, kj::mv(KJ_ASSERT_NONNULL(source))));
  }

  // The Fetch spec defines "response URLs" as having no fragments. Since the last URL in the list
  // is the one reported by Response::getUrl(), we nullify its fragment before serialization.
  kj::Array<kj::String> urlList;
  if (!urlListParam.empty()) {
    urlListParam.back().fragment = kj::none;
    urlList = KJ_MAP(url, urlListParam) { return url.toString(); };
  }

  // TODO(someday): Fill response CF blob from somewhere?
  // A network response's status message is the reason phrase the server sent.
  return js.alloc<Response>(js, statusCode, kj::str(statusText), kj::mv(responseHeaders),
      nullptr, kj::mv(responseBody), kj::mv(urlList), kj::mv(webSocket), bodyEncoding);
}

namespace {

jsg::Promise<jsg::Ref<Response>> fetchImplNoOutputLock(jsg::Lock& js,
    kj::Maybe<ServiceStub> fetcher,
    Request::Info requestOrUrl,
    jsg::Optional<Request::Initializer> requestInit) {
  // This use of evalNow() is obsoleted by the capture_async_api_throws compatibility flag, but
  // we need to keep it here for people who don't have that flag set.
  return js.evalNow([&] {
    // The spec requires us to call Request's constructor here, so we do. This is unfortunate, but
    // important for a few reasons:
    //
    // 1. If Request's constructor would throw, we must throw here, too.
    // 2. If `requestOrUrl` is a Request object, we must disturb its body immediately and leave it
    //    disturbed. The typical fetch() call will do this naturally, except those which encounter
    //    303 redirects: they become GET requests with null bodies, which could then be reused.
    // 3. Following from the previous point, we must not allow the original request's method to
    //    mutate.
    //
    // We could emulate these behaviors with various hacks, but just reconstructing the request up
    // front is robust, and won't add significant overhead compared to the rest of fetch().
    auto jsRequest = Request::constructor(js, kj::mv(requestOrUrl), kj::mv(requestInit));

    // Clear the request's signal if the 'ignoreForSubrequests' flag is set. This happens when
    // a request from an incoming fetch is passed-through to another fetch. We want to avoid
    // aborting the subrequest in that case.
    jsRequest->clearSignalIfIgnoredForSubrequest(js);

    // This URL list keeps track of redirections and becomes a source for Response's URL list. The
    // first URL in the list is the Request's URL (visible to JS via Request::getUrl()). The last URL
    // in the list is the Request's "current" URL (eventually visible to JS via Response::getUrl()).
    auto urlList = kj::Vector<kj::Url>(1 + MAX_REDIRECT_COUNT);

    auto actualFetcher = [&]() -> ServiceStub {
      KJ_IF_SOME(f, fetcher) {
        return kj::mv(f);
      } else KJ_IF_SOME(f, jsRequest->getFetcher()) {
        return kj::mv(f);
      } else {
        return newServiceStub(js,
            ServiceTarget(IoContext::NULL_CLIENT_CHANNEL, Fetcher::RequiresHostAndProtocol::YES));
      }
    }();

    KJ_IF_SOME(dataUrl, DataUrl::tryParse(jsRequest->getUrl())) {
      // If the URL is a data URL, we need to handle it specially.
      kj::Maybe<JsReadableStream> maybeResponseBody;
      auto type = dataUrl.getMimeType().toString();

      // The Fetch spec defines responses to HEAD or CONNECT requests, or responses with null body
      // statuses, as having null bodies.
      // See https://fetch.spec.whatwg.org/#main-fetch step 21.
      //
      // Note that we don't handle the CONNECT case here because kj-http handles CONNECT specially,
      // and the Fetch spec doesn't allow users to create Requests with CONNECT methods.
      if (jsRequest->getMethodEnum() == kj::HttpMethod::GET) {
        auto view = dataUrl.getData();
        auto rs = newMemorySource(view, kj::heap(kj::mv(dataUrl)));
        maybeResponseBody.emplace(
            JsReadableStream::create(js, IoContext::current(), kj::mv(rs)));
      }

      auto headers = js.alloc<Headers>();
      headers->setCommon(capnp::CommonHeaderName::CONTENT_TYPE, kj::mv(type));
      return js.resolvedPromise(Response::constructor(js, kj::mv(maybeResponseBody),
          Response::InitializerDict{
            .status = 200,
            .statusText = kj::str("OK"),
            .headers = kj::mv(headers),
          }));
    }

    urlList.add(actualFetcher.getServiceTarget().parseUrl(js, jsRequest->getUrl()));
    return fetchImplNoOutputLock(js, kj::mv(actualFetcher), kj::mv(jsRequest), kj::mv(urlList));
  });
}

}  // namespace

jsg::Promise<jsg::Ref<Response>> fetchImpl(jsg::Lock& js,
    kj::Maybe<ServiceStub> fetcher,
    Request::Info requestOrUrl,
    jsg::Optional<Request::Initializer> requestInit) {
  auto& context = IoContext::current();
  // Optimization: For non-actors, which never have output locks, avoid the overhead of
  // awaitIo() and such by not going back to the event loop at all.
  KJ_IF_SOME(promise, context.waitForOutputLocksIfNecessary()) {
    return context.awaitIo(js, kj::mv(promise),
        [fetcher = kj::mv(fetcher), requestOrUrl = kj::mv(requestOrUrl),
            requestInit = kj::mv(requestInit)](jsg::Lock& js) mutable {
      return fetchImplNoOutputLock(js, kj::mv(fetcher), kj::mv(requestOrUrl), kj::mv(requestInit));
    });
  } else {
    return fetchImplNoOutputLock(js, kj::mv(fetcher), kj::mv(requestOrUrl), kj::mv(requestInit));
  }
}

jsg::Ref<Socket> Fetcher::connect(
    jsg::Lock& js, AnySocketAddress address, jsg::Optional<SocketOptions> options) {
  return connectImpl(js, ServiceStub(JSG_THIS), kj::mv(address), kj::mv(options));
}

kj::Maybe<kj::Own<Fetcher>> Fetcher::copyForSnapshot() const {
  KJ_IF_SOME(copy, target.copyForSnapshot()) {
    return kj::refcounted<Fetcher>(kj::mv(copy));
  }
  return kj::none;
}

kj::Maybe<kj::Own<jsg::Wrappable>> Fetcher::snapshotClone() const {
  KJ_IF_SOME(copy, copyForSnapshot()) {
    return ownAsWrappable(kj::mv(copy));
  }
  return kj::none;
}

kj::Maybe<jsg::Ref<Fetcher>> Fetcher::cloneForSnapshot() const {
  // The copy is a plain Fetcher, which is not a subclass's kind.
  if (typeid(*this) != typeid(Fetcher)) return kj::none;
  KJ_IF_SOME(copy, copyForSnapshot()) {
    return jsg::Ref<Fetcher>(kj::mv(copy));
  }
  return kj::none;
}

void Fetcher::registerOverride(jsg::Lock& js, uint16_t overridePort) {
  if (target.hasConnectOverride()) {
    return;
  }
  target.registerOverride(js, overridePort, [self = JSG_THIS](jsg::Lock& js) mutable {
    return self->connect(js,
        kj::str(KJ_ASSERT_NONNULL(self->target.getHostInternal()), ":",
            KJ_ASSERT_NONNULL(self->target.getPortInternal())),
        kj::none);
  });
}

kj::String Fetcher::mapVirtualHost(jsg::Lock& js, uint16_t port) {
  registerOverride(js, port);
  return kj::str(KJ_ASSERT_NONNULL(target.getHostInternal()), ":",
      KJ_ASSERT_NONNULL(target.getPortInternal()));
}

kj::Maybe<kj::Own<ExtendedFetcher>> ExtendedFetcher::copyForSnapshot() const {
  KJ_IF_SOME(c, getServiceTarget().channelForSnapshot()) {
    return kj::refcounted<ExtendedFetcher>(c.channel, c.requiresHost,
        KJ_ASSERT_NONNULL(getServiceTarget().getPortInternal()), c.inHouse.toBool(),
        c.rpcCompatGateBypassed);
  }
  return kj::none;
}

kj::StringPtr ExtendedFetcher::getHost(jsg::Lock& js) {
  // Ensures the connect override is registered on the global scope using registerOverride(), then
  // returns the random hostname.
  registerOverride(js, KJ_ASSERT_NONNULL(getServiceTarget().getPortInternal()));
  return KJ_ASSERT_NONNULL(getServiceTarget().getHostInternal());
}

jsg::Promise<jsg::Ref<Response>> Fetcher::fetch(jsg::Lock& js,
    kj::OneOf<jsg::Ref<Request>, kj::String> requestOrUrl,
    jsg::Optional<kj::OneOf<RequestInitializerDict, jsg::Ref<Request>>> requestInit) {
  return fetchImpl(js, ServiceStub(JSG_THIS), kj::mv(requestOrUrl), kj::mv(requestInit));
}

kj::Maybe<jsg::Ref<JsRpcProperty>> Fetcher::getRpcMethod(jsg::Lock& js, kj::String name) {
  // This is like JsRpcStub::getRpcMethod(), but we also initiate a whole new JS RPC session
  // each time the method is called (handled by ServiceTarget::getClientForOneCall()).

  auto flags = FeatureFlags::get(js);
  if (!target.isRpcCompatGateBypassed() && !flags.getFetcherRpc() &&
      !flags.getWorkerdExperimental()) {
    // We need to pretend that we haven't implemented a wildcard property, as unfortunately it
    // breaks some workers in the wild. We would, however, like to warn users who are trying to use
    // RPC so they understand why it isn't working.

    if (name == "idFromName") {
      // HACK specifically for itty-durable: We will not write any warning here, since itty-durable
      // automatically checks for this property on all bindings in an effort to discover Durable
      // Object namespaces. The warning would be confusing.
      //
      // Reported here: https://github.com/kwhitley/itty-durable/issues/48
    } else {
      IoContext::current().logWarningOnce(kj::str("WARNING: Tried to access method or property '",
          name,
          "' on a Service Binding or "
          "Durable Object stub. Are you trying to use RPC? If so, please enable the 'rpc' compat "
          "flag or update your compat date to 2024-04-03 or later (see "
          "https://developers.cloudflare.com/workers/configuration/compatibility-dates/ ). If you "
          "are not trying to use RPC, please note that in the future, this property (and all other "
          "property names) will appear to be present as an RPC method."));
    }

    return kj::none;
  }

  return getRpcMethodInternal(js, kj::mv(name));
}

kj::Maybe<jsg::Ref<JsRpcProperty>> Fetcher::getRpcMethodInternal(jsg::Lock& js, kj::String name) {
  return ServiceStub(JSG_THIS).getRpcMethodInternal(js, kj::mv(name));
}

jsg::Ref<JsRpcPromise> Fetcher::callRpcMethodInternal(
    jsg::Lock& js, kj::ArrayPtr<const char> name, kj::ArrayPtr<v8::Local<v8::Value>> args) {
  return ServiceStub(JSG_THIS).callRpcMethodInternal(js, name, args);
}

void Fetcher::serialize(jsg::Lock& js, jsg::Serializer& serializer) {
  auto& ioctx = IoContext::current();
  auto channel = getSubrequestChannel(ioctx);
  channel->requireAllowsTransfer();

  KJ_IF_SOME(handler, serializer.getExternalHandler()) {
    KJ_IF_SOME(frankenvalueHandler, kj::tryDowncast<Frankenvalue::CapTableBuilder>(handler)) {
      // Encoding a Frankenvalue (e.g. for dynamic loopback props or dynamic isolate env).
      serializer.writeRawUint32(frankenvalueHandler.add(channel.toOwn()));
      return;
    } else KJ_IF_SOME(rpcHandler, kj::tryDowncast<RpcSerializerExternalHandler>(handler)) {
      KJ_SWITCH_ONEOF(channel->getTokenMaybeSync(IoChannelFactory::ChannelTokenUsage::RPC)) {
        KJ_CASE_ONEOF(token, kj::Array<byte>) {
          rpcHandler.write([token = kj::mv(token)](rpc::JsValue::External::Builder builder) {
            builder.setSubrequestChannelToken(token);
          });
        }
        KJ_CASE_ONEOF(promise, kj::Promise<kj::Array<byte>>) {
          // Token isn't available synchronously, so we have to send a promise.
          rpcHandler.write(
              [delayed = rpcHandler.pushDelayedChannelToken(promise.attach(kj::mv(channel)))](
                  rpc::JsValue::External::Builder builder) mutable {
            builder.setDelayedSubrequestChannelToken(kj::mv(delayed));
          });
        }
      }
      return;
    } else KJ_IF_SOME(storedHandler, kj::tryDowncast<StoredExternalHandler::Serializer>(handler)) {
      // The allow_irrevocable_stub_storage flag allows us to just embed the token inline. This
      // format is temporary, anyone using this will lose their data later.
      JSG_REQUIRE(FeatureFlags::get(js).getAllowIrrevocableStubStorage(), DOMDataCloneError,
          "ServiceStub cannot be serialized in this context.");
      KJ_SWITCH_ONEOF(channel->getTokenMaybeSync(IoChannelFactory::ChannelTokenUsage::STORAGE)) {
        KJ_CASE_ONEOF(token, kj::Array<byte>) {
          // Token is available synchronously. For backwards compatibility, write it directly into
          // the serialized value.
          // TODO(cleanup): As soon as all of production is updated to understand externals, stop
          //   writing inline tokens.
          serializer.writeLengthDelimited(token);
        }
        KJ_CASE_ONEOF(promise, kj::Promise<kj::Array<byte>>) {
          storedHandler.writeChannel(kj::mv(channel), kj::mv(promise));

          // Write an empty array to signal that we're using an external rather than an inline
          // token.
          serializer.writeLengthDelimited(kj::ArrayPtr<const byte>());
        }
      }
      return;
    }

    // TODO(someday): structuredClone() should have special handling that just reproduces the same
    //   local object. At present we have no way to recognize structuredClone() here though.
  }

  JSG_FAIL_REQUIRE(DOMDataCloneError, "ServiceStub cannot be serialized in this context.");
}

jsg::Ref<Fetcher> Fetcher::deserialize(
    jsg::Lock& js, rpc::SerializationTag tag, jsg::Deserializer& deserializer) {
  return deserializeImpl(js, tag, deserializer, RpcCompatGateBypassed::NO);
}

jsg::Ref<Fetcher> Fetcher::deserializeForWrappedBinding(
    jsg::Lock& js, jsg::Deserializer& deserializer) {
  return deserializeImpl(js, rpc::SerializationTag::SERVICE_STUB, deserializer,
      RpcCompatGateBypassed::YES);
}

jsg::Ref<Fetcher> Fetcher::deserializeImpl(jsg::Lock& js,
    rpc::SerializationTag tag,
    jsg::Deserializer& deserializer,
    RpcCompatGateBypassed rpcCompatGateBypassed) {
  KJ_IF_SOME(handler, deserializer.getExternalHandler()) {
    KJ_IF_SOME(frankenvalueHandler, kj::tryDowncast<Frankenvalue::CapTableReader>(handler)) {
      // Decoding a Frankenvalue (e.g. for dynamic loopback props or dynamic isolate env).
      auto& cap = KJ_REQUIRE_NONNULL(frankenvalueHandler.get(deserializer.readRawUint32()),
          "serialized ServiceStub had invalid cap table index");

      KJ_IF_SOME(channel, kj::tryDowncast<IoChannelFactory::SubrequestChannel>(cap)) {
        // Probably decoding dynamic ctx.props.
        return js.alloc<Fetcher>(IoContext::current().addObject(channel.addRef()),
            RequiresHostAndProtocol::YES, /*isInHouse=*/false, rpcCompatGateBypassed);
      } else KJ_IF_SOME(channel, kj::tryDowncast<IoChannelCapTableEntry>(cap)) {
        // Probably decoding dynamic isolate env.
        return js.alloc<Fetcher>(
            channel.getChannelNumber(IoChannelCapTableEntry::Type::SUBREQUEST),
            RequiresHostAndProtocol::YES, /*isInHouse=*/false, rpcCompatGateBypassed);
      } else {
        KJ_FAIL_REQUIRE("ServiceStub capability in Frankenvalue is not a SubrequestChannel?");
      }
    } else KJ_IF_SOME(rpcHandler, kj::tryDowncast<RpcDeserializerExternalHandler>(handler)) {
      auto external = rpcHandler.read();
      auto& ioctx = IoContext::current();
      kj::Rc<IoChannelFactory::SubrequestChannel> channel;

      if (external.isDelayedSubrequestChannelToken()) {
        auto promise = ioctx.getExternalPusher()->unwrapDelayedChannelToken(
            external.getDelayedSubrequestChannelToken());
        channel = ioctx.getIoChannelFactory().subrequestChannelFromToken(
            IoChannelFactory::ChannelTokenUsage::RPC, kj::mv(promise));
      } else if (external.isSubrequestChannelToken()) {
        channel = ioctx.getIoChannelFactory().subrequestChannelFromToken(
            IoChannelFactory::ChannelTokenUsage::RPC,
            external.getSubrequestChannelToken());
      } else {
        KJ_FAIL_REQUIRE("wrong external type for Fetcher", external.which());
      }

      return js.alloc<Fetcher>(ioctx.addObject(kj::mv(channel)),
          RequiresHostAndProtocol::YES, /*isInHouse=*/false, rpcCompatGateBypassed);
    } else KJ_IF_SOME(storedHandler,
        kj::tryDowncast<StoredExternalHandler::Deserializer>(handler)) {
      // The allow_irrevocable_stub_storage flag allows us to just embed the token inline. This
      // format is temporary, anyone using this will lose their data later.
      JSG_REQUIRE(FeatureFlags::get(js).getAllowIrrevocableStubStorage(), DOMDataCloneError,
          "ServiceStub cannot be deserialized in this context.");
      auto& ioctx = IoContext::current();
      auto token = deserializer.readLengthDelimitedBytes();
      kj::Rc<IoChannelFactory::SubrequestChannel> channel;
      if (token.size() > 0) {
        // Token embedded inline, just use it.
        channel = ioctx.getIoChannelFactory().subrequestChannelFromToken(
            IoChannelFactory::ChannelTokenUsage::STORAGE, token);
      } else {
        // Token stored out-of-line as an external.
        channel = storedHandler.readSubrequestChannel(ioctx.getIoChannelFactory());
      }
      return js.alloc<Fetcher>(ioctx.addObject(kj::mv(channel)),
          RequiresHostAndProtocol::YES, /*isInHouse=*/false, rpcCompatGateBypassed);
    }
  }

  JSG_FAIL_REQUIRE(DOMDataCloneError, "ServiceStub cannot be deserialized in this context.");
}

static jsg::Promise<void> throwOnError(
    jsg::Lock& js, kj::StringPtr method, jsg::Promise<jsg::Ref<Response>> promise) {
  return promise.then(js, [method = kj::str(method)](jsg::Lock&, jsg::Ref<Response> response) {
    uint status = response->getStatus();
    // TODO(someday): Would be nice to attach the response to the JavaScript error, maybe? Or
    //   should people really use fetch() if they want to inspect error responses?
    JSG_REQUIRE(status >= 200 && status < 300, Error,
        kj::str("HTTP ", method, " request failed: ", response->getStatus(), " ",
            response->getReasonPhrase()));
  });
}

static jsg::Promise<Fetcher::GetResult> parseResponse(
    jsg::Lock& js, jsg::Ref<Response> response, jsg::Optional<kj::String> type) {
  auto typeName = kj::Maybe<kj::StringPtr>(type).orDefault("text");
  if (typeName == "stream") {
    KJ_IF_SOME(body, response->getBody(js)) {
      return js.resolvedPromise(Fetcher::GetResult(kj::mv(body)));
    } else {
      // Empty body.
      return js.resolvedPromise(Fetcher::GetResult(JsReadableStream::create(js,
          IoContext::current(), newSystemStream(newNullInputStream(), StreamEncoding::IDENTITY))));
    }
  }

  if (typeName == "text") {
    return response->text(js).then(js, [response = kj::mv(response)](jsg::Lock&, auto x) {
      return Fetcher::GetResult(kj::mv(x));
    });
  } else if (typeName == "arrayBuffer") {
    return response->arrayBuffer(js).then(js, [response = kj::mv(response)](jsg::Lock&, auto x) {
      return Fetcher::GetResult(kj::mv(x));
    });
  } else if (typeName == "json") {
    return response->json(js).then(js, [response = kj::mv(response)](jsg::Lock&, auto x) {
      return Fetcher::GetResult(kj::mv(x));
    });
  } else {
    JSG_FAIL_REQUIRE(TypeError,
        "Unknown response type. Possible types are \"text\", \"arrayBuffer\", "
        "\"json\", and \"stream\".");
  }
}

jsg::Promise<Fetcher::GetResult> Fetcher::get(
    jsg::Lock& js, kj::String url, jsg::Optional<kj::String> type) {
  RequestInitializerDict subInit;
  subInit.method = kj::str("GET");

  return fetchImpl(js, ServiceStub(JSG_THIS), kj::mv(url), kj::mv(subInit))
      .then(js,
          [type = kj::mv(type)](
              jsg::Lock& js, jsg::Ref<Response> response) mutable -> jsg::Promise<GetResult> {
    uint status = response->getStatus();
    if (status == 404 || status == 410) {
      return js.resolvedPromise(GetResult(js.v8Ref(js.v8Null())));
    } else if (!response->getOk()) {
      // Manually construct exception so that we can incorporate method and status into the text
      // that JavaScript sees.
      // TODO(someday): Would be nice to attach the response to the JavaScript error, maybe? Or
      //   should people really use fetch() if they want to inspect error responses?
      JSG_FAIL_REQUIRE(Error,
          kj::str("HTTP GET request failed: ", response->getStatus(), " ",
              response->getReasonPhrase()));
    } else {
      return parseResponse(js, kj::mv(response), kj::mv(type));
    }
  });
}

jsg::Promise<void> Fetcher::put(jsg::Lock& js,
    kj::String url,
    Body::Initializer body,
    jsg::Optional<Fetcher::PutOptions> options) {
  // Note that this borrows liberally from fetchImpl(fetcher, request, init, isolate).
  // This use of evalNow() is obsoleted by the capture_async_api_throws compatibility flag, but
  // we need to keep it here for people who don't have that flag set.
  return throwOnError(js, "PUT", js.evalNow([&] {
    RequestInitializerDict subInit;
    subInit.method = kj::str("PUT");
    subInit.body = kj::mv(body);
    auto jsRequest = Request::constructor(js, kj::mv(url), kj::mv(subInit));
    auto urlList = kj::Vector<kj::Url>(1 + MAX_REDIRECT_COUNT);

    kj::Url parsedUrl = this->parseUrl(js, jsRequest->getUrl());

    // If any optional parameters were specified by the client, append them to
    // the URL's query parameters.
    KJ_IF_SOME(o, options) {
      KJ_IF_SOME(expiration, o.expiration) {
        parsedUrl.query.add(kj::Url::QueryParam{kj::str("expiration"), kj::str(expiration)});
      }
      KJ_IF_SOME(expirationTtl, o.expirationTtl) {
        parsedUrl.query.add(kj::Url::QueryParam{kj::str("expiration_ttl"), kj::str(expirationTtl)});
      }
    }

    urlList.add(kj::mv(parsedUrl));
    return fetchImpl(js, ServiceStub(JSG_THIS), kj::mv(jsRequest), kj::mv(urlList));
  }));
}

jsg::Promise<void> Fetcher::delete_(jsg::Lock& js, kj::String url) {
  RequestInitializerDict subInit;
  subInit.method = kj::str("DELETE");
  return throwOnError(
      js, "DELETE", fetchImpl(js, ServiceStub(JSG_THIS), kj::mv(url), kj::mv(subInit)));
}

namespace {

// Awaits an event sent through a service binding. With `rpc_dispose_cancels_call`, the returned
// promise gets a `[Symbol.dispose]()` method, as a JSRPC call's promise has: disposing the promise
// while the event is in flight cancels the event, and the promise rejects with an `AbortError`.
// Disposing it once the event has finished does nothing. Either way it is a plain Promise.
template <typename T, typename Func>
auto awaitDisposableEvent(jsg::Lock& js,
    IoContext& ioContext,
    kj::StringPtr methodName,
    kj::Promise<T> event,
    Func&& func) {
  if (!FeatureFlags::get(js).getRpcDisposeCancelsCall()) {
    return ioContext.awaitIo(js, kj::mv(event), kj::fwd<Func>(func));
  }

  // The event holds its own reference, so collecting the promise doesn't cancel the event.
  auto canceler = kj::rc<kj::Canceler>();
  auto cancelable = canceler->wrap(kj::mv(event)).attach(canceler.addRef());
  auto promise = ioContext.awaitIo(js, kj::mv(cancelable), kj::fwd<Func>(func));

  promise.setDispose(js,
      js.wrapSimpleFunction(js.v8Context(),
          [canceler = ioContext.addObject(canceler.addRef().toOwn()), methodName](
              jsg::Lock& js, const v8::FunctionCallbackInfo<v8::Value>& info) mutable {
    // `this` is the promise when it's called as `promise[Symbol.dispose]()`, as `using` does.
    KJ_IF_SOME(self, jsg::JsValue(info.This()).tryCast<jsg::JsPromise>()) {
      if (self.state() != jsg::PromiseState::PENDING) return;
      // Nobody may be waiting for the rejection, as with a `using` declaration.
      self.markAsHandled(js);
    }
    canceler->cancel(JSG_KJ_EXCEPTION(DISCONNECTED, DOMAbortError, "The ", methodName,
        "() call was canceled because its promise was disposed."));
  }));
  return promise;
}

}  // namespace

jsg::Promise<Fetcher::QueueResult> Fetcher::queue(jsg::Lock& js,
    kj::String queueName,
    kj::Array<ServiceBindingQueueMessage> messages,
    jsg::Optional<MessageBatchMetadata> metadata) {
  auto& ioContext = IoContext::current();

  auto encodedMessages = kj::heapArrayBuilder<IncomingQueueMessage>(messages.size());
  for (auto& msg: messages) {
    KJ_IF_SOME(b, msg.body) {
      JSG_REQUIRE(msg.serializedBody == kj::none, TypeError,
          "Expected one of body or serializedBody for each message");
      jsg::Serializer serializer(js,
          jsg::Serializer::Options{
            .version = 15,
            .omitHeader = false,
          });
      serializer.write(js, jsg::JsValue(b.getHandle(js)));
      encodedMessages.add(IncomingQueueMessage{.id = kj::mv(msg.id),
        .timestamp = msg.timestamp,
        .body = serializer.release().data,
        .attempts = msg.attempts});
    } else KJ_IF_SOME(b, msg.serializedBody) {
      // `b` arrives via jsg::asBytes() and aliases the V8 BackingStore in the
      // sender's isolate.  The encoded IncomingQueueMessage may be dispatched
      // to a consumer worker running in a different isolate.  Copy into a
      // kj-heap allocation now in case the isolates use different MPKs.
      encodedMessages.add(IncomingQueueMessage{.id = kj::mv(msg.id),
        .timestamp = msg.timestamp,
        .body = kj::heapArray(b.asPtr()),
        .attempts = msg.attempts});
    } else {
      JSG_FAIL_REQUIRE(TypeError, "Expected one of body or serializedBody for each message");
    }
  }

  // Only create worker interface after the error checks above to reduce overhead in case of errors.
  auto worker = getClient(ioContext, kj::none, "queue"_kjc);
  auto event = kj::refcounted<api::QueueCustomEvent>(QueueEvent::Params{
    .queueName = kj::mv(queueName),
    .messages = encodedMessages.finish(),
    .metadata = kj::mv(metadata).orDefault({}),
  });

  auto eventRef =
      kj::addRef(*event);  // attempt to work around windows-specific null pointer deref.
  return awaitDisposableEvent(js, ioContext, "queue"_kj,
      worker->customEvent(kj::mv(eventRef)).attach(kj::mv(worker)),
      [event = kj::mv(event)](jsg::Lock& js, WorkerInterface::CustomEvent::Result result) {
    return Fetcher::QueueResult{
      .outcome = kj::str(result.outcome),
      .ackAll = event->getAckAll(),
      .retryBatch = event->getRetryBatch(),
      .explicitAcks = event->getExplicitAcks(),
      .retryMessages = event->getRetryMessages(),
    };
  });
}

jsg::Promise<Fetcher::ScheduledResult> Fetcher::scheduled(
    jsg::Lock& js, jsg::Optional<ScheduledOptions> options) {
  auto& ioContext = IoContext::current();
  auto worker = getClient(ioContext, kj::none, "scheduled"_kjc);

  auto scheduledTime = ioContext.now();
  auto cron = kj::String();
  KJ_IF_SOME(o, options) {
    KJ_IF_SOME(t, o.scheduledTime) {
      scheduledTime = t;
    }
    KJ_IF_SOME(c, o.cron) {
      cron = kj::mv(c);
    }
  }

  return awaitDisposableEvent(js, ioContext, "scheduled"_kj,
      worker->runScheduled(scheduledTime, cron).attach(kj::mv(worker), kj::mv(cron)),
      [](jsg::Lock& js, WorkerInterface::ScheduledResult result) {
    return Fetcher::ScheduledResult{
      .outcome = kj::str(result.outcome),
      .noRetry = !result.retry,
    };
  });
}

kj::Maybe<kj::Own<jsg::Wrappable>> ExtendedFetcher::snapshotClone() const {
  KJ_IF_SOME(copy, copyForSnapshot()) {
    return ownAsWrappable(kj::mv(copy));
  }
  return kj::none;
}

kj::Maybe<jsg::Ref<Fetcher>> ExtendedFetcher::cloneForSnapshot() const {
  KJ_IF_SOME(copy, copyForSnapshot()) {
    return jsg::Ref<Fetcher>(kj::mv(copy));
  }
  return kj::none;
}

}  // namespace workerd::api
