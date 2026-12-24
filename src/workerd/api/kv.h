// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/api/js-readable-stream.h>
#include <workerd/api/kv-io.h>
#include <workerd/api/worker-rpc.h>
#include <workerd/io/limit-enforcer.h>
#include <workerd/jsg/jsg.h>

namespace workerd {
class IoContext;
}
namespace workerd::api {

// A capability to a KV namespace.
class KvNamespace: public jsg::Object {
 public:
  using AdditionalHeader = KvAdditionalHeader;

  // `subrequestChannel` is the numbered channel the namespace's requests go to.
  // `additionalHeaders` is what gets appended to every outbound request.
  explicit KvNamespace(
      kj::String bindingName, kj::Array<AdditionalHeader> additionalHeaders, uint subrequestChannel)
      : io(BindingChannel(subrequestChannel), kj::mv(additionalHeaders)),
        bindingName(kj::mv(bindingName)) {}

  // A namespace without a binding name or additional headers, as decoded from a capability (e.g.
  // in `ctx.props`).
  explicit KvNamespace(BindingChannel channel)
      : io(kj::mv(channel), kj::Array<AdditionalHeader>()),
        bindingName(nullptr) {}

  KvNamespace(kj::String bindingName, KvIo io): io(kj::mv(io)), bindingName(kj::mv(bindingName)) {}

  struct GetOptions {
    jsg::Optional<kj::String> type;
    jsg::Optional<int> cacheTtl;

    JSG_STRUCT(type, cacheTtl);
    JSG_STRUCT_TS_OVERRIDE(KVNamespaceGetOptions<Type> {
      type: Type;
    });
  };

  using GetResult =
      kj::Maybe<kj::OneOf<JsReadableStream, kj::Array<byte>, kj::String, jsg::JsRef<jsg::JsValue>>>;

  jsg::Promise<KvNamespace::GetResult> getSingle(jsg::Lock& js,
      IoContext& context,
      TraceContext& traceContext,
      kj::String name,
      jsg::Optional<kj::OneOf<kj::String, GetOptions>> options);

  jsg::Promise<jsg::JsRef<jsg::JsMap>> getBulk(jsg::Lock& js,
      IoContext& context,
      TraceContext& traceContext,
      kj::Array<kj::String> name,
      jsg::Optional<kj::OneOf<kj::String, GetOptions>> options,
      bool withMetadata);

  kj::String formBulkBodyString(jsg::Lock& js,
      kj::Array<kj::String>& names,
      bool withMetadata,
      jsg::Optional<kj::OneOf<kj::String, GetOptions>>& options);

  kj::OneOf<jsg::Promise<KvNamespace::GetResult>, jsg::Promise<jsg::JsRef<jsg::JsMap>>> get(
      jsg::Lock& js,
      kj::OneOf<kj::String, kj::Array<kj::String>> name,
      jsg::Optional<kj::OneOf<kj::String, GetOptions>> options);

  struct GetWithMetadataResult {
    GetResult value;
    kj::Maybe<jsg::JsRef<jsg::JsValue>> metadata;
    kj::Maybe<jsg::JsRef<jsg::JsValue>> cacheStatus;

    JSG_STRUCT(value, metadata, cacheStatus);
    JSG_STRUCT_TS_OVERRIDE(KVNamespaceGetWithMetadataResult<Value, Metadata> {
      value: Value | null;
      metadata: Metadata | null;
      cacheStatus: string | null;
    });
  };

  jsg::Promise<GetWithMetadataResult> getWithMetadataImpl(jsg::Lock& js,
      IoContext& context,
      TraceContext& traceContext,
      kj::String name,
      jsg::Optional<kj::OneOf<kj::String, GetOptions>> options,
      LimitEnforcer::KvOpType op);

  jsg::Promise<KvNamespace::GetWithMetadataResult> getWithMetadataSingle(jsg::Lock& js,
      IoContext& context,
      TraceContext& traceContext,
      kj::String name,
      jsg::Optional<kj::OneOf<kj::String, GetOptions>> options);

