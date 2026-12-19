// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/jsg/jsg.h>

#include <v8-exception.h>
#include <v8-value-serializer.h>

#include <kj/vector.h>

namespace workerd::jsg {

// The serialization tag of an instance of a class implemented in JavaScript (see Serializer).
// Keep in sync with jsSerializable in worker-interface.capnp.
constexpr uint32_t SERIALIZATION_TAG_JS_SERIALIZABLE = 23;

// The serialization tags that the C++ DOMException class, which V8's has replaced, wrote. Keep in
// sync with domException and domExceptionV2 in worker-interface.capnp. Values written with them
// may persist, so the deserializer still reads them, creating V8's DOMException.
//
// SERIALIZATION_TAG_DOM_EXCEPTION_V1 is written as the name, length-delimited, then an object
// whose own `message` and `stack` are strings. SERIALIZATION_TAG_DOM_EXCEPTION_V2 is written as
// the name, the message and the stack, all length-delimited.
constexpr uint32_t SERIALIZATION_TAG_DOM_EXCEPTION_V1 = 7;
constexpr uint32_t SERIALIZATION_TAG_DOM_EXCEPTION_V2 = 8;

// The serialization tags of V8's DOMException and of its QuotaExceededError. Keep in sync with
// domExceptionV3 and quotaExceededError in worker-interface.capnp.
//
// Both are written as the name and the message, length-delimited, then a uint32 that is 1 if the
// instance has an own `stack`, followed by its value, or else 0. A QuotaExceededError's flags
// follow, saying which of its quota and requested amounts follow, each as the bits of a double.
// Last come a uint32 count and that many pairs of a string key and a value: the instance's other
// own string-keyed properties if the writer uses enhanced error serialization, and else none.
constexpr uint32_t SERIALIZATION_TAG_DOM_EXCEPTION_V3 = 24;
constexpr uint32_t SERIALIZATION_TAG_QUOTA_EXCEEDED_ERROR = 25;
constexpr uint32_t DOM_EXCEPTION_HAS_STACK = 1;
constexpr uint32_t QUOTA_EXCEEDED_ERROR_HAS_QUOTA = 1;
constexpr uint32_t QUOTA_EXCEEDED_ERROR_HAS_REQUESTED = 2;

// The names of the V8 private properties of the protocol by which classes implemented in
// JavaScript are serialized (see Serializer). src/per_isolate/serialization.ts uses the same names.
constexpr kj::StringPtr JS_SERIALIZE_MODE_KEY = "workerd:serializeMode"_kj;
constexpr kj::StringPtr JS_CLONEABLE_KEY = "workerd:cloneable"_kj;
// The JS_SERIALIZE_MODE_KEY mark of an uncloneable instance, as serialization.ts's kUncloneable.
// Any mark but a cloneable class's descriptor or a string would do: a string mark is the message
// of the DataCloneError that serializing the instance throws.
constexpr double JS_SERIALIZE_MODE_UNCLONEABLE = 0;

// The runtime's internal JavaScript modules loaded in a context (the per-isolate bootstrap's, see
// api/per-isolate-bootstrap.h), which the deserializer looks up classes implemented in JavaScript
// among. Stored in the context's ContextPointerSlot::BOOTSTRAP_STATE slot, which, in a context
// that runs the per-isolate bootstrap, nothing else may set: the bootstrap reads the slot back as
// its own implementation.
class BootstrapModules {
 public:
  // Returns the exports of the module named `specifier` if it has been loaded, or kj::none. Must
  // not run JavaScript.
  virtual kj::Maybe<JsValue> tryGetLoadedExports(Lock& js, kj::StringPtr specifier) = 0;

