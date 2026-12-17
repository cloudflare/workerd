// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "kv.h"

#include "http.h"
#include "util.h"

#include <workerd/api/kv-handle/kv-handle.h>
#include <workerd/api/per-isolate-bootstrap.h>
#include <workerd/io/frankenvalue.h>
#include <workerd/io/io-context.h>
#include <workerd/io/limit-enforcer.h>
#include <workerd/util/autogate.h>

namespace workerd::api {

// As documented in Cloudflare's Worker KV limits.
static constexpr size_t kMaxKeyLength = 512;

static void validateKeyName(kj::StringPtr method, kj::StringPtr name) {
  JSG_REQUIRE(name != "", TypeError, "Key name cannot be empty.");
  JSG_REQUIRE(name != ".", TypeError, "\".\" is not allowed as a key name.");
  JSG_REQUIRE(name != "..", TypeError, "\"..\" is not allowed as a key name.");
  JSG_REQUIRE(name.size() <= kMaxKeyLength, Error, "KV ", method, " failed: ", 414,
      " UTF-8 encoded length of ", name.size(), " exceeds key length limit of ", kMaxKeyLength,
      ".");
}

static void parseListMetadata(TraceContext& traceContext,
    jsg::Lock& js,
    jsg::JsValue listResponse,
    kj::Maybe<jsg::JsValue> cacheStatus) {
  static constexpr auto METADATA = "metadata"_kjc;
  static constexpr auto KEYS = "keys"_kjc;
  static constexpr auto CURSOR = "cursor"_kjc;
  static constexpr auto LIST_COMPLETE = "list_complete"_kjc;
  static constexpr auto EXPIRATION = "expiration"_kjc;

  js.withinHandleScope([&] {
    auto obj = KJ_ASSERT_NONNULL(listResponse.tryCast<jsg::JsObject>());

    KJ_IF_SOME(boolVal, obj.get(js, LIST_COMPLETE).tryCast<jsg::JsBoolean>()) {
      traceContext.setTag("cloudflare.kv.response.list_complete"_kjc, boolVal.value(js));
    }

    KJ_IF_SOME(cursor, obj.get(js, CURSOR).tryCast<jsg::JsString>()) {
      traceContext.setTag("cloudflare.kv.response.cursor"_kjc, kj::str(cursor));
    }

    KJ_IF_SOME(expiration, obj.get(js, EXPIRATION).tryCast<jsg::JsNumber>()) {
      KJ_IF_SOME(value, expiration.value(js)) {
        traceContext.setTag("cloudflare.kv.response.expiration"_kjc, static_cast<int64_t>(value));
      }
    }

    KJ_IF_SOME(keysArr, obj.get(js, KEYS).tryCast<jsg::JsArray>()) {
      auto length = keysArr.size();
      traceContext.setTag("cloudflare.kv.response.returned_rows"_kjc, static_cast<int64_t>(length));
      for (int i = 0; i < length; i++) {
        js.withinHandleScope([&] {
          KJ_IF_SOME(key, keysArr.get(js, i).tryCast<jsg::JsObject>()) {
            KJ_IF_SOME(str, key.get(js, METADATA).tryCast<jsg::JsString>()) {
              key.set(js, METADATA, jsg::JsValue::fromJson(js, str));
            }
          }
        });
      }
    }

    obj.set(js, "cacheStatus"_kjc, cacheStatus.orDefault(js.null()));
  });
}

// The message of the DataCloneError that serializing a binding throws.
constexpr auto UNSERIALIZABLE_MESSAGE = "A KV namespace binding cannot be serialized."_kjc;

void KvNamespace::serialize(jsg::Lock& js, jsg::Serializer& serializer) {
  JSG_FAIL_REQUIRE(DOMDataCloneError, UNSERIALIZABLE_MESSAGE);
}

namespace {

// A binding of the TypeScript KvNamespace (src/per_isolate/kv/kv-namespace.ts): an object with
// the class's prototype, given its KvHandle through the module's attachHandle(), which holds the
// key the class reads it from. It is uncloneable, marked as serialization.ts's
// markUncloneable(binding, message) marks an instance: serializing it throws a DataCloneError
// with the C++ class's message.
jsg::JsObject newTsKvNamespaceBinding(jsg::Lock& js,
    kj::StringPtr bindingName,
    kj::Array<KvNamespace::AdditionalHeader> additionalHeaders,
    BindingChannel channel) {
  auto handle = newKvHandle(js, bindingName, kj::mv(additionalHeaders), kj::mv(channel));

  auto exports =
      KJ_ASSERT_NONNULL(requireBootstrapExport(js, "kv/kv-namespace"_kj).tryCast<jsg::JsObject>());
  // The prototype the module exports, which user code cannot replace, unlike the constructor's
  // writable `prototype`.
  auto prototype = KJ_ASSERT_NONNULL(exports.get(js, "prototype"_kj).tryCast<jsg::JsObject>());

  auto context = js.v8Context();
  v8::Local<v8::Object> binding = v8::Object::New(js.v8Isolate);
  jsg::check(binding->SetPrototype(context, v8::Local<v8::Value>(prototype)));
  auto attachHandle =
      KJ_ASSERT_NONNULL(exports.get(js, "attachHandle"_kj).tryCast<jsg::JsFunction>());
  attachHandle.call(js, js.undefined(), jsg::JsValue(binding), handle);
  jsg::check(binding->SetPrivate(context, jsg::IsolateBase::getJsSerializeModeKey(js.v8Isolate),
      v8::Local<v8::Value>(js.str(UNSERIALIZABLE_MESSAGE))));
  return jsg::JsObject(binding);
}

}  // namespace

kj::OneOf<jsg::Ref<KvNamespace>, jsg::JsObject> KvNamespace::deserialize(
    jsg::Lock& js, rpc::SerializationTag tag, jsg::Deserializer& deserializer) {
  auto& handler = KJ_REQUIRE_NONNULL(
      deserializer.getExternalHandler(), "got KvNamespace on non-RPC serialized object?");
  auto& frankenvalueHandler =
      KJ_REQUIRE_NONNULL(kj::tryDowncast<Frankenvalue::CapTableReader>(handler),
          "KvNamespace can only be deserialized from a Frankenvalue capability (e.g. ctx.props).");

  auto& cap = KJ_REQUIRE_NONNULL(frankenvalueHandler.get(deserializer.readRawUint32()),
      "serialized KvNamespace had invalid cap table index");

  KJ_IF_SOME(channel, BindingChannel::tryFromCap(cap)) {
    // Under the autogate, the binding is the TypeScript class, as newKvNamespaceBinding() makes it,
    // with no name or additional headers, as the C++ one has here.
    if (util::Autogate::isEnabled(util::AutogateKey::TS_KV_NAMESPACE)) {
      return newTsKvNamespaceBinding(js, ""_kj, nullptr, kj::mv(channel));
    }
    return js.alloc<KvNamespace>(kj::mv(channel));
  } else {
    KJ_FAIL_REQUIRE("KvNamespace capability in Frankenvalue is not a SubrequestChannel?");
  }
}

v8::Local<v8::Value> newKvNamespaceBinding(jsg::Lock& js,
    kj::String bindingName,
    kj::Array<KvNamespace::AdditionalHeader> additionalHeaders,
    uint subrequestChannel) {
  if (util::Autogate::isEnabled(util::AutogateKey::TS_KV_NAMESPACE)) {
    return newTsKvNamespaceBinding(
        js, bindingName, kj::mv(additionalHeaders), BindingChannel(subrequestChannel));
  }
  // KvNamespace is registered in EW_KV_ISOLATE_TYPES.
  auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<KvNamespace>>(),
      "KvNamespace is missing from the isolate type list");
  return handler.wrap(
      js, js.alloc<KvNamespace>(kj::mv(bindingName), kj::mv(additionalHeaders), subrequestChannel));
}