  kj::OneOf<jsg::Promise<KvNamespace::GetWithMetadataResult>, jsg::Promise<jsg::JsRef<jsg::JsMap>>>
  getWithMetadata(jsg::Lock& js,
      kj::OneOf<kj::Array<kj::String>, kj::String> name,
      jsg::Optional<kj::OneOf<kj::String, GetOptions>> options);
  struct ListOptions {
    jsg::Optional<int> limit;
    jsg::Optional<kj::Maybe<kj::String>> prefix;
    jsg::Optional<kj::Maybe<kj::String>> cursor;

    JSG_STRUCT(limit, prefix, cursor);
    JSG_STRUCT_TS_OVERRIDE(KVNamespaceListOptions);
  };

  jsg::Promise<jsg::JsRef<jsg::JsValue>> list(jsg::Lock& js, jsg::Optional<ListOptions> options);

  // Optional parameter for passing options into a Fetcher::put. Initially
  // intended for supporting expiration times in KV bindings.
  struct PutOptions {
    jsg::Optional<int> expiration;
    jsg::Optional<int> expirationTtl;
    jsg::Optional<kj::Maybe<jsg::JsRef<jsg::JsValue>>> metadata;

    JSG_STRUCT(expiration, expirationTtl, metadata);
    JSG_STRUCT_TS_OVERRIDE(KVNamespacePutOptions);
  };

  // We can't just list the supported types in this OneOf because if we did then arbitrary objects
  // would get coerced into meaningless strings like "[object Object]". Instead we first use this
  // OneOf to differentiate between primitives and objects, and check the object for the types that
  // we specifically support later.
  using PutBody = kj::OneOf<kj::String, jsg::JsObject>;

  using PutSupportedTypes = kj::OneOf<kj::String, kj::Array<byte>, JsReadableStream>;

  jsg::Promise<void> put(jsg::Lock& js,
      kj::String name,
      PutBody body,
      jsg::Optional<PutOptions> options,
      const jsg::TypeHandler<PutSupportedTypes>& putTypeHandler);

  jsg::Promise<void> delete_(jsg::Lock& js, kj::String name);
  jsg::Ref<JsRpcPromise> deleteBulk(const v8::FunctionCallbackInfo<v8::Value>& args);

  // A binding transfers through a startup snapshot as its channel number, name and headers. A
  // namespace carried as a capability belongs to one IoContext.
  kj::Maybe<kj::Own<jsg::Wrappable>> snapshotClone() const override;