 protected:
  ~BootstrapModules() noexcept(false) = default;
};

// Returns the BootstrapModules of the current context, if any.
kj::Maybe<BootstrapModules&> tryGetBootstrapModules(Lock& js);

// Whether the writer uses enhanced error serialization, as writeApiObject() takes it.
WD_STRONG_BOOL(EnhancedErrorSerialization);

// Wraps the v8::ValueSerializer and v8::ValueSerializer::Delegate implementation.
// Must be allocated on the stack, and requires that a v8::HandleScope exist in
// the stack.
//
// To declare a JSG_RESOURCE_TYPE as serializeable, you must declare two special methods
// `serialize()` and `deserialize()`, and also use the JSG_SERIALIZABLE macro, which must appear
// after the `JSG_RESOURCE_TYPE` block (NOT inside it). Example:
//
//     class Foo: public jsg::Object {
//     public:
//       // ...
//
//       JSG_RESOURCE_TYPE(Foo) {
//         // ...
//       }
//
//       void serialize(jsg::Lock& js, jsg::Serializer& serializer);
//       static jsg::Ref<Foo> deserialize(Lock& js, MyTag tag, Deserializer& deserializer);
//       JSG_SERIALIZABLE(MyTag::FOO_V2, MyTag::FOO_V1);
//
//       // ...
//     };
//
// * `MyTag` is some enum type declared in the application which enumerates all known serializeable
//   types. This can be any enum, but it is suggested that all types in the application use the
//   same enum type, and the numeric values of the tags must never change. A Cap'n Proto enum is
//   suggested.
// * `JSG_SERIALIZABLE`'s parameters are a list of tags that encode this type. There may be more
//   than one tag listed to support versioning. The first tag listed is the current version, which
//   is the format that `serialize()` will write. The other tags are non-current versions that
//   `deserialize()` accepts in addition to the current version. These are usually old versions,
//   but could also include a new version that hasn't fully rolled out yet -- it will be necessary
//   to fully roll out support for parsing a new version before anyone can start generating it.
// * The serialization system automatically handles writing and reading the tag values before
//   calling the methods.
// * serialize() makes a series of calls to serializer.write*() methods to write the content of the
//   object.
// * deserialize() makes a corresponding series of calls to deserializer.read*() methods to read
//   the object. These must be the exact corresponding calls in the same order as serialize()
//   would have made them. The sequence can never change once data has been written for a given
//   tag version; the only way to change is to define a new version.
// * Both `serialize()` and `deserialize()` can take additional arguments of the form
//   `const jsg::TypeHandler<SomeType>&`, which will automatically be filled in with the
//   corresponding type handler. This is useful if the serializer wants to, say, assemble a
//   JSG_STRUCT, convert it into an actual JS object, and serialize that.
// * `deserialize()` runs while V8 reads the value, when no JavaScript can run; the Deserializer
//   makes an attempt fail the read with DataCloneError, and logs it. So `deserialize()` may read
//   values, check their types, create objects and define their properties, and unwrap a
//   JSG_STRUCT, which then reads only own properties. It must do nothing that can run
//   JavaScript: get a property that the object may lack as an own data property (a getter on its
//   prototype chain would run), assign one (a setter would run), convert an object to a primitive
//   or to JSON, call a function, or serialize a value. Work on what it read that can run
//   JavaScript goes in a callback that it gives `deserializer.afterRead()`, called once the value
//   has been read.
// * A value that `deserialize()` reads with `deserializer.readValue()` may contain instances of
//   classes implemented in JavaScript (below) that are not yet initialized: their own
//   `deserialize` runs only once the top-level value has been read. Keep such a value as it is,
//   as a JsRef. Unwrap it as a particular type, or read its properties, only if `serialize()`
//   wrote it from state that cannot contain such an instance.
//
// Classes implemented in JavaScript by the runtime itself (the per-isolate bootstrap's, see
// src/per_isolate/serialization.ts) take part through a protocol modelled on Node.js's
// js_transferable. Each part is a V8 private property, which only runtime code can name:
//
// * A cloneable class has a descriptor: an object with the own data properties `deserializeInfo`,
//   `clone` and `deserialize`. `deserializeInfo` is a string "module:Export" naming the class's
//   constructor among the exports of a loaded bootstrap module, which is how the deserializer finds
//   the class: there is no registry. Only an own data property of an ordinary object counts, as
//   an export or in a descriptor: the deserializer can't call a getter, so it rejects an accessor,
//   and it rejects any property of a workerd API object, whose interceptors could run code. The
//   deserializer cannot load a module, so it finds only classes whose modules were loaded while
//   the bootstrap ran. It finds any such class, whether or not the compatibility flags expose it,
//   so data from an untrusted source can make an instance of any class whose module is loaded.
//   `clone(instance)` returns the instance's data, any serializable value, and
//   `deserialize(instance, data)` initializes an instance from it. The class's constructor's
//   `prototype` holds the descriptor under JS_CLONEABLE_KEY. Its `clone` and `deserializeInfo`
//   are constants, neither writable nor configurable, as freezing it makes them.
// * An instance carries a mark under JS_SERIALIZE_MODE_KEY. If the instance is cloneable, the mark
//   is its class's descriptor, so the class that marked an instance decides how it is written,
//   whatever its prototype is now. Any other mark makes serializing it throw DataCloneError, whose
//   message is the mark if the mark is a string, unless the ExternalHandler serializes it
//   (trySerializeClassInstance()). An object whose prototype is Object.prototype or null is not
//   checked for the property, which keeps plain objects cheap, so it is never an instance. Nor is
//   an instance of a built-in that V8 serializes itself, such as a Map, even of a subclass: V8
//   never offers it to the Serializer. Nor is an error: makeCloneable() rejects a class that
//   inherits from Error.
//
// An instance is written as SERIALIZATION_TAG_JS_SERIALIZABLE and its `deserializeInfo`. The
// instance's `data` follows the top-level value (as in Node.js), so that it can refer back to the
// instance.
// V8 runs no JavaScript while it reads a value, so the deserializer creates each instance from its
// constructor's `prototype` without calling the constructor, marks it with the descriptor, and
// calls `deserialize`, in the order the instances were read, once the top-level value and every
// instance's `data` have been read. The data may come from an untrusted source, so `deserialize`
// validates it.
//
// A `deserializeInfo` is part of the format, which persisted data depends on.
class Serializer final: v8::ValueSerializer::Delegate {
 public:
  // "Externals" are values which can be serialized, but refer to some external resource, rather
  // than being self-contained. The way externals are supported depends on the serialization
  // context: passing externals over RPC, for example, is completely different from storing them
  // to disk.
  //
  // A `Serializer` instance may have an `ExternalHandler` which can be used when serializing
  // externals. This type has no methods, but is meant to be subclassed. A host object which
  // represents an external and is trying to serialize itself should use dynamic_cast to try to
  // downcast `ExternalHandler` to any particular handler interface it supports. If the handler
  // doesn't implement any supported subclass, then serialization is not possible, and an
  // appropriate exception should be thrown.
  class ExternalHandler {
   public:
    virtual ~ExternalHandler() noexcept(false);