jsg::Promise<KvNamespace::GetResult> KvNamespace::getSingle(jsg::Lock& js,
    IoContext& context,
    TraceContext& traceContext,
    kj::String name,
    jsg::Optional<kj::OneOf<kj::String, GetOptions>> options) {
  return js.evalNow([&] {
    auto resp = getWithMetadataImpl(
        js, context, traceContext, kj::mv(name), kj::mv(options), LimitEnforcer::KvOpType::GET);
    return resp.then(js,
        [](jsg::Lock&, KvNamespace::GetWithMetadataResult result) { return kj::mv(result.value); });
  });
}

jsg::Promise<jsg::JsRef<jsg::JsMap>> KvNamespace::getBulk(jsg::Lock& js,
    IoContext& context,
    TraceContext& traceContext,
    kj::Array<kj::String> name,
    jsg::Optional<kj::OneOf<kj::String, GetOptions>> options,
    bool withMetadata) {
  return js.evalNow([&] {
    kj::String body = formBulkBodyString(js, name, withMetadata, options);

    // This could be quite large, so let's limit the string length to 512 characters
    auto keysStr = kj::strArray(name, ", ");
    if (keysStr.size() > 512) {
      keysStr = kj::str(keysStr.slice(0, 509), "...");
    }
    traceContext.setTag("cloudflare.kv.query.keys"_kjc, kj::mv(keysStr));
    traceContext.setTag("cloudflare.kv.query.keys.count"_kjc, static_cast<int64_t>(name.size()));

    KJ_IF_SOME(_options, options) {
      KJ_SWITCH_ONEOF(_options) {
        KJ_CASE_ONEOF(type, kj::String) {
          traceContext.setTag("cloudflare.kv.query.type"_kjc, kj::mv(type));
        }
        KJ_CASE_ONEOF(o, GetOptions) {
          KJ_IF_SOME(type, o.type) {
            traceContext.setTag("cloudflare.kv.query.type"_kjc, kj::mv(type));
          }
          KJ_IF_SOME(cacheTtl, o.cacheTtl) {
            traceContext.setTag(
                "cloudflare.kv.query.cache_ttl"_kjc, static_cast<int64_t>(cacheTtl));
          }
        }
      }
    }

    auto span = kj::rc<KvSpan>(kj::mv(traceContext));
    return io.getBulk(js, context, kj::mv(body), span.addRef(),
        [span = span.addRef()](jsg::Lock& js, KvIo::BulkGetResponse response) mutable {
      auto& traceContext = span->traceContext;
      auto result = jsg::JsValue::fromJson(js, response.text);
      auto map = js.map();
      KJ_IF_SOME(obj, result.tryCast<jsg::JsObject>()) {
        auto values = obj.getPropertyNames(js, jsg::KeyCollectionFilter::OWN_ONLY,
            jsg::PropertyFilter::SKIP_SYMBOLS, jsg::IndexFilter::SKIP_INDICES);
        for (int i = 0; i < values.size(); i++) {
          auto key = values.get(js, i);
          map.set(js, kj::mv(key), obj.get(js, key));
        }
        traceContext.setTag(
            "cloudflare.kv.response.returned_rows"_kjc, static_cast<int64_t>(values.size()));
      }
      return jsg::JsRef(js, map);
    });
  });
}