  JSG_RESOURCE_TYPE(KvNamespace, CompatibilityFlags::Reader flags) {
    JSG_METHOD(get);
    JSG_METHOD(list);
    JSG_METHOD(put);
    JSG_METHOD(getWithMetadata);
    JSG_METHOD_NAMED(delete, delete_);
    if (flags.getWorkerdExperimental()) {
      // Temporary method for tests
      JSG_METHOD(deleteBulk);
    }

    JSG_TS_ROOT();

    JSG_TS_DEFINE(
      interface KVNamespaceListKey<Metadata, Key extends string = string> {
        name: Key;
        expiration?: number;
        metadata?: Metadata;
      }
      type KVNamespaceListResult<Metadata, Key extends string = string> =
        | { list_complete: false; keys: KVNamespaceListKey<Metadata, Key>[]; cursor: string; cacheStatus: string | null; }
        | { list_complete: true; keys: KVNamespaceListKey<Metadata, Key>[]; cacheStatus: string | null; };
      // Bulk getWithMetadata() passes each entry of the backend's JSON through unchanged, so
      // entries carry only `value` and `metadata`; `cacheStatus` comes from the single-key path's
      // CF-Cache-Status header.
      type KVNamespaceGetWithMetadataBulkResult<Value, Metadata> = Omit<KVNamespaceGetWithMetadataResult<Value, Metadata>, "cacheStatus">;
    );
    // `Metadata` before `Key` type parameter for backwards-compatibility with `workers-types@3`.
    // `Key` is also an optional type parameter, which must come after required parameters.

    if (flags.getWorkerdExperimental()) {
      JSG_TS_OVERRIDE(KVNamespace<Key extends string = string> {
        get(key: Key, options?: Partial<KVNamespaceGetOptions<undefined>>): Promise<string | null>;
        get(key: Key, type: "text"): Promise<string | null>;
        get<ExpectedValue = unknown>(key: Key, type: "json"): Promise<ExpectedValue | null>;
        get(key: Key, type: "arrayBuffer"): Promise<ArrayBuffer | null>;
        get(key: Key, type: "stream"): Promise<ReadableStream | null>;
        get(key: Key, options?: KVNamespaceGetOptions<"text">): Promise<string | null>;
        get<ExpectedValue = unknown>(key: Key, options?: KVNamespaceGetOptions<"json">): Promise<ExpectedValue | null>;
        get(key: Key, options?: KVNamespaceGetOptions<"arrayBuffer">): Promise<ArrayBuffer | null>;
        get(key: Key, options?: KVNamespaceGetOptions<"stream">): Promise<ReadableStream | null>;

        get(key: Array<Key>, type: "text"): Promise<Map<string, string | null>>;
        get<ExpectedValue = unknown>(key: Array<Key>, type: "json"): Promise<Map<string, ExpectedValue | null>>;
        get(key: Array<Key>, options?: Partial<KVNamespaceGetOptions<undefined>>): Promise<Map<string, string | null>>;
        get(key: Array<Key>, options?: KVNamespaceGetOptions<"text">): Promise<Map<string, string | null>>;
        get<ExpectedValue = unknown>(key: Array<Key>, options?: KVNamespaceGetOptions<"json">): Promise<Map<string, ExpectedValue | null>>;

        list<Metadata = unknown>(options?: KVNamespaceListOptions): Promise<KVNamespaceListResult<Metadata, Key>>;

        put(key: Key, value: string | ArrayBuffer | ArrayBufferView | ReadableStream, options?: KVNamespacePutOptions): Promise<void>;

        getWithMetadata<Metadata = unknown>(key: Key, options?: Partial<KVNamespaceGetOptions<undefined>>): Promise<KVNamespaceGetWithMetadataResult<string, Metadata>>;
        getWithMetadata<Metadata = unknown>(key: Key, type: "text"): Promise<KVNamespaceGetWithMetadataResult<string, Metadata>>;
        getWithMetadata<ExpectedValue = unknown, Metadata = unknown>(key: Key, type: "json"): Promise<KVNamespaceGetWithMetadataResult<ExpectedValue, Metadata>>;
        getWithMetadata<Metadata = unknown>(key: Key, type: "arrayBuffer"): Promise<KVNamespaceGetWithMetadataResult<ArrayBuffer, Metadata>>;
        getWithMetadata<Metadata = unknown>(key: Key, type: "stream"): Promise<KVNamespaceGetWithMetadataResult<ReadableStream, Metadata>>;
        getWithMetadata<Metadata = unknown>(key: Key, options: KVNamespaceGetOptions<"text">): Promise<KVNamespaceGetWithMetadataResult<string, Metadata>>;
        getWithMetadata<ExpectedValue = unknown, Metadata = unknown>(key: Key, options: KVNamespaceGetOptions<"json">): Promise<KVNamespaceGetWithMetadataResult<ExpectedValue, Metadata>>;
        getWithMetadata<Metadata = unknown>(key: Key, options: KVNamespaceGetOptions<"arrayBuffer">): Promise<KVNamespaceGetWithMetadataResult<ArrayBuffer, Metadata>>;
        getWithMetadata<Metadata = unknown>(key: Key, options: KVNamespaceGetOptions<"stream">): Promise<KVNamespaceGetWithMetadataResult<ReadableStream, Metadata>>;

        getWithMetadata<Metadata = unknown>(key: Array<Key>, type: "text"): Promise<Map<string, KVNamespaceGetWithMetadataBulkResult<string, Metadata>>;
        getWithMetadata<ExpectedValue = unknown, Metadata = unknown>(key: Array<Key>, type: "json"): Promise<Map<string, KVNamespaceGetWithMetadataBulkResult<ExpectedValue, Metadata>>;
        getWithMetadata<Metadata = unknown>(key: Array<Key>, options?: Partial<KVNamespaceGetOptions<undefined>>): Promise<Map<string, KVNamespaceGetWithMetadataBulkResult<string, Metadata>>;
        getWithMetadata<Metadata = unknown>(key: Array<Key>, options?: KVNamespaceGetOptions<"text">): Promise<Map<string, KVNamespaceGetWithMetadataBulkResult<string, Metadata>>;
        getWithMetadata<ExpectedValue = unknown, Metadata = unknown>(key: Array<Key>, options?: KVNamespaceGetOptions<"json">): Promise<Map<string, KVNamespaceGetWithMetadataBulkResult<ExpectedValue, Metadata>>;
        delete(key: Key): Promise<void>;
        deleteBulk(keys: Key | Key[]): Promise<void>;
      });
    } else {
      JSG_TS_OVERRIDE(KVNamespace<Key extends string = string> {
        get(key: Key, options?: Partial<KVNamespaceGetOptions<undefined>>): Promise<string | null>;
        get(key: Key, type: "text"): Promise<string | null>;
        get<ExpectedValue = unknown>(key: Key, type: "json"): Promise<ExpectedValue | null>;
        get(key: Key, type: "arrayBuffer"): Promise<ArrayBuffer | null>;
        get(key: Key, type: "stream"): Promise<ReadableStream | null>;
        get(key: Key, options?: KVNamespaceGetOptions<"text">): Promise<string | null>;
        get<ExpectedValue = unknown>(key: Key, options?: KVNamespaceGetOptions<"json">): Promise<ExpectedValue | null>;
        get(key: Key, options?: KVNamespaceGetOptions<"arrayBuffer">): Promise<ArrayBuffer | null>;
        get(key: Key, options?: KVNamespaceGetOptions<"stream">): Promise<ReadableStream | null>;

        get(key: Array<Key>, type: "text"): Promise<Map<string, string | null>>;
        get<ExpectedValue = unknown>(key: Array<Key>, type: "json"): Promise<Map<string, ExpectedValue | null>>;
        get(key: Array<Key>, options?: Partial<KVNamespaceGetOptions<undefined>>): Promise<Map<string, string | null>>;
        get(key: Array<Key>, options?: KVNamespaceGetOptions<"text">): Promise<Map<string, string | null>>;
        get<ExpectedValue = unknown>(key: Array<Key>, options?: KVNamespaceGetOptions<"json">): Promise<Map<string, ExpectedValue | null>>;

        list<Metadata = unknown>(options?: KVNamespaceListOptions): Promise<KVNamespaceListResult<Metadata, Key>>;

        put(key: Key, value: string | ArrayBuffer | ArrayBufferView | ReadableStream, options?: KVNamespacePutOptions): Promise<void>;

        getWithMetadata<Metadata = unknown>(key: Key, options?: Partial<KVNamespaceGetOptions<undefined>>): Promise<KVNamespaceGetWithMetadataResult<string, Metadata>>;
        getWithMetadata<Metadata = unknown>(key: Key, type: "text"): Promise<KVNamespaceGetWithMetadataResult<string, Metadata>>;
        getWithMetadata<ExpectedValue = unknown, Metadata = unknown>(key: Key, type: "json"): Promise<KVNamespaceGetWithMetadataResult<ExpectedValue, Metadata>>;
        getWithMetadata<Metadata = unknown>(key: Key, type: "arrayBuffer"): Promise<KVNamespaceGetWithMetadataResult<ArrayBuffer, Metadata>>;
        getWithMetadata<Metadata = unknown>(key: Key, type: "stream"): Promise<KVNamespaceGetWithMetadataResult<ReadableStream, Metadata>>;
        getWithMetadata<Metadata = unknown>(key: Key, options: KVNamespaceGetOptions<"text">): Promise<KVNamespaceGetWithMetadataResult<string, Metadata>>;
        getWithMetadata<ExpectedValue = unknown, Metadata = unknown>(key: Key, options: KVNamespaceGetOptions<"json">): Promise<KVNamespaceGetWithMetadataResult<ExpectedValue, Metadata>>;
        getWithMetadata<Metadata = unknown>(key: Key, options: KVNamespaceGetOptions<"arrayBuffer">): Promise<KVNamespaceGetWithMetadataResult<ArrayBuffer, Metadata>>;
        getWithMetadata<Metadata = unknown>(key: Key, options: KVNamespaceGetOptions<"stream">): Promise<KVNamespaceGetWithMetadataResult<ReadableStream, Metadata>>;

        getWithMetadata<Metadata = unknown>(key: Array<Key>, type: "text"): Promise<Map<string, KVNamespaceGetWithMetadataBulkResult<string, Metadata>>;
        getWithMetadata<ExpectedValue = unknown, Metadata = unknown>(key: Array<Key>, type: "json"): Promise<Map<string, KVNamespaceGetWithMetadataBulkResult<ExpectedValue, Metadata>>;
        getWithMetadata<Metadata = unknown>(key: Array<Key>, options?: Partial<KVNamespaceGetOptions<undefined>>): Promise<Map<string, KVNamespaceGetWithMetadataBulkResult<string, Metadata>>;
        getWithMetadata<Metadata = unknown>(key: Array<Key>, options?: KVNamespaceGetOptions<"text">): Promise<Map<string, KVNamespaceGetWithMetadataBulkResult<string, Metadata>>;
        getWithMetadata<ExpectedValue = unknown, Metadata = unknown>(key: Array<Key>, options?: KVNamespaceGetOptions<"json">): Promise<Map<string, KVNamespaceGetWithMetadataBulkResult<ExpectedValue, Metadata>>;
        delete(key: Key): Promise<void>;
      });
    }
  }

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
    io.visitForMemoryInfo(tracker);
  }