    // Tries to serialize a function as an external. The default implementation throws
    // DataCloneError.
    virtual void serializeFunction(
        jsg::Lock& js, jsg::Serializer& serializer, v8::Local<v8::Function> func);

    // Tries to serialize a proxy as an external. The default implementation throws
    // DataCloneError.
    //
    // TODO(cleanup): This is a bit of a hack to support an RpcTarget that is wrapped in a Proxy.
    //   For RpcTarget specifically, this works because inheriting RpcTarget is just a marker that
    //   opts into serializing by creating a stub pointing at the object -- we can create a stub
    //   pointing at the proxy instead. For any other type, serializing a Proxy probably isn't
    //   possible, since the serialization wouldn't actually capture the Proxy logic? But I'm
    //   not 100% certain of that. If we find other use cases in the future it may turn out that
    //   they call for a different design.
    virtual void serializeProxy(
        jsg::Lock& js, jsg::Serializer& serializer, v8::Local<v8::Proxy> proxy);

    // Offers the handler an instance of a class implemented in JavaScript (an object with a
    // JS_SERIALIZE_MODE_KEY mark, whatever the mark is) to serialize as an external. Returns true
    // if the handler recognized the object and serialized it; false to fall through to the
    // object's own serialization if it is cloneable, or else DataCloneError. This is how objects
    // implemented in JavaScript (e.g. the TypeScript-implemented stream classes, which have no JSG
    // wrapper for the serializer to find) participate in external serialization: the handler
    // recognizes them by brand check. Only a marked object is offered, so a class whose instances
    // a handler takes must mark each one, as the streams do with markUncloneable().
    virtual bool trySerializeClassInstance(
        jsg::Lock& js, jsg::Serializer& serializer, v8::Local<v8::Object> object) {
      return false;
    }
  };

  struct Options {
    // When set, overrides the default wire format version with the one provided.
    kj::Maybe<uint32_t> version;
    // When set to true, the serialization header is not written to the output buffer.
    bool omitHeader = false;

    // The structured clone spec states that instances of classes are serialized as if they were
    // plain objects: their "own" properties are serialized, but the prototype is completely
    // ignored. Upon deserialization, the value is no longer class instance, it's just a plain
    // object. This is probably not useful behavior in any real use case, but that's what the spec
    // says.
    //
    // If this flag is true, we'll follow the spec. If it's false, then instances of classes
    // (i.e. objects which have a prototype which is not Object.prototype) will not be serializable
    // (they throw DataCloneError).
    //
    // TODO(someday): Perhaps we could create a framework for application-defined classes to define
    //   their own serializers. However, we would need to be extremely careful about this when
    //   deserializing data from a possibly-malicious source. Such serialization frameworks have
    //   a history of creating security bugs as people declare various classes serializable without
    //   fully thinking through what an attacker could do by sending them an instance of that class
    //   when it isn't expected. Probably, we just shouldn't support this over RPC at all. For DO
    //   storage, it could be OK since the application would only be deserializing objects it wrote
    //   itself, but it may not be worth it to support for only that use case.
    bool treatClassInstancesAsPlainObjects = true;