kj::String KvNamespace::formBulkBodyString(jsg::Lock& js,
    kj::Array<kj::String>& names,
    bool withMetadata,
    jsg::Optional<kj::OneOf<kj::String, GetOptions>>& options) {

  kj::String type = kj::str("");
  kj::String cacheTtlStr = kj::str("");
  KJ_IF_SOME(oneOfOptions, options) {
    KJ_SWITCH_ONEOF(oneOfOptions) {
      KJ_CASE_ONEOF(t, kj::String) {
        type = kj::str(t);
      }
      KJ_CASE_ONEOF(options, GetOptions) {
        KJ_IF_SOME(t, options.type) {
          type = kj::str(t);
        }
        KJ_IF_SOME(cacheTtl, options.cacheTtl) {
          cacheTtlStr = kj::str(cacheTtl);
        }
      }
    }
  }
  auto object = js.obj();

  auto keysArray =
      js.arr(names.asPtr(), [](jsg::Lock& js, const kj::String& val) { return js.str(val); });
  object.set(js, "keys", keysArray);

  if (type != kj::str("")) {
    object.set(js, "type", js.str(type));
  }
  if (withMetadata) {
    object.set(js, "withMetadata", js.boolean(true));
  }
  if (cacheTtlStr != kj::str("")) {
    object.set(js, "cacheTtl", js.str(cacheTtlStr));
  }
  return jsg::JsValue(object).toJson(js);
}