  // serialize() always throws; only deserialize() (from a Frankenvalue capability, e.g. ctx.props)
  // is supported. Under the TS_KV_NAMESPACE autogate, deserialize() makes a binding of the
  // TypeScript KvNamespace, as newKvNamespaceBinding() does.
  void serialize(jsg::Lock& js, jsg::Serializer& serializer);
  static kj::OneOf<jsg::Ref<KvNamespace>, jsg::JsObject> deserialize(
      jsg::Lock& js, rpc::SerializationTag tag, jsg::Deserializer& deserializer);

  JSG_SERIALIZABLE(rpc::SerializationTag::KV_NAMESPACE);

 private:
  KvIo io;

  kj::String bindingName;
};

// Builds the JavaScript value of a KV namespace binding: the value an embedder puts in `env`
// for a binding configured with a numbered subrequest channel. `additionalHeaders` is appended,
// in order, to every outbound request. Embedders call this rather than allocating a KvNamespace
// themselves, so the binding's JavaScript type is decided in one place.
v8::Local<v8::Value> newKvNamespaceBinding(jsg::Lock& js,
    kj::String bindingName,
    kj::Array<KvNamespace::AdditionalHeader> additionalHeaders,
    uint subrequestChannel);

#define EW_KV_ISOLATE_TYPES                                                                        \
  api::KvNamespace, api::KvNamespace::ListOptions, api::KvNamespace::GetOptions,                   \
      api::KvNamespace::PutOptions, api::KvNamespace::GetWithMetadataResult
// The list of kv.h types that are added to worker.c++'s JSG_DECLARE_ISOLATE_TYPE
}  // namespace workerd::api