    // ExternalHandler, if any. Typically this would be allocated on the stack just before the
    // Serializer.
    kj::Maybe<ExternalHandler&> externalHandler;
  };

  struct Released {
    // The serialized data.
    kj::Array<kj::byte> data;

    // The allocated size of the buffer containing `data`.
    size_t dataCapacity;

    // All instances of SharedArrayBuffer seen during serialization. Pass these along to the
    // deserializer to achieve actual sharing of buffers.
    kj::Array<std::shared_ptr<v8::BackingStore>> sharedArrayBuffers;

    // All ArrayBuffers that were passed to `transfer()`.
    kj::Array<std::shared_ptr<v8::BackingStore>> transferredArrayBuffers;
  };

  explicit Serializer(Lock& js): Serializer(js, {}) {}
  explicit Serializer(Lock& js, Options options);
  inline ~Serializer() noexcept(true) {}  // noexcept(true) because Delegate's is noexcept

  KJ_DISALLOW_COPY_AND_MOVE(Serializer);

  kj::Maybe<ExternalHandler&> getExternalHandler() {
    return externalHandler;
  }

  // Write a value.
  //
  // You can call this multiple times to write multiple values, then call `readValue()` the same
  // number of times on the deserialization side.
  void write(Lock& js, const JsValue& value);

  // Implements the `transfer` option of `structuredClone()`. Pass each item in the transfer array
  // to this method before calling `write()`. This gives the Serializer permission to serialize
  // these values by detaching them (destroying the caller's handle) rather than make a copy. The
  // detached content will show up as part of `Released`, where it should then be delivered to the
  // Deserializer later.
  void transfer(Lock& js, const JsValue& value);

  Released release();

  // Whether write() has met a SharedArrayBuffer. A caller that refuses them can check this
  // before release(), which detaches the transferred ArrayBuffers.
  bool hasSharedArrayBuffers() const {
    return !sharedBackingStores.empty();
  }

  void writeRawUint32(uint32_t i) {
    ser.WriteUint32(i);
  }
  void writeRawUint64(uint64_t i) {
    ser.WriteUint64(i);
  }

  void writeRawBytes(kj::ArrayPtr<const kj::byte> bytes) {
    ser.WriteRawBytes(bytes.begin(), bytes.size());
  }

  // Write a size followed by bytes.
  void writeLengthDelimited(kj::ArrayPtr<const kj::byte> bytes) {
    writeRawUint32(bytes.size());
    writeRawBytes(bytes);
  }
  void writeLengthDelimited(kj::StringPtr text) {
    writeLengthDelimited(text.asBytes());
  }

 private:
  // A Serializer that writes to `ser`, which another delegate drives; see writeApiObject().
  struct Borrowed {};
  Serializer(Lock& js,
      v8::ValueSerializer& ser,
      Borrowed,
      EnhancedErrorSerialization enhancedErrorSerialization);
  friend v8::Maybe<bool> writeApiObject(v8::Isolate* isolate,
      v8::ValueSerializer& ser,
      v8::Local<v8::Object> object,
      EnhancedErrorSerialization enhancedErrorSerialization);

  // Writes `object`, which is not a native error other than V8's DOMException: with
  // writeDomException() if it is V8's DOMException, through its type's serializer if it is a
  // serializable workerd API object, with writeRustObject() if it is a Rust JSG resource, or else
  // throws a DataCloneError.
  void writeApiObject(Lock& js, v8::Local<v8::Object> object);

  // Writes `object`, the wrapper of the Rust JSG resource `wrappable`, through
  // Wrappable::serializeForeign(), or throws a DataCloneError if its type is not serializable.
  void writeRustObject(Lock& js, v8::Local<v8::Object> object, Wrappable& wrappable);

  // Writes V8's DOMException or QuotaExceededError as SERIALIZATION_TAG_DOM_EXCEPTION_V3 or
  // SERIALIZATION_TAG_QUOTA_EXCEEDED_ERROR.
  void writeDomException(Lock& js, v8::Local<v8::DOMException> domException);