kj::OneOf<jsg::Promise<KvNamespace::GetResult>, jsg::Promise<jsg::JsRef<jsg::JsMap>>> KvNamespace::
    get(jsg::Lock& js,
        kj::OneOf<kj::String, kj::Array<kj::String>> name,
        jsg::Optional<kj::OneOf<kj::String, GetOptions>> options) {
  auto& context = IoContext::current();
  TraceContext traceContext = context.makeUserTraceSpan("kv_get"_kjc);
  traceContext.setTag("db.system.name"_kjc, "cloudflare-kv"_kjc);
  traceContext.setTag("db.operation.name"_kjc, "get"_kjc);
  traceContext.setTag("cloudflare.binding.name"_kjc, bindingName.asPtr());
  traceContext.setTag("cloudflare.binding.type"_kjc, "KV"_kjc);

  KJ_SWITCH_ONEOF(name) {
    KJ_CASE_ONEOF(arr, kj::Array<kj::String>) {
      return context.attachSpans(js,
          getBulk(js, context, traceContext, kj::mv(arr), kj::mv(options), false),
          kj::mv(traceContext));
    }
    KJ_CASE_ONEOF(str, kj::String) {
      return context.attachSpans(js,
          getSingle(js, context, traceContext, kj::mv(str), kj::mv(options)), kj::mv(traceContext));
    }
  }
  KJ_UNREACHABLE;
};

jsg::Promise<KvNamespace::GetWithMetadataResult> KvNamespace::getWithMetadataSingle(jsg::Lock& js,
    IoContext& context,
    TraceContext& traceContext,
    kj::String name,
    jsg::Optional<kj::OneOf<kj::String, GetOptions>> options) {
  return getWithMetadataImpl(
      js, context, traceContext, kj::mv(name), kj::mv(options), LimitEnforcer::KvOpType::GET_WITH);
}

kj::OneOf<jsg::Promise<KvNamespace::GetWithMetadataResult>, jsg::Promise<jsg::JsRef<jsg::JsMap>>>
KvNamespace::getWithMetadata(jsg::Lock& js,
    kj::OneOf<kj::Array<kj::String>, kj::String> name,
    jsg::Optional<kj::OneOf<kj::String, GetOptions>> options) {

  auto& context = IoContext::current();
  TraceContext traceContext = context.makeUserTraceSpan("kv_getWithMetadata"_kjc);
  traceContext.setTag("db.system.name"_kjc, "cloudflare-kv"_kjc);
  traceContext.setTag("db.operation.name"_kjc, "get"_kjc);
  traceContext.setTag("cloudflare.binding.name"_kjc, bindingName.asPtr());
  traceContext.setTag("cloudflare.binding.type"_kjc, "KV"_kjc);
  KJ_SWITCH_ONEOF(name) {
    KJ_CASE_ONEOF(arr, kj::Array<kj::String>) {
      return context.attachSpans(js,
          getBulk(js, context, traceContext, kj::mv(arr), kj::mv(options), true),
          kj::mv(traceContext));
    }
    KJ_CASE_ONEOF(str, kj::String) {
      return context.attachSpans(js,
          getWithMetadataSingle(js, context, traceContext, kj::mv(str), kj::mv(options)),
          kj::mv(traceContext));
    }
  }
  KJ_UNREACHABLE;
}

jsg::Promise<KvNamespace::GetWithMetadataResult> KvNamespace::getWithMetadataImpl(jsg::Lock& js,
    IoContext& context,
    TraceContext& traceContext,
    kj::String name,
    jsg::Optional<kj::OneOf<kj::String, GetOptions>> options,
    LimitEnforcer::KvOpType op) {
  validateKeyName("GET", name);

  traceContext.setTag("cloudflare.kv.query.keys"_kjc, name.asPtr());
  traceContext.setTag("cloudflare.kv.query.keys.count"_kjc, static_cast<int64_t>(1));

  kj::Maybe<kj::String> type;
  kj::Maybe<int> cacheTtl;
  KJ_IF_SOME(oneOfOptions, options) {
    KJ_SWITCH_ONEOF(oneOfOptions) {
      KJ_CASE_ONEOF(t, kj::String) {
        type = kj::str(t);
        traceContext.setTag("cloudflare.kv.query.type"_kjc, kj::mv(t));
      }
      KJ_CASE_ONEOF(options, GetOptions) {
        KJ_IF_SOME(t, options.type) {
          type = kj::str(t);
          traceContext.setTag("cloudflare.kv.query.type"_kjc, kj::mv(t));
        }
        KJ_IF_SOME(ttl, options.cacheTtl) {
          cacheTtl = ttl;
          traceContext.setTag("cloudflare.kv.query.cache_ttl"_kjc, static_cast<int64_t>(ttl));
        }
      }
    }
  }

  auto isJson = kj::Maybe<kj::StringPtr>(type).orDefault("text") == "json";
  return io.get(js, context, kj::mv(name), cacheTtl, op, kj::mv(type),
      kj::rc<KvSpan>(kj::mv(traceContext)),
      [isJson](jsg::Lock& js, KvIo::GetResponse response) -> GetWithMetadataResult {
    auto cacheStatus = response.cacheStatus.map(
        [&](kj::String& cs) { return jsg::JsRef<jsg::JsValue>(js, js.strIntern(cs)); });

    GetResult result;
    KJ_IF_SOME(value, response.value) {
      KJ_SWITCH_ONEOF(value) {
        KJ_CASE_ONEOF(text, kj::String) {
          if (isJson) {
            result = jsg::JsRef(js, jsg::JsValue::fromJson(js, text));
          } else {
            result = kj::mv(text);
          }
        }
        KJ_CASE_ONEOF(bytes, kj::Array<byte>) {
          result = kj::mv(bytes);
        }
        KJ_CASE_ONEOF(stream, JsReadableStream) {
          result = kj::mv(stream);
        }
      }
    }

    kj::Maybe<jsg::JsRef<jsg::JsValue>> meta;
    KJ_IF_SOME(metaStr, response.metadata) {
      meta = jsg::JsRef(js, jsg::JsValue::fromJson(js, metaStr));
    }
    return GetWithMetadataResult{
      kj::mv(result),
      kj::mv(meta),
      kj::mv(cacheStatus),
    };
  });
}

jsg::Promise<jsg::JsRef<jsg::JsValue>> KvNamespace::list(
    jsg::Lock& js, jsg::Optional<ListOptions> options) {
  return js.evalNow([&] {
    auto& context = IoContext::current();
    TraceContext traceContext = context.makeUserTraceSpan("kv_list"_kjc);

    traceContext.setTag("db.system.name"_kjc, "cloudflare-kv"_kjc);
    traceContext.setTag("db.operation.name"_kjc, "list"_kjc);
    traceContext.setTag("cloudflare.binding.name"_kjc, bindingName.asPtr());
    traceContext.setTag("cloudflare.binding.type"_kjc, "KV"_kjc);

    kj::Maybe<int> limit;
    kj::Maybe<kj::String> prefix;
    kj::Maybe<kj::String> cursor;
    KJ_IF_SOME(o, options) {
      KJ_IF_SOME(l, o.limit) {
        traceContext.setTag("cloudflare.kv.query.limit"_kjc, static_cast<int64_t>(l));
        limit = l;
      }
      KJ_IF_SOME(maybePrefix, o.prefix) {
        KJ_IF_SOME(p, maybePrefix) {
          traceContext.setTag("cloudflare.kv.query.prefix"_kjc, p.asPtr());
          prefix = kj::mv(p);
        }
      }
      KJ_IF_SOME(maybeCursor, o.cursor) {
        KJ_IF_SOME(c, maybeCursor) {
          traceContext.setTag("cloudflare.kv.query.cursor"_kjc, c.asPtr());
          cursor = kj::mv(c);
        }
      }
    }

    auto span = kj::rc<KvSpan>(kj::mv(traceContext));
    return io.list(js, context, limit, kj::mv(prefix), kj::mv(cursor), span.addRef(),
        [span = span.addRef()](jsg::Lock& js, KvIo::ListResponse response) mutable {
      auto result = jsg::JsValue::fromJson(js, response.text);
      parseListMetadata(span->traceContext, js, result,
          response.cacheStatus.map(
              [&](kj::String& cs) -> jsg::JsValue { return js.strIntern(cs); }));
      return jsg::JsRef(js, result);
    });
  });
}