  // Returns the JS_SERIALIZE_MODE_KEY mark of `object`, if it is an instance of a class
  // implemented in JavaScript.
  kj::Maybe<v8::Local<v8::Value>> tryGetJsSerializeMark(Lock& js, v8::Local<v8::Object> object);

  // Writes `object`, an instance of a class implemented in JavaScript with the given mark, and
  // queues its data to follow the top-level value.
  void writeJsSerializable(Lock& js, v8::Local<v8::Object> object, v8::Local<v8::Value> mark);

  // A class implemented in JavaScript, as its descriptor describes it.
  struct JsSerializableClass {
    V8Ref<v8::Object> descriptor;
    V8Ref<v8::Function> clone;
    kj::String deserializeInfo;
  };

  // Returns the class that `mark`, the mark of `object`, describes, or throws DataCloneError for
  // `object` if it describes none: with `mark` as its message, if `mark` is a string.
  JsSerializableClass& getJsSerializableClass(
      Lock& js, v8::Local<v8::Object> object, v8::Local<v8::Value> mark);

  // Throw a DataCloneError, complaining that the given object cannot be serialized. (This is
  // similar to ThrowDataCloneError() except that it formats the error message itself, and it
  // is expected to be called from KJ-ish code so it throws JsExceptionThrown rather than
  // returning.)
  [[noreturn]] void throwDataCloneErrorForObject(jsg::Lock& js, v8::Local<v8::Object> obj);

  // v8::ValueSerializer::Delegate implementation
  void ThrowDataCloneError(v8::Local<v8::String> message) override;
  bool HasCustomHostObject(v8::Isolate* isolate) override;
  v8::Maybe<bool> IsHostObject(v8::Isolate* isolate, v8::Local<v8::Object> object) override;
  v8::Maybe<bool> WriteHostObject(v8::Isolate* isolate, v8::Local<v8::Object> object) override;

  v8::Maybe<uint32_t> GetSharedArrayBufferId(
      v8::Isolate* isolate, v8::Local<v8::SharedArrayBuffer> sab) override;
  void* ReallocateBufferMemory(void* oldBuffer, size_t size, size_t* actualSize) override;

  kj::Maybe<ExternalHandler&> externalHandler;

  kj::Vector<jsg::JsRef<JsValue>> sharedArrayBuffers;
  kj::Vector<jsg::JsRef<JsValue>> arrayBuffers;
  // ArrayBuffers passed to transfer() that still need to be detached. We defer detaching until
  // release() (i.e. after write()) -- see transfer() for why.
  kj::Vector<jsg::V8Ref<v8::ArrayBuffer>> arrayBuffersToDetach;
  kj::Vector<std::shared_ptr<v8::BackingStore>> sharedBackingStores;
  kj::Vector<std::shared_ptr<v8::BackingStore>> backingStores;
  // The data of the instances of classes implemented in JavaScript written by the current
  // top-level write(), which it writes after the value.
  kj::Vector<V8Ref<v8::Value>> pendingJsSerializableData;
  // The classes that getJsSerializableClass() has found. A descriptor's properties can't change,
  // so each is read once.
  kj::Vector<JsSerializableClass> jsSerializableClasses;
  // How many calls to write() are in progress: a type's serializer calls it for nested values.
  uint writeDepth = 0;
  bool released = false;
  size_t dataCapacity = 0;
  bool treatClassInstancesAsPlainObjects;
  bool treatErrorsAsHostObjects = false;

  // The prototype of `Object`, which IsHostObject() checks objects against. Empty for a Serializer
  // that writes to another delegate's serializer.
  v8::Local<v8::Value> prototypeOfObject;

  // The JS_SERIALIZE_MODE_KEY private symbol, which IsHostObject() checks class instances for.
  // Empty for a Serializer that writes to another delegate's serializer.
  v8::Local<v8::Private> jsSerializeModeKey;

  // The actual ValueSerializer. Note that it's important to define this last because its
  // constructor will call back to the Delegate, which is this object, so we hope that this object
  // is fully initialized before that point! Empty for a Serializer that writes to another
  // delegate's serializer.
  kj::Maybe<v8::ValueSerializer> ownedSer;
  v8::ValueSerializer& ser;
};

// The callbacks that readApiObject() (below) leaves to its caller: those that the deserializers of
// the workerd API objects it reads give Deserializer::afterRead(). Each returns false if its
// callback throws, leaving the exception pending.
using AfterReadCallbacks = kj::Vector<kj::Function<bool(v8::Isolate*)>>;

// Deserializer::Options::preserveStackInErrors, as readApiObject() takes it.
WD_STRONG_BOOL(PreserveStackInErrors);

// Wraps the v8::ValueDeserializer and v8::ValueDeserializer::Delegate implementation.
// Must be allocated on the stack, and requires that a v8::HandleScope exist in
// the stack.
class Deserializer final: v8::ValueDeserializer::Delegate {
 public:
  // Exactly like Serializer::ExternalHandler, but for Deserializer.
  class ExternalHandler {
   public:
    virtual ~ExternalHandler() noexcept(false) = 0;
  };

  struct Options {
    kj::Maybe<uint32_t> version;
    bool readHeader = true;

    // If true, a deserialized error keeps the received stack. If false, the received stack is
    // dropped and the local stack is used. This applies to every DOMException, and to other
    // errors serialized with enhanced error serialization; other errors serialized without it
    // always keep the received stack.
    bool preserveStackInErrors = true;

    // ExternalHandler, if any. Typically this would be allocated on the stack just before the
    // Deserializer.
    kj::Maybe<ExternalHandler&> externalHandler;

    // Label header-error diagnostics with the runtime call site (defaults to "unknown").
    // Use a fixed label, never user-controlled data: it appears in logs and the internal exception.
    kj::Maybe<kj::StringPtr> diagnosticContext;
  };

  explicit Deserializer(Lock& js,
      kj::ArrayPtr<const kj::byte> data,
      kj::Maybe<kj::ArrayPtr<std::shared_ptr<v8::BackingStore>>> transferredArrayBuffers = kj::none,
      kj::Maybe<kj::ArrayPtr<std::shared_ptr<v8::BackingStore>>> sharedArrayBuffers = kj::none,
      kj::Maybe<Options> maybeOptions = kj::none);

  explicit Deserializer(
      Lock& js, Serializer::Released& released, kj::Maybe<Options> maybeOptions = kj::none);

  ~Deserializer() noexcept(true) {}  // noexcept(true) because Delegate's is noexcept

  KJ_DISALLOW_COPY_AND_MOVE(Deserializer);

  kj::Maybe<ExternalHandler&> getExternalHandler() {
    return externalHandler;
  }

  // Reads a value. Called from a type's `deserialize()` for a value nested in its own, it may
  // return instances of classes implemented in JavaScript that are not yet initialized (see the
  // comment on Serializer). A top-level read where the caller has disallowed JavaScript execution
  // throws DataCloneError if the value holds an object that needs JavaScript to finish: an
  // instance of a class implemented in JavaScript, or one whose deserializer calls afterRead().
  JsValue readValue(Lock& js);

  // Has `callback` called once the top-level value has been read and every instance of a class
  // implemented in JavaScript in it initialized, where JavaScript can run: for a type's
  // `deserialize()` whose work on what it read can run JavaScript, which it must not do itself (see
  // the comment on Serializer). It returns its object at once, and finishes it in the callback;
  // JavaScript that an earlier callback runs can reach the object first, so it must be consistent
  // from the start. Callbacks are called in the order they were added. If one throws, readValue()
  // throws it and the rest are not called; if the read fails first, none is. Where the caller has
  // disallowed JavaScript execution, readValue() throws DataCloneError instead. Call it only from
  // a type's `deserialize()`, never from a callback: it throws if a callback that readValue()
  // calls tries, and a Deserializer that reads for another delegate is gone by the time that
  // delegate calls them.
  void afterRead(Function<void()> callback);

  // The raw reads throw DataCloneError if the data ends too soon.
  uint32_t readRawUint32();
  uint64_t readRawUint64();

  // Returns a view directly into the original buffer for the number of bytes requested. Always
  // returns the exact amount.
  kj::ArrayPtr<const kj::byte> readRawBytes(size_t size);

  // Reads a size (readRawUint64) followed by that many bytes.
  kj::ArrayPtr<const kj::byte> readLengthDelimitedBytes();

  // Read a string and make a copy. The copy is necessary since the text is not NUL-terminated on
  // the wire. If you don't need NUL termination, read bytes and use `.asChars()`.
  kj::String readRawString(size_t size);
  kj::String readLengthDelimitedString();

  inline uint32_t getVersion() const {
    return deser.GetWireFormatVersion();
  }

 private:
  // A Deserializer that reads from `deser`, which another delegate drives; see readApiObject().
  struct Borrowed {};
  Deserializer(Lock& js,
      v8::ValueDeserializer& deser,
      AfterReadCallbacks& afterReadCallbacks,
      Borrowed,
      PreserveStackInErrors preserveStackInErrors);
  friend v8::MaybeLocal<v8::Object> readApiObject(v8::Isolate* isolate,
      v8::ValueDeserializer& deser,
      uint32_t tag,
      AfterReadCallbacks& afterReadCallbacks,
      PreserveStackInErrors preserveStackInErrors);