jsg::Promise<void> KvNamespace::put(jsg::Lock& js,
    kj::String name,
    KvNamespace::PutBody body,
    jsg::Optional<PutOptions> options,
    const jsg::TypeHandler<KvNamespace::PutSupportedTypes>& putTypeHandler) {
  return js.evalNow([&] {
    validateKeyName("PUT", name);

    auto& context = IoContext::current();
    TraceContext traceContext = context.makeUserTraceSpan("kv_put"_kjc);

    traceContext.setTag("db.system.name"_kjc, "cloudflare-kv"_kjc);
    traceContext.setTag("db.operation.name"_kjc, "put"_kjc);
    traceContext.setTag("cloudflare.binding.name"_kjc, bindingName.asPtr());
    traceContext.setTag("cloudflare.binding.type"_kjc, "KV"_kjc);
    traceContext.setTag("cloudflare.kv.query.keys"_kjc, name.asPtr());
    traceContext.setTag("cloudflare.kv.query.keys.count"_kjc, static_cast<int64_t>(1));

    kj::Maybe<int> expiration;
    kj::Maybe<int> expirationTtl;
    kj::Maybe<kj::String> metadataJson;

    // Collect the optional parameters the client specified, to pass to KvIo::put().
    KJ_IF_SOME(o, options) {
      KJ_IF_SOME(e, o.expiration) {
        traceContext.setTag("cloudflare.kv.query.expiration"_kjc, static_cast<int64_t>(e));
        expiration = e;
      }
      KJ_IF_SOME(ttl, o.expirationTtl) {
        traceContext.setTag("cloudflare.kv.query.expiration_ttl"_kjc, static_cast<int64_t>(ttl));
        expirationTtl = ttl;
      }
      KJ_IF_SOME(maybeMetadata, o.metadata) {
        KJ_IF_SOME(metadata, maybeMetadata) {
          metadataJson = metadata.getHandle(js).toJson(js);
          traceContext.setTag("cloudflare.kv.query.metadata"_kjc, true);
        }
      }
    }

    PutSupportedTypes supportedBody;

    KJ_SWITCH_ONEOF(body) {
      KJ_CASE_ONEOF(text, kj::String) {
        supportedBody = kj::mv(text);
      }
      KJ_CASE_ONEOF(object, jsg::JsObject) {
        supportedBody = JSG_REQUIRE_NONNULL(putTypeHandler.tryUnwrap(js, object), TypeError,
            "KV put() accepts only strings, ArrayBuffers, ArrayBufferViews, and "
            "ReadableStreams as values.");
        JSG_REQUIRE(!supportedBody.is<kj::String>(), TypeError,
            "KV put() accepts only strings, ArrayBuffers, ArrayBufferViews, and "
            "ReadableStreams as values.");
        // TODO(someday): replace this with logic to do something smarter with Objects
      }
    }

    // `data` aliases the V8 BackingStore via jsg::asBytes().  KvIo::put()
    // writes it after context.waitForOutputLocks() has released the
    // isolate lock, relinquishing any MPK keys.  Copy the data while we
    // have the key.
    KJ_IF_SOME(data, supportedBody.tryGet<kj::Array<byte>>()) {
      data = kj::heapArray(data.asPtr());
    }

    return context.attachSpans(js,
        io.put(js, context, kj::mv(name), expiration, expirationTtl, kj::mv(metadataJson),
            kj::mv(supportedBody), traceContext),
        kj::mv(traceContext));
  });
}

jsg::Promise<void> KvNamespace::delete_(jsg::Lock& js, kj::String name) {
  return js.evalNow([&] {
    validateKeyName("DELETE", name);

    auto& context = IoContext::current();
    TraceContext traceContext = context.makeUserTraceSpan("kv_delete"_kjc);

    traceContext.setTag("db.system.name"_kjc, "cloudflare-kv"_kjc);
    traceContext.setTag("db.operation.name"_kjc, "delete"_kjc);
    traceContext.setTag("cloudflare.binding.name"_kjc, bindingName.asPtr());
    traceContext.setTag("cloudflare.binding.type"_kjc, "KV"_kjc);
    traceContext.setTag("cloudflare.kv.query.keys"_kjc, name.asPtr());
    traceContext.setTag("cloudflare.kv.query.keys.count"_kjc, static_cast<int64_t>(1));

    return context.attachSpans(
        js, io.delete_(js, context, name, traceContext), kj::mv(traceContext));
  });
}

jsg::Ref<JsRpcPromise> KvNamespace::deleteBulk(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::Lock& js = jsg::Lock::from(args.GetIsolate());
  auto fetcher = io.newServiceStub(js);
  auto method = JSG_REQUIRE_NONNULL(
      fetcher.getRpcMethodInternal(js, kj::str("delete"_kj)), Error, "missing delete method");
  return method->call(args);
}

kj::Maybe<kj::Own<jsg::Wrappable>> KvNamespace::snapshotClone() const {
  KJ_IF_SOME(clone, io.tryCloneForSnapshot()) {
    return ownAsWrappable(kj::refcounted<KvNamespace>(kj::str(bindingName), kj::mv(clone)));
  }
  return kj::none;
}

}  // namespace workerd::api