  // Reads the workerd API object that `tag` names through its type's deserializer.
  v8::Local<v8::Object> readApiObject(Lock& js, uint32_t tag);

  // Reads the Rust JSG resource that `tag` names through the isolate's
  // IsolateBase::DeserializeHook, or returns kj::none if it has none or the hook knows no type for
  // `tag`.
  kj::Maybe<v8::Local<v8::Object>> readRustObject(Lock& js, IsolateBase& isolateBase, uint32_t tag);

  // Reads an instance of a class implemented in JavaScript, which is created at once and
  // initialized by finishRead().
  v8::Local<v8::Object> readJsSerializable(Lock& js);

  // Reads the rest of a SERIALIZATION_TAG_DOM_EXCEPTION_V3 or a
  // SERIALIZATION_TAG_QUOTA_EXCEEDED_ERROR, as `tag` says.
  v8::Local<v8::Object> readDomException(Lock& js, uint32_t tag);

  // Reads the rest of a SERIALIZATION_TAG_DOM_EXCEPTION_V1 or a
  // SERIALIZATION_TAG_DOM_EXCEPTION_V2, as `tag` says.
  v8::Local<v8::Object> readLegacyDomException(Lock& js, uint32_t tag);

  // A class implemented in JavaScript that readJsSerializable() found.
  struct JsSerializableClass {
    kj::String deserializeInfo;
    V8Ref<v8::Object> prototype;
    V8Ref<v8::Object> descriptor;
    V8Ref<v8::Function> deserialize;
  };

  // Returns the index in jsSerializableClasses of the class that `deserializeInfo` names, or
  // throws DataCloneError if it names none.
  size_t findJsSerializableClass(Lock& js, kj::String deserializeInfo);

  // Finishes the current top-level readValue(): reads the data of the instances that
  // readJsSerializable() created, initializes them with their classes' `deserialize` functions,
  // and then calls the callbacks that afterRead() was given.
  void finishRead(Lock& js);

  void init(Lock& js,
      kj::ArrayPtr<const kj::byte> data,
      kj::Maybe<kj::ArrayPtr<std::shared_ptr<v8::BackingStore>>> transferredArrayBuffers = kj::none,
      kj::Maybe<Options> maybeOptions = kj::none);

  v8::MaybeLocal<v8::SharedArrayBuffer> GetSharedArrayBufferFromId(
      v8::Isolate* isolate, uint32_t clone_id) override;
  v8::MaybeLocal<v8::Object> ReadHostObject(v8::Isolate* isolate) override;
  // Reads the host object whose tag ReadHostObject() has read.
  v8::MaybeLocal<v8::Object> readTaggedObject(v8::Isolate* isolate, uint32_t tag);

  kj::Maybe<ExternalHandler&> externalHandler;

  size_t totalInputSize;
  // Empty for a Deserializer that reads from another delegate's deserializer.
  kj::Maybe<v8::ValueDeserializer> ownedDeser;
  v8::ValueDeserializer& deser;
  kj::Maybe<kj::ArrayPtr<std::shared_ptr<v8::BackingStore>>> sharedBackingStores;
  bool preserveStackInErrors = true;

  struct PendingJsSerializable {
    V8Ref<v8::Object> instance;
    // The instance's class in jsSerializableClasses.
    size_t classIndex;
  };
  // The instances of classes implemented in JavaScript read by the current top-level readValue(),
  // in the order they were read.
  kj::Vector<PendingJsSerializable> pendingJsSerializables;
  // The callbacks that afterRead() was given during the current top-level readValue().
  kj::Vector<Function<void()>> afterReadCallbacks;
  // For a Deserializer that reads for another delegate, the callbacks that afterRead() was given,
  // which that delegate calls.
  kj::Maybe<AfterReadCallbacks&> foreignAfterReadCallbacks;
  // How many calls to readValue() are in progress: a type's deserializer calls it for nested
  // values. A Deserializer that reads for another delegate starts at 1: that delegate reads the
  // top-level value.
  uint readDepth = 0;
  // Whether finishRead() is calling the callbacks that afterRead() was given, which must give none.
  bool callingAfterReadCallbacks = false;
  // The classes that findJsSerializableClass() has found during the current top-level
  // readValue(). No JavaScript runs while it reads, so none of them can change before it ends.
  kj::Vector<JsSerializableClass> jsSerializableClasses;
};

// For serializers implemented outside C++ JSG, which drive a v8::ValueSerializer or
// v8::ValueDeserializer with a delegate of their own but write workerd API objects in the same
// format as Serializer and Deserializer. Each returns an empty result, leaving the exception
// pending, if what it runs throws.
//
// The wrapper of a workerd API object has no internal fields, which is what V8 takes for a host
// object by default, so the delegate of such a serializer has to say that it is one:
// HasCustomHostObject() returns true and IsHostObject() checks Wrappable::tryGetWrapperTag().

// Writes `object` as Serializer's WriteHostObject() writes an object that is neither a native
// error, other than a DOMException, nor an instance of a class implemented in JavaScript, which
// the caller writes itself (SERIALIZATION_TAG_JS_SERIALIZABLE): a DOMException or a
// QuotaExceededError, and a serializable workerd API object through its type's serializer.
// `enhancedErrorSerialization` says whether the caller uses enhanced error serialization, which
// decides whether a DOMException is written with its other own properties. Values written
// within `object` go through `ser`, and so through its delegate. Throws a DataCloneError for
// anything else.
v8::Maybe<bool> writeApiObject(v8::Isolate* isolate,
    v8::ValueSerializer& ser,
    v8::Local<v8::Object> object,
    EnhancedErrorSerialization enhancedErrorSerialization);

// Reads the workerd API object that `tag` names, as Deserializer's ReadHostObject() does once it
// has read a tag other than a native error's or SERIALIZATION_TAG_JS_SERIALIZABLE, which the
// caller reads itself, with the caller's Deserializer::Options::preserveStackInErrors.
// JavaScript execution is disallowed meanwhile: an attempt to run it throws DataCloneError, as it
// does under Deserializer. Adds to `afterReadCallbacks` the callbacks that the type's deserializer
// gives Deserializer::afterRead(), which the caller calls, in order, once it has read the whole
// value and initialized its own instances of classes implemented in JavaScript.
v8::MaybeLocal<v8::Object> readApiObject(v8::Isolate* isolate,
    v8::ValueDeserializer& deser,
    uint32_t tag,
    AfterReadCallbacks& afterReadCallbacks,
    PreserveStackInErrors preserveStackInErrors);

// Calls `read`, which reads the host object that `tag` names for a v8::ValueDeserializer delegate,
// so that an attempt to run JavaScript fails the read with DataCloneError, as it does under
// Deserializer and readApiObject(): for a delegate outside C++ JSG to read its own host objects
// with. `read` returns none if it fails, with the exception pending, and throws no C++ exception.
v8::MaybeLocal<v8::Object> readHostObjectWithoutJs(
    v8::Isolate* isolate, uint32_t tag, kj::FunctionParam<v8::MaybeLocal<v8::Object>()> read);

// Reads a value nested in the host object that readHostObjectWithoutJs() is reading, as its `read`
// must. V8 fills a Map or a Set by calling builtins, which the scope that readHostObjectWithoutJs()
// opens refuses, so the value is read under the scope that V8's own read opens instead, which
// lets V8 call only those builtins.
v8::MaybeLocal<v8::Value> readValueInHostObject(v8::Isolate* isolate, v8::ValueDeserializer& deser);

// Returns the exports of the bootstrap module named `specifier` in the current context if it has
// been loaded (see BootstrapModules), or kj::none, as Deserializer finds them to look up a class
// implemented in JavaScript. Runs no JavaScript.
kj::Maybe<v8::Local<v8::Value>> tryGetBootstrapExports(
    v8::Isolate* isolate, kj::StringPtr specifier);

// Creates the DOMException named DataCloneError with `message` that Serializer's
// ThrowDataCloneError() throws.
v8::MaybeLocal<v8::Value> newDataCloneError(v8::Isolate* isolate, v8::Local<v8::String> message);

// Intended for use with v8::ValueSerializer data released into a kj::Array.
class SerializedBufferDisposer: public kj::ArrayDisposer {
 protected:
  void disposeImpl(void* firstElement,
      size_t elementSize,
      size_t elementCount,
      size_t capacity,
      void (*destroyElement)(void*)) const override;
};
constexpr SerializedBufferDisposer SERIALIZED_BUFFER_DISPOSER;

JsValue structuredClone(Lock& js, const JsValue& value, kj::ArrayPtr<JsValue> transfer = nullptr);

}  // namespace workerd::jsg
