// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "ffi.h"

#include <workerd/jsg/dom-exception.h>
#include <workerd/jsg/jsg.h>
#include <workerd/jsg/setup.h>
#include <workerd/jsg/util.h>
#include <workerd/jsg/wrappable.h>
#include <workerd/rust/jsg/ffi-inl.h>
#include <workerd/rust/jsg/lib.rs.h>
#include <workerd/rust/jsg/v8.rs.h>
#include <workerd/util/sentry.h>

#include <kj-rs/convert.h>

#include <kj/common.h>
#include <kj/map.h>
#include <kj/mutex.h>
#include <kj/string.h>

#include <cmath>
#include <limits>
#include <memory>

#if KJ_HAS_COMPILER_FEATURE(address_sanitizer) || defined(__SANITIZE_ADDRESS__)
#include <sanitizer/lsan_interface.h>
#endif

using namespace kj_rs;

namespace workerd::rust::jsg {

#define DEFINE_TYPED_ARRAY_NEW(name, v8_type, elem_type)                                           \
  Local local_new_##name(Isolate* isolate, const elem_type* data, size_t length) {                 \
    auto backingStore = v8::ArrayBuffer::NewBackingStore(isolate, length * sizeof(elem_type));     \
    /* A zero-length backing store has a null Data(), which memcpy must not receive. */            \
    if (length > 0) {                                                                              \
      memcpy(backingStore->Data(), data, length * sizeof(elem_type));                              \
    }                                                                                              \
    auto arrayBuffer = v8::ArrayBuffer::New(isolate, std::move(backingStore));                     \
    return to_ffi(v8::v8_type::New(arrayBuffer, 0, length));                                       \
  }

// The memory that `view` covers. V8 reads a view's offset and length from the V8 heap and does
// not always check them against the buffer, so a view that does not lie within its buffer is
// empty here, as it is for jsg::JsBufferSource.
static kj::ArrayPtr<uint8_t> viewBytes(
    v8::Local<v8::ArrayBufferView> view, bool* isShared = nullptr) {
  auto byteLength = view->ByteLength();
  if (byteLength == 0) {
    if (isShared != nullptr) *isShared = false;
    return nullptr;
  }
  auto byteOffset = view->ByteOffset();
  auto buffer = view->GetBuffer();
  auto bufferLength = buffer->ByteLength();
  if (byteOffset > bufferLength || byteLength > bufferLength - byteOffset) {
    if (isShared != nullptr) *isShared = false;
    return nullptr;
  }
  if (isShared != nullptr) *isShared = buffer->IsSharedArrayBuffer();
  return kj::arrayPtr(static_cast<uint8_t*>(buffer->Data()) + byteOffset, byteLength);
}

// Copies `src` into the spare capacity of `out`, which is empty, and returns how many bytes it
// copied, which the caller sets as `out`'s length. A zero-length backing store has a null Data(),
// which memcpy must not receive.
static size_t copyInto(kj::ArrayPtr<const uint8_t> src, ::rust::Vec<uint8_t>& out) {
  out.reserve(src.size());
  if (src.size() > 0) {
    memcpy(out.data(), src.begin(), src.size());
  }
  return src.size();
}

#define DEFINE_TYPED_ARRAY_GET(name, v8_type, elem_type)                                           \
  elem_type local_##name##_get(const Local& array, size_t index) {                                 \
    auto bytes = viewBytes(local_as_ref_from_ffi<v8::v8_type>(array));                             \
    KJ_REQUIRE(index < bytes.size() / sizeof(elem_type), "index out of bounds");                   \
    return reinterpret_cast<elem_type*>(bytes.begin())[index];                                     \
  }

// BackingStore — the size_t handle is the address of a heap-allocated
// std::shared_ptr<v8::BackingStore> allocated with `new`.

// The longest UTF-8 input that NewFromUtf8 accepts. kMaxLength counts UTF-16 code units, and a
// string never has more of those than it has UTF-8 bytes, so a UTF-8 input of at most this many
// bytes always fits.
static constexpr size_t MAX_UTF8_STRING_SIZE = static_cast<size_t>(v8::String::kMaxLength);

// Creates a V8 string from UTF-8. Returns an empty handle, with no JavaScript exception pending,
// if the input is longer than MAX_UTF8_STRING_SIZE, as NewFromUtf8 itself does. The length is
// checked here so that a length above INT_MAX never reaches NewFromUtf8's int parameter, where a
// negative value means "NUL-terminated". Never throws, and never fails for a shorter input, so
// each caller decides what an overlong string means.
static v8::MaybeLocal<v8::String> newUtf8String(
    v8::Isolate* isolate, kj::ArrayPtr<const char> utf8, v8::NewStringType type) {
  if (utf8.size() > MAX_UTF8_STRING_SIZE) return {};
  return v8::String::NewFromUtf8(isolate, utf8.begin(), type, static_cast<int>(utf8.size()));
}

// Copies a V8 string into a Rust one. Lone surrogates become U+FFFD (rust::String::lossy), since
// a rust::String must be valid UTF-8. Throws a KJ exception if the allocation fails.
//
// The view's characters are in the V8 sandbox, where another thread can rewrite them while
// rust::String measures them and then converts them into a buffer of the measured size. So the
// two-byte path copies them out first. rust::String::latin1 copies its own input.
static ::rust::String toRustString(v8::Isolate* isolate, v8::Local<v8::String> str) {
  v8::String::ValueView view(isolate, str);
  if (view.is_one_byte()) {
    return ::rust::String::latin1(reinterpret_cast<const char*>(view.data8()), view.length());
  }
  auto utf16 = kj::heapArray(reinterpret_cast<const char16_t*>(view.data16()), view.length());
  return ::rust::String::lossy(utf16.begin(), utf16.size());
}

// Creates an interned V8 string from a Rust identifier name (rust::String or rust::Str). An
// overlong name throws. The property shims, which take a key from arbitrary Rust text, are
// declared fallible in v8.rs for that reason. The names a resource template interns come from
// Rust source and are far shorter.
template <typename Name>
static v8::Local<v8::String> makeInternedStr(v8::Isolate* isolate, const Name& name) {
  KJ_REQUIRE(name.size() <= MAX_UTF8_STRING_SIZE, "name exceeds V8's string length limit", name);
  return newUtf8String(
      isolate, kj::arrayPtr(name.data(), name.size()), v8::NewStringType::kInternalized)
      .ToLocalChecked();
}

// Rust's WrappableRc::new() allows alignments up to 16.
static_assert(__STDCPP_DEFAULT_NEW_ALIGNMENT__ >= 16);

// Wrappable implementation - calls into Rust via CXX bridge
kj::Rc<Wrappable> Wrappable::allocate(size_t size, size_t align, uintptr_t& storage) {
  // Larger alignments would need the aligned forms of operator new and delete.
  KJ_REQUIRE(align <= __STDCPP_DEFAULT_NEW_ALIGNMENT__ && (align & (align - 1)) == 0,
      "unsupported alignment of a Rust object", align);
  size_t offset = (sizeof(Wrappable) + align - 1) & ~(align - 1);
  auto* wrappable = new (Extra{offset - sizeof(Wrappable) + size}) Wrappable();
  storage = reinterpret_cast<uintptr_t>(wrappable) + offset;
  // A Refcounted object starts with one reference.
  return kj::Rc<Wrappable>::reown(wrappable);
}

Wrappable::~Wrappable() {
  // A resource is a JavaScript heap object, so as for a C++ JSG object
  // (workerd::jsg::Wrappable::maybeDeferDestruction()), a KJ I/O object it holds other than
  // through an IoOwn aborts the process when the resource is destroyed: by a release under the
  // lock or queued for it, by GC, or at isolate teardown. An IoOwn's destructor allows it.
  kj::DisallowAsyncDestructorsScope disallow(
      "JavaScript heap objects must not contain KJ I/O objects without a IoOwn"_kj);
  wrappable_invoke_drop(*this);
}

void Wrappable::jsgVisitForGc(::workerd::jsg::GcVisitor& visitor) {
  auto ffi_visitor = to_ffi(&visitor);
  wrappable_invoke_trace(*this, &ffi_visitor);
}

kj::StringPtr Wrappable::jsgGetMemoryName() const {
  // memory_name() on the Rust side returns a &'static str backed by a
  // compile-time c"..." literal, so the pointer is valid for the process
  // lifetime. Construct kj::StringPtr directly from data+size — no copy,
  // no allocation, no caching needed.
  auto name = wrappable_invoke_get_name(*this);
  return kj::StringPtr(name.data(), name.size());
}

size_t Wrappable::jsgGetMemorySelfSize() const {
  return sizeof(Wrappable) + wrappable_invoke_get_memory_self_size(*this);
}

void Wrappable::jsgGetMemoryInfo(::workerd::jsg::MemoryTracker& tracker) const {
  ::workerd::jsg::Wrappable::jsgGetMemoryInfo(tracker);
  wrappable_invoke_get_memory_info(*this, tracker);
}

kj::Vector<v8::Global<v8::FunctionTemplate>> pinResourceTemplatesIntoSnapshot(
    v8::Isolate* isolate) {
  auto& isolateBase = ::workerd::jsg::IsolateBase::from(isolate);
  KJ_REQUIRE(isolateBase.isPreparingSnapshot());
  kj::Vector<v8::Global<v8::FunctionTemplate>> handles;
  auto* realm = realm_from_isolate(isolate);
  if (realm == nullptr) return handles;
  v8::HandleScope scope(isolate);
  auto& records = isolateBase.mutableSnapshotArtifact().rustResourceTemplates;
  for (auto& entry: realm_take_resource_templates(*realm)) {
    auto handle = global_from_ffi<v8::FunctionTemplate>(kj::mv(entry.handle));
    records.add(::workerd::jsg::SnapshotArtifact::RustResourceTemplate{
      .typeIdLo = entry.type_id_lo,
      .typeIdHi = entry.type_id_hi,
      .index = isolateBase.pinIntoIsolateSnapshot(handle.Get(isolate)),
    });
    handles.add(kj::mv(handle));
  }
  return handles;
}

void restoreResourceTemplatesFromSnapshot(v8::Isolate* isolate) {
  auto& isolateBase = ::workerd::jsg::IsolateBase::from(isolate);
  if (!isolateBase.isStartingFromSnapshot()) return;
  auto& records = isolateBase.finalizedSnapshotArtifact().rustResourceTemplates;
  if (records.size() == 0) return;
  v8::HandleScope scope(isolate);
  ::rust::Vec<ResourceTemplate> templates;
  templates.reserve(records.size());
  for (auto& record: records) {
    v8::Local<v8::FunctionTemplate> functionTemplate;
    KJ_REQUIRE(isolate->GetDataFromSnapshotOnce<v8::FunctionTemplate>(record.index)
                   .ToLocal(&functionTemplate),
        "START_FROM_SNAPSHOT: Rust resource template missing from snapshot", record.index);
    templates.push_back(ResourceTemplate{
      .type_id_lo = record.typeIdLo,
      .type_id_hi = record.typeIdHi,
      .handle = to_ffi(v8::Global<v8::FunctionTemplate>(isolate, functionTemplate)),
    });
  }
  auto* realm = realm_from_isolate(isolate);
  KJ_REQUIRE(realm != nullptr, "START_FROM_SNAPSHOT: no Rust Realm to restore templates into");
  realm_restore_resource_templates(*realm, kj::mv(templates));
}

kj::Maybe<kj::Own<::workerd::jsg::Wrappable>> Wrappable::snapshotClone() const {
  size_t copy = 0;
  if (!wrappable_invoke_snapshot_clone(*this, copy)) return kj::none;
  // Rust passes the copy's Wrappable with its only kj::Rc reference, and no strong reference.
  return kj::Own<::workerd::jsg::Wrappable>(
      kj::Rc<Wrappable>::reown(reinterpret_cast<Wrappable*>(copy)).toOwn());
}

kj::Array<const ::workerd::jsg::Wrappable*> Wrappable::snapshotReferences() const {
  auto references = wrappable_invoke_snapshot_references(*this);
  return KJ_MAP(reference, references) -> const ::workerd::jsg::Wrappable* {
    return reinterpret_cast<const Wrappable*>(reference);
  };
}

v8::Maybe<bool> Wrappable::serializeForeign(v8::Isolate* isolate, v8::ValueSerializer& ser) {
  v8::HandleScope scope(isolate);
  switch (wrappable_invoke_serialize(*this, isolate, ser)) {
    case SerializeOutcome::NotSerializable:
      return v8::Just(false);
    case SerializeOutcome::Written:
      return v8::Just(true);
    case SerializeOutcome::Threw:
      return v8::Nothing<bool>();
  }
  KJ_UNREACHABLE;
}

void Wrappable::snapshotRelink(kj::ArrayPtr<::workerd::jsg::Wrappable* const> restored) {
  auto* isolate = v8::Isolate::GetCurrent();
  v8::HandleScope scope(isolate);
  // Every reference snapshotReferences() returned was to a Rust resource, so each restored one
  // is too; Rust checks its type.
  auto wrappables = KJ_MAP(target, restored) -> size_t {
    return reinterpret_cast<size_t>(static_cast<Wrappable*>(target));
  };
  wrappable_invoke_snapshot_relink(
      *this, isolate, ::rust::Slice<const size_t>(wrappables.begin(), wrappables.size()));
}

// Local<T>
Global local_to_global(Isolate* isolate, Local value) {
  v8::Global<v8::Value> global(isolate, local_from_ffi<v8::Value>(kj::mv(value)));
  return to_ffi(kj::mv(global));
}

Local local_new_number(Isolate* isolate, double value) {
  v8::Local<v8::Number> val = v8::Number::New(isolate, value);
  return to_ffi(kj::mv(val));
}

Local local_new_boolean(Isolate* isolate, bool value) {
  v8::Local<v8::Boolean> val = v8::Boolean::New(isolate, value);
  return to_ffi(kj::mv(val));
}

Local local_new_object(Isolate* isolate) {
  v8::Local<v8::Object> object = v8::Object::New(isolate);
  return to_ffi(kj::mv(object));
}

Local local_new_object_with_null_prototype(Isolate* isolate) {
  v8::Local<v8::Object> object = v8::Object::New(isolate, v8::Null(isolate), nullptr, nullptr, 0);
  return to_ffi(kj::mv(object));
}

Local local_new_null(Isolate* isolate) {
  v8::Local<v8::Primitive> null = v8::Null(isolate);
  return to_ffi(kj::mv(null));
}

Local local_new_undefined(Isolate* isolate) {
  v8::Local<v8::Primitive> undefined = v8::Undefined(isolate);
  return to_ffi(kj::mv(undefined));
}

bool local_eq(const Local& lhs, const Local& rhs) {
  return local_as_ref_from_ffi<v8::Value>(lhs) == local_as_ref_from_ffi<v8::Value>(rhs);
}

bool local_is_compatible_with_isolate(Isolate* isolate, const Local& value) {
  return local_as_ref_from_ffi<v8::Data>(value)->IsCompatibleWithIsolate(isolate);
}

bool local_is_string(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsString();
}

bool local_is_boolean(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsBoolean();
}

bool local_is_number(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsNumber();
}

bool local_is_int32(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsInt32();
}

bool local_is_uint32(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsUint32();
}

bool local_is_null(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsNull();
}

bool local_is_undefined(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsUndefined();
}

bool local_is_null_or_undefined(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsNullOrUndefined();
}

bool local_is_object(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsObject();
}

bool local_is_native_error(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsNativeError();
}

bool local_is_array(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsArray();
}

bool local_is_uint8_array(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsUint8Array();
}

bool local_is_uint16_array(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsUint16Array();
}

bool local_is_uint32_array(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsUint32Array();
}

bool local_is_int8_array(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsInt8Array();
}

bool local_is_int16_array(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsInt16Array();
}

bool local_is_int32_array(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsInt32Array();
}

bool local_is_float32_array(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsFloat32Array();
}

bool local_is_float64_array(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsFloat64Array();
}

bool local_is_bigint64_array(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsBigInt64Array();
}

bool local_is_biguint64_array(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsBigUint64Array();
}

bool local_is_float16_array(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsFloat16Array();
}

bool local_is_uint8clamped_array(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsUint8ClampedArray();
}

bool local_is_typed_array(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsTypedArray();
}

bool local_is_array_buffer(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsArrayBuffer();
}

bool local_is_array_buffer_view(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsArrayBufferView();
}

bool local_is_function(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsFunction();
}

bool local_is_async_function(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsAsyncFunction();
}

bool local_is_promise(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsPromise();
}

bool local_is_symbol(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsSymbol();
}

bool local_is_name(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsName();
}

bool local_is_big_int(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsBigInt();
}

bool local_is_date(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsDate();
}

bool local_is_wasm_module_object(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsWasmModuleObject();
}

bool local_is_shared_array_buffer(const Local& val) {
  return local_as_ref_from_ffi<v8::Value>(val)->IsSharedArrayBuffer();
}

::rust::String local_type_of(Isolate* isolate, const Local& val) {
  auto v8Val = local_as_ref_from_ffi<v8::Value>(val);
  v8::Local<v8::String> typeStr = v8Val->TypeOf(isolate);
  // No exceptionPending() check: TypeOf takes no context, and `typeStr` is a string, which
  // Utf8Value's ToString returns as it is, before it prepares to run JavaScript.
  v8::String::Utf8Value utf8(isolate, typeStr);
  return ::rust::String(*utf8, utf8.length());
}

bool local_value_int32_value(Isolate* isolate, Local value, int32_t& result) {
  if (exceptionPending(isolate)) return false;
  return local_from_ffi<v8::Value>(kj::mv(value))
      ->Int32Value(isolate->GetCurrentContext())
      .To(&result);
}

bool local_value_uint32_value(Isolate* isolate, Local value, uint32_t& result) {
  if (exceptionPending(isolate)) return false;
  return local_from_ffi<v8::Value>(kj::mv(value))
      ->Uint32Value(isolate->GetCurrentContext())
      .To(&result);
}

bool local_value_integer_value(Isolate* isolate, Local value, int64_t& result) {
  if (exceptionPending(isolate)) return false;
  return local_from_ffi<v8::Value>(kj::mv(value))
      ->IntegerValue(isolate->GetCurrentContext())
      .To(&result);
}

MaybeLocal local_value_to_string(Isolate* isolate, Local value) {
  if (exceptionPending(isolate)) return maybe_local_to_ffi(v8::MaybeLocal<v8::Value>());
  auto v8Value = local_from_ffi<v8::Value>(kj::mv(value));
  if (v8Value->IsString()) {
    return maybe_local_to_ffi(v8::MaybeLocal<v8::String>(v8Value.As<v8::String>()));
  }
  return maybe_local_to_ffi(v8Value->ToString(isolate->GetCurrentContext()));
}

MaybeLocal local_value_to_object(Isolate* isolate, const Local& value) {
  if (exceptionPending(isolate)) return maybe_local_to_ffi(v8::MaybeLocal<v8::Object>());
  return maybe_local_to_ffi(
      local_as_ref_from_ffi<v8::Value>(value)->ToObject(isolate->GetCurrentContext()));
}

MaybeLocal local_to_detail_string(Isolate* isolate, const Local& val) {
  if (exceptionPending(isolate)) return maybe_local_to_ffi(v8::MaybeLocal<v8::Value>());
  return maybe_local_to_ffi(
      ::workerd::jsg::toDetailString(isolate, local_as_ref_from_ffi<v8::Value>(val)));
}

// Utf8Value
Utf8Value utf8_value_new(Isolate* isolate, Local value) {
  if (exceptionPending(isolate)) return Utf8Value{0};
  // Converted here rather than by Utf8Value, which would catch and discard what `toString`
  // throws. Utf8Value then copies a string, which runs no JavaScript.
  v8::Local<v8::String> str;
  if (!local_from_ffi<v8::Value>(kj::mv(value))
           ->ToString(isolate->GetCurrentContext())
           .ToLocal(&str)) {
    return Utf8Value{0};
  }
  return Utf8Value{reinterpret_cast<size_t>(new v8::String::Utf8Value(isolate, str))};
}

void utf8_value_drop(Utf8Value value) {
  delete reinterpret_cast<v8::String::Utf8Value*>(value.ptr);
}

size_t utf8_value_length(const Utf8Value& value) {
  return reinterpret_cast<const v8::String::Utf8Value*>(value.ptr)->length();
}

const uint8_t* utf8_value_data(const Utf8Value& value) {
  return reinterpret_cast<const uint8_t*>(
      **reinterpret_cast<const v8::String::Utf8Value*>(value.ptr));
}

// Local<String>
Local local_string_empty(Isolate* isolate) {
  return to_ffi(v8::String::Empty(isolate));
}

int32_t local_string_length(const Local& value) {
  return local_as_ref_from_ffi<v8::String>(value)->Length();
}

bool local_string_is_one_byte(const Local& value) {
  // Note: IsOneByte() reflects V8's internal string representation, not the logical
  // content. A string containing only Latin-1 characters may still return false if V8
  // stores it as two-byte (e.g. after concatenation), i.e. false negatives are possible.
  // Use ContainsOnlyOneByte() for a content-based check, keeping in mind that it scans
  // the entire string.
  return local_as_ref_from_ffi<v8::String>(value)->IsOneByte();
}

bool local_string_contains_only_one_byte(const Local& value) {
  return local_as_ref_from_ffi<v8::String>(value)->ContainsOnlyOneByte();
}

size_t local_string_utf8_length(Isolate* isolate, const Local& value) {
  return local_as_ref_from_ffi<v8::String>(value)->Utf8Length(isolate);
}

void local_string_write_v2(Isolate* isolate,
    const Local& value,
    uint32_t offset,
    uint32_t length,
    uint16_t* buffer,
    int32_t flags) {
  local_as_ref_from_ffi<v8::String>(value)->Write(isolate, offset, length, buffer, flags);
}

void local_string_write_one_byte_v2(Isolate* isolate,
    const Local& value,
    uint32_t offset,
    uint32_t length,
    uint8_t* buffer,
    int32_t flags) {
  local_as_ref_from_ffi<v8::String>(value)->WriteOneByte(isolate, offset, length, buffer, flags);
}

void local_string_value_view(Isolate* isolate,
    const Local& value,
    size_t data,
    ::rust::Fn<void(size_t, size_t, uint32_t, bool)> callback) {
  v8::String::ValueView view(isolate, local_as_ref_from_ffi<v8::String>(value));
  auto characters = view.is_one_byte() ? reinterpret_cast<size_t>(view.data8())
                                       : reinterpret_cast<size_t>(view.data16());
  callback(data, characters, view.length(), view.is_one_byte());
}

size_t local_string_write_utf8_v2(
    Isolate* isolate, const Local& value, uint8_t* buffer, size_t capacity, int32_t flags) {
  return local_as_ref_from_ffi<v8::String>(value)->WriteUtf8(
      isolate, reinterpret_cast<char*>(buffer), capacity, flags);
}

bool local_string_equals(const Local& value, const Local& other) {
  return local_as_ref_from_ffi<v8::String>(value)->StringEquals(
      local_as_ref_from_ffi<v8::String>(other));
}

bool local_string_is_flat(const Local& value) {
  return local_as_ref_from_ffi<v8::String>(value)->IsFlat();
}

MaybeLocal local_string_concat(Isolate* isolate, Local left, Local right) {
  // `Concat` returns an empty handle when the result would be too long.
  return maybe_local_to_ffi(v8::MaybeLocal<v8::String>(v8::String::Concat(isolate,
      local_from_ffi<v8::String>(kj::mv(left)), local_from_ffi<v8::String>(kj::mv(right)))));
}

Local local_string_internalize(Isolate* isolate, const Local& value) {
  return to_ffi(local_as_ref_from_ffi<v8::String>(value)->InternalizeString(isolate));
}

MaybeLocal local_string_new_from_utf8(
    Isolate* isolate, const uint8_t* data, int32_t length, bool internalized) {
  auto type = internalized ? v8::NewStringType::kInternalized : v8::NewStringType::kNormal;
  return maybe_local_to_ffi(
      v8::String::NewFromUtf8(isolate, reinterpret_cast<const char*>(data), type, length));
}

MaybeLocal local_string_new_from_one_byte(
    Isolate* isolate, const uint8_t* data, int32_t length, bool internalized) {
  auto type = internalized ? v8::NewStringType::kInternalized : v8::NewStringType::kNormal;
  return maybe_local_to_ffi(v8::String::NewFromOneByte(isolate, data, type, length));
}

MaybeLocal local_string_new_from_two_byte(
    Isolate* isolate, const uint16_t* data, int32_t length, bool internalized) {
  auto type = internalized ? v8::NewStringType::kInternalized : v8::NewStringType::kNormal;
  return maybe_local_to_ffi(v8::String::NewFromTwoByte(isolate, data, type, length));
}

// Local<Name>
int32_t local_name_get_identity_hash(const Local& value) {
  return local_as_ref_from_ffi<v8::Name>(value)->GetIdentityHash();
}

// Local<Symbol>
Local local_symbol_new(Isolate* isolate) {
  return to_ffi(v8::Symbol::New(isolate));
}

Local local_symbol_new_with_description(Isolate* isolate, Local description) {
  return to_ffi(v8::Symbol::New(isolate, local_from_ffi<v8::String>(kj::mv(description))));
}

MaybeLocal local_symbol_description(Isolate* isolate, const Local& value) {
  auto sym = local_as_ref_from_ffi<v8::Symbol>(value);
  v8::Local<v8::Value> desc = sym->Description(isolate);
  if (desc->IsUndefined()) {
    return maybe_local_to_ffi(v8::MaybeLocal<v8::String>());
  }
  // Description is always a String when present.
  return maybe_local_to_ffi(v8::MaybeLocal<v8::String>(desc.As<v8::String>()));
}

// Local<Boolean>
bool local_boolean_value(const Local& value) {
  return local_as_ref_from_ffi<v8::Boolean>(value)->Value();
}

// Local<Number>
double local_number_value(const Local& value) {
  return local_as_ref_from_ffi<v8::Number>(value)->Value();
}

// Local<Integer>
Local integer_new(Isolate* isolate, int32_t value) {
  return to_ffi(v8::Integer::New(isolate, value));
}

Local integer_new_from_unsigned(Isolate* isolate, uint32_t value) {
  return to_ffi(v8::Integer::NewFromUnsigned(isolate, value));
}

int64_t local_integer_value(const Local& value) {
  return local_as_ref_from_ffi<v8::Integer>(value)->Value();
}

int32_t local_int32_value(const Local& value) {
  return local_as_ref_from_ffi<v8::Int32>(value)->Value();
}

uint32_t local_uint32_value(const Local& value) {
  return local_as_ref_from_ffi<v8::Uint32>(value)->Value();
}

// Local<BigInt>
Local big_int_new(Isolate* isolate, int64_t value) {
  return to_ffi(v8::BigInt::New(isolate, value));
}

Local big_int_new_from_unsigned(Isolate* isolate, uint64_t value) {
  return to_ffi(v8::BigInt::NewFromUnsigned(isolate, value));
}

int64_t local_big_int_int64_value(const Local& value, bool& lossless) {
  return local_as_ref_from_ffi<v8::BigInt>(value)->Int64Value(&lossless);
}

uint64_t local_big_int_uint64_value(const Local& value, bool& lossless) {
  return local_as_ref_from_ffi<v8::BigInt>(value)->Uint64Value(&lossless);
}

// Local<Date>
// Empty, with the exception pending, if creating the object throws.
MaybeLocal date_new(Isolate* isolate, double time) {
  if (exceptionPending(isolate)) return maybe_local_to_ffi(v8::MaybeLocal<v8::Value>());
  return maybe_local_to_ffi(v8::Date::New(isolate->GetCurrentContext(), time));
}

double local_date_value_of(const Local& value) {
  return local_as_ref_from_ffi<v8::Date>(value)->ValueOf();
}

// Local<Function>
MaybeLocal local_function_call(
    Isolate* isolate, const Local& function, const Local& recv, ::rust::Slice<const Local> args) {
  if (exceptionPending(isolate)) return maybe_local_to_ffi(v8::MaybeLocal<v8::Value>());
  auto context = isolate->GetCurrentContext();
  auto fn = local_as_ref_from_ffi<v8::Function>(function);
  auto receiver = local_as_ref_from_ffi<v8::Value>(recv);
  // A Local has the layout of a v8::Local (see ffi-inl.h), so the arguments pass as they are,
  // without a copy. V8 takes them as non-const but only reads them.
  KJ_REQUIRE(args.size() <= INT_MAX, "too many arguments for a JavaScript call", args.size());
  auto* v8Args = const_cast<v8::Local<v8::Value>*>(
      args.empty() ? nullptr : &local_as_ref_from_ffi<v8::Value>(args[0]));

  // No TryCatch: what the function throws stays pending and propagates once the Rust caller
  // returns to JavaScript, as with C++ JSG. V8 then still reports it where it was thrown, and
  // predicts whether JavaScript catches it (which DevTools' "pause on uncaught exceptions" uses)
  // by walking the whole stack.
  return maybe_local_to_ffi(fn->Call(context, receiver, static_cast<int>(args.size()), v8Args));
}

static_assert(static_cast<int>(ConstructorBehavior::Throw) ==
    static_cast<int>(v8::ConstructorBehavior::kThrow));
static_assert(static_cast<int>(ConstructorBehavior::Allow) ==
    static_cast<int>(v8::ConstructorBehavior::kAllow));

MaybeLocal function_new(
    Isolate* isolate, size_t callback, const Local& data, ConstructorBehavior behavior) {
  if (exceptionPending(isolate)) return maybe_local_to_ffi(v8::MaybeLocal<v8::Value>());
  // The callback ends up in the heap as the function's C++ callback; a startup snapshot can only
  // serialize it if it is in the isolate's external-reference table.
  workerd::jsg::isolateRegisterExternalReference(isolate, static_cast<intptr_t>(callback));
  return maybe_local_to_ffi(v8::Function::New(isolate->GetCurrentContext(),
      reinterpret_cast<v8::FunctionCallback>(reinterpret_cast<void*>(callback)),
      local_as_ref_from_ffi<v8::Value>(data), 0, static_cast<v8::ConstructorBehavior>(behavior)));
}

MaybeLocal function_compile(Isolate* isolate,
    const Local& source,
    const Local& resourceName,
    ::rust::Slice<const Local> params) {
  if (exceptionPending(isolate)) return maybe_local_to_ffi(v8::MaybeLocal<v8::Function>());
  v8::ScriptOrigin origin(local_as_ref_from_ffi<v8::String>(resourceName));
  v8::ScriptCompiler::Source compileSource(local_as_ref_from_ffi<v8::String>(source), origin);
  v8::LocalVector<v8::String> paramNames(isolate, params.size());
  for (size_t i = 0; i < params.size(); i++) {
    paramNames[i] = local_as_ref_from_ffi<v8::String>(params[i]);
  }
  return maybe_local_to_ffi(v8::ScriptCompiler::CompileFunction(isolate->GetCurrentContext(),
      &compileSource, paramNames.size(), paramNames.data(), 0, nullptr));
}

void local_function_set_name(const Local& function, const Local& name) {
  local_as_ref_from_ffi<v8::Function>(function)->SetName(local_as_ref_from_ffi<v8::String>(name));
}

// Local<Script>
MaybeLocal script_compile(Isolate* isolate, const Local& source, const Local& resourceName) {
  if (exceptionPending(isolate)) return maybe_local_to_ffi(v8::MaybeLocal<v8::Script>());
  v8::ScriptOrigin origin(local_as_ref_from_ffi<v8::String>(resourceName));
  v8::ScriptCompiler::Source compileSource(local_as_ref_from_ffi<v8::String>(source), origin);
  return maybe_local_to_ffi(
      v8::ScriptCompiler::Compile(isolate->GetCurrentContext(), &compileSource));
}

MaybeLocal local_script_run(Isolate* isolate, const Local& script) {
  if (exceptionPending(isolate)) return maybe_local_to_ffi(v8::MaybeLocal<v8::Value>());
  return maybe_local_to_ffi(
      local_as_ref_from_ffi<v8::Script>(script)->Run(isolate->GetCurrentContext()));
}

// Local<Object>
Global dictionary_template_new(Isolate* isolate, ::rust::Slice<const ::rust::Str> keys) {
  kj::Vector<std::string_view> names(keys.size());
  for (auto key: keys) {
    names.add(std::string_view(key.data(), key.size()));
  }
  auto tmpl = v8::DictionaryTemplate::New(
      isolate, std::span<const std::string_view>(names.begin(), names.size()));
  return to_ffi(v8::Global<v8::DictionaryTemplate>(isolate, tmpl));
}

MaybeLocal dictionary_template_new_instance(
    Isolate* isolate, const Global& tmpl, ::rust::Slice<MaybeLocal> values) {
  // V8 doesn't allow creating the object while an exception or a termination is pending (a debug
  // check fails).
  if (exceptionPending(isolate)) return maybe_local_to_ffi(v8::MaybeLocal<v8::Object>());
  // The values are an array in the caller's stack frame, which has the layout of
  // `v8::MaybeLocal` (asserted in ffi-inl.h), so they are passed on without being copied.
  auto v8Values =
      std::span(reinterpret_cast<v8::MaybeLocal<v8::Value>*>(values.data()), values.size());
  auto object = global_as_ref_from_ffi<v8::DictionaryTemplate>(tmpl).Get(isolate)->NewInstance(
      isolate->GetCurrentContext(), v8Values);
  return maybe_local_to_ffi(v8::MaybeLocal<v8::Object>(object));
}

MaybeLocal object_new_with_data_properties(Isolate* isolate,
    ::rust::Slice<const uint8_t> keys,
    ::rust::Slice<const size_t> keyEnds,
    ::rust::Slice<const Local> values) {
  KJ_REQUIRE(keyEnds.size() == values.size());
  if (exceptionPending(isolate)) return maybe_local_to_ffi(v8::MaybeLocal<v8::Object>());
  auto context = isolate->GetCurrentContext();
  auto object = v8::Object::New(isolate);
  auto bytes = kj::arrayPtr(reinterpret_cast<const char*>(keys.data()), keys.size());
  size_t start = 0;
  for (size_t i = 0; i < keyEnds.size(); i++) {
    KJ_REQUIRE(start <= keyEnds[i] && keyEnds[i] <= bytes.size());
    // UTF-8, decoded as C++ JSG decodes a kj::String: invalid bytes become U+FFFD.
    auto key = bytes.slice(start, keyEnds[i]);
    start = keyEnds[i];
    // Unlike Set(), CreateDataProperty() doesn't look up the prototype chain, so no setter runs,
    // and on an ordinary object no Proxy trap runs either: nothing here runs JavaScript, so it
    // can't throw.
    KJ_REQUIRE(key.size() <= MAX_UTF8_STRING_SIZE, "name exceeds V8's string length limit");
    auto name = newUtf8String(isolate, key, v8::NewStringType::kInternalized).ToLocalChecked();
    auto defined =
        object->CreateDataProperty(context, name, local_as_ref_from_ffi<v8::Value>(values[i]));
    KJ_ASSERT(defined.FromMaybe(false), "defining a property of a new object failed", key);
  }
  return maybe_local_to_ffi(v8::MaybeLocal<v8::Object>(object));
}

// No TryCatch in the shims below that run JavaScript: what it throws stays pending, as in
// local_function_call().

bool local_object_set_property(Isolate* isolate, Local& object, ::rust::Str key, Local value) {
  if (exceptionPending(isolate)) return false;
  auto v8_obj = local_as_ref_from_ffi<v8::Object>(object);
  auto context = isolate->GetCurrentContext();
  auto v8_key = makeInternedStr(isolate, key);
  return v8_obj->Set(context, v8_key, local_from_ffi<v8::Value>(kj::mv(value))).IsJust();
}

bool local_object_set_read_only_property(
    Isolate* isolate, Local& object, ::rust::Str key, Local value) {
  if (exceptionPending(isolate)) return false;
  auto v8_obj = local_as_ref_from_ffi<v8::Object>(object);
  auto context = isolate->GetCurrentContext();
  auto v8_key = makeInternedStr(isolate, key);
  return v8_obj
      ->DefineOwnProperty(context, v8_key, local_from_ffi<v8::Value>(kj::mv(value)),
          static_cast<v8::PropertyAttribute>(v8::ReadOnly | v8::DontDelete))
      .IsJust();
}

bool local_object_set_property_by_global_name(
    Isolate* isolate, const Local& object, const Global& name, Local value) {
  if (exceptionPending(isolate)) return false;
  auto v8_obj = local_as_ref_from_ffi<v8::Object>(object);
  auto context = isolate->GetCurrentContext();
  return v8_obj
      ->Set(context, global_as_ref_from_ffi<v8::Name>(name).Get(isolate),
          local_from_ffi<v8::Value>(kj::mv(value)))
      .IsJust();
}

kj::Maybe<bool> local_object_set_prototype(Isolate* isolate, const Local& object, Local prototype) {
  if (exceptionPending(isolate)) return kj::none;
  if (local_as_ref_from_ffi<v8::Object>(object)
          ->SetPrototype(isolate->GetCurrentContext(), local_from_ffi<v8::Value>(kj::mv(prototype)))
          .IsJust()) {
    return true;
  }
  // V8 reports a refused change as Nothing without an exception, and swallows a Proxy trap's
  // exception, so Nothing with no exception pending means the object refused the change.
  if (exceptionPending(isolate)) return kj::none;
  return false;
}

bool local_object_has_property(Isolate* isolate, const Local& object, ::rust::Str key, bool& has) {
  if (exceptionPending(isolate)) return false;
  auto v8_obj = local_as_ref_from_ffi<v8::Object>(object);
  auto context = isolate->GetCurrentContext();
  auto v8_key = makeInternedStr(isolate, key);
  return v8_obj->Has(context, v8_key).To(&has);
}

MaybeLocal local_object_get_property(Isolate* isolate, const Local& object, ::rust::Str key) {
  if (exceptionPending(isolate)) return maybe_local_to_ffi(v8::MaybeLocal<v8::Value>());
  auto v8_obj = local_as_ref_from_ffi<v8::Object>(object);
  auto context = isolate->GetCurrentContext();
  auto v8_key = makeInternedStr(isolate, key);
  return maybe_local_to_ffi(v8_obj->Get(context, v8_key));
}

MaybeLocal local_object_get_property_by_name(
    Isolate* isolate, const Local& object, const Local& name) {
  if (exceptionPending(isolate)) return maybe_local_to_ffi(v8::MaybeLocal<v8::Value>());
  auto v8_obj = local_as_ref_from_ffi<v8::Object>(object);
  auto context = isolate->GetCurrentContext();
  return maybe_local_to_ffi(v8_obj->Get(context, local_as_ref_from_ffi<v8::Name>(name)));
}

MaybeLocal local_object_get_property_by_global_name(
    Isolate* isolate, const Local& object, const Global& name) {
  if (exceptionPending(isolate)) return maybe_local_to_ffi(v8::MaybeLocal<v8::Value>());
  auto v8_obj = local_as_ref_from_ffi<v8::Object>(object);
  auto context = isolate->GetCurrentContext();
  return maybe_local_to_ffi(
      v8_obj->Get(context, global_as_ref_from_ffi<v8::Name>(name).Get(isolate)));
}

// Moves the names in `maybeArray`, the result of listing an object's property names, into
// `names`. Returns false, with `names` empty and the exception left pending, if listing threw.
static bool namesToFfi(v8::Local<v8::Context> context,
    v8::MaybeLocal<v8::Array> maybeArray,
    ::rust::Vec<Local>& names) {
  v8::Local<v8::Array> array;
  if (!maybeArray.ToLocal(&array)) return false;
  names.reserve(array->Length());
  for (uint32_t i = 0; i < array->Length(); i++) {
    // The elements are the array's own, so reading them runs no JavaScript.
    v8::Local<v8::Value> name;
    if (!array->Get(context, i).ToLocal(&name)) {
      names.clear();
      return false;
    }
    names.push_back(to_ffi(kj::mv(name)));
  }
  return true;
}

bool local_object_get_own_property_names(
    Isolate* isolate, const Local& object, ::rust::Vec<Local>& names) {
  if (exceptionPending(isolate)) return false;
  auto v8_obj = local_as_ref_from_ffi<v8::Object>(object);
  auto context = isolate->GetCurrentContext();
  // The filter of GetOwnPropertyNames(context), with the names as strings.
  return namesToFfi(context,
      v8_obj->GetOwnPropertyNames(context,
          static_cast<v8::PropertyFilter>(v8::ONLY_ENUMERABLE | v8::SKIP_SYMBOLS),
          v8::KeyConversionMode::kConvertToString),
      names);
}

bool local_object_get_property_names_with_prototypes(
    Isolate* isolate, const Local& object, ::rust::Vec<Local>& names) {
  if (exceptionPending(isolate)) return false;
  auto v8_obj = local_as_ref_from_ffi<v8::Object>(object);
  auto context = isolate->GetCurrentContext();
  return namesToFfi(context,
      v8_obj->GetPropertyNames(context, v8::KeyCollectionMode::kIncludePrototypes,
          static_cast<v8::PropertyFilter>(v8::ALL_PROPERTIES | v8::SKIP_SYMBOLS),
          v8::IndexFilter::kSkipIndices, v8::KeyConversionMode::kConvertToString),
      names);
}

bool local_object_get_own_non_index_property_names(
    Isolate* isolate, const Local& object, ::rust::Vec<Local>& names) {
  if (exceptionPending(isolate)) return false;
  auto v8_obj = local_as_ref_from_ffi<v8::Object>(object);
  auto context = isolate->GetCurrentContext();
  // As jsg::JsObject::getPropertyNames(OWN_ONLY, SKIP_SYMBOLS, SKIP_INDICES), with the names as
  // strings.
  return namesToFfi(context,
      v8_obj->GetPropertyNames(context, v8::KeyCollectionMode::kOwnOnly,
          static_cast<v8::PropertyFilter>(v8::ALL_PROPERTIES | v8::SKIP_SYMBOLS),
          v8::IndexFilter::kSkipIndices, v8::KeyConversionMode::kConvertToString),
      names);
}

// Local<Promise>
static_assert(static_cast<uint8_t>(PromiseState::Pending) == v8::Promise::kPending);
static_assert(static_cast<uint8_t>(PromiseState::Fulfilled) == v8::Promise::kFulfilled);
static_assert(static_cast<uint8_t>(PromiseState::Rejected) == v8::Promise::kRejected);

PromiseState local_promise_state(const Local& promise) {
  return static_cast<PromiseState>(local_as_ref_from_ffi<v8::Promise>(promise)->State());
}

Local local_promise_result(const Local& promise) {
  return to_ffi(local_as_ref_from_ffi<v8::Promise>(promise)->Result());
}

void local_promise_mark_as_handled(const Local& promise) {
  local_as_ref_from_ffi<v8::Promise>(promise)->MarkAsHandled();
}

bool local_promise_has_handler(const Local& promise) {
  return local_as_ref_from_ffi<v8::Promise>(promise)->HasHandler();
}

MaybeLocal local_promise_then_or_catch(
    Isolate* isolate, const Local& promise, const Local& on_fulfilled, const Local& on_rejected) {
  if (exceptionPending(isolate)) return maybe_local_to_ffi(v8::MaybeLocal<v8::Value>());
  return maybe_local_to_ffi(local_as_ref_from_ffi<v8::Promise>(promise)->Then(
      isolate->GetCurrentContext(), local_as_ref_from_ffi<v8::Function>(on_fulfilled),
      local_as_ref_from_ffi<v8::Function>(on_rejected)));
}

MaybeLocal local_promise_then_callback(
    Isolate* isolate, const Local& promise, size_t callback, const Local& data) {
  if (exceptionPending(isolate)) return maybe_local_to_ffi(v8::MaybeLocal<v8::Value>());
  auto context = isolate->GetCurrentContext();
  v8::Local<v8::Function> function;
  if (!v8::Function::New(context,
          reinterpret_cast<v8::FunctionCallback>(reinterpret_cast<void*>(callback)),
          local_as_ref_from_ffi<v8::Value>(data), 0, v8::ConstructorBehavior::kThrow)
           .ToLocal(&function)) {
    return maybe_local_to_ffi(v8::MaybeLocal<v8::Value>());
  }
  return maybe_local_to_ffi(local_as_ref_from_ffi<v8::Promise>(promise)->Then(context, function));
}

// Local<PromiseResolver>
MaybeLocal promise_resolver_new(Isolate* isolate) {
  if (exceptionPending(isolate)) return maybe_local_to_ffi(v8::MaybeLocal<v8::Value>());
  return maybe_local_to_ffi(v8::Promise::Resolver::New(isolate->GetCurrentContext()));
}

Local local_promise_resolver_promise(const Local& resolver) {
  return to_ffi(local_as_ref_from_ffi<v8::Promise::Resolver>(resolver)->GetPromise());
}

bool local_promise_resolver_resolve(Isolate* isolate, const Local& resolver, const Local& value) {
  if (exceptionPending(isolate)) return false;
  return local_as_ref_from_ffi<v8::Promise::Resolver>(resolver)
      ->Resolve(isolate->GetCurrentContext(), local_as_ref_from_ffi<v8::Value>(value))
      .IsJust();
}

bool local_promise_resolver_reject(Isolate* isolate, const Local& resolver, const Local& reason) {
  if (exceptionPending(isolate)) return false;
  return local_as_ref_from_ffi<v8::Promise::Resolver>(resolver)
      ->Reject(isolate->GetCurrentContext(), local_as_ref_from_ffi<v8::Value>(reason))
      .IsJust();
}

MaybeLocal promise_resolved(Isolate* isolate, const Local& value) {
  if (exceptionPending(isolate)) return maybe_local_to_ffi(v8::MaybeLocal<v8::Value>());
  auto context = isolate->GetCurrentContext();
  v8::Local<v8::Promise::Resolver> resolver;
  if (!v8::Promise::Resolver::New(context).ToLocal(&resolver) ||
      resolver->Resolve(context, local_as_ref_from_ffi<v8::Value>(value)).IsNothing()) {
    return maybe_local_to_ffi(v8::MaybeLocal<v8::Value>());
  }
  return maybe_local_to_ffi(v8::MaybeLocal<v8::Promise>(resolver->GetPromise()));
}

// Local<Array>
uint32_t local_array_length(const Local& array) {
  return local_as_ref_from_ffi<v8::Array>(array)->Length();
}

Local array_new_with_elements(Isolate* isolate, ::rust::Slice<const Local> elements) {
  v8::LocalVector<v8::Value> v8Elements(isolate, elements.size());
  for (size_t i = 0; i < elements.size(); i++) {
    v8Elements[i] = local_as_ref_from_ffi<v8::Value>(elements[i]);
  }
  // Stores the elements directly, without Set(), so no setter on Array.prototype runs.
  return to_ffi(v8::Array::New(isolate, v8Elements.data(), v8Elements.size()));
}

bool local_array_set(Isolate* isolate, Local& array, uint32_t index, Local value) {
  if (exceptionPending(isolate)) return false;
  auto context = isolate->GetCurrentContext();
  auto v8Array = local_as_ref_from_ffi<v8::Array>(array);
  return v8Array->Set(context, index, local_from_ffi<v8::Value>(kj::mv(value))).IsJust();
}

MaybeLocal local_array_get(Isolate* isolate, const Local& array, uint32_t index) {
  if (exceptionPending(isolate)) return maybe_local_to_ffi(v8::MaybeLocal<v8::Value>());
  auto context = isolate->GetCurrentContext();
  return maybe_local_to_ffi(local_as_ref_from_ffi<v8::Array>(array)->Get(context, index));
}

// Local<ArrayBuffer>
Local local_new_array_buffer(Isolate* isolate, const uint8_t* data, size_t length) {
  // The copy below fills the store, so V8 needn't zero it first.
  auto backingStore = v8::ArrayBuffer::NewBackingStore(
      isolate, length, v8::BackingStoreInitializationMode::kUninitialized);
  if (length > 0) {
    memcpy(backingStore->Data(), data, length);
  }
  return to_ffi(v8::ArrayBuffer::New(isolate, std::move(backingStore)));
}

// "empty" means zero-initialized with no source data to copy from, as opposed to
// local_new_array_buffer which copies caller-supplied bytes into the buffer.
Local local_new_array_buffer_empty(Isolate* isolate, size_t byte_length) {
  return to_ffi(v8::ArrayBuffer::New(isolate, byte_length));
}

MaybeLocal array_buffer_new_with_mode(
    Isolate* isolate, size_t byte_length, BackingStoreInitializationMode mode) {
  return maybe_local_to_ffi(v8::ArrayBuffer::MaybeNew(
      isolate, byte_length, static_cast<v8::BackingStoreInitializationMode>(mode)));
}

Local array_buffer_from_backing_store(Isolate* isolate, size_t ptr) {
  return to_ffi(
      v8::ArrayBuffer::New(isolate, *reinterpret_cast<std::shared_ptr<v8::BackingStore>*>(ptr)));
}

Local array_buffer_over_backing_store_range(
    Isolate* isolate, size_t ptr, size_t offset, size_t length) {
  auto& store = *reinterpret_cast<std::shared_ptr<v8::BackingStore>*>(ptr);
  auto storeLength = store->ByteLength();
  offset = kj::min(offset, storeLength);
  length = kj::min(length, storeLength - offset);
  // As ArrayBufferWrapper::wrap(kj::Array<byte>) does: an empty array is a new empty buffer, memory
  // in the sandbox is shared by the new buffer, which keeps the store alive, and memory outside it
  // is copied in. Immutable memory is copied too, since the new buffer is mutable and V8 relies on
  // immutable memory not changing.
  if (length == 0) {
    return to_ffi(v8::ArrayBuffer::New(isolate, 0));
  }
  auto begin = static_cast<uint8_t*>(store->Data()) + offset;
  // A resizable buffer can decommit memory it shrinks past, so its bytes are copied too; a
  // growable SharedArrayBuffer only grows, so it is shared.
  if (store->IsImmutable() || (store->IsResizableByUserJavaScript() && !store->IsShared()) ||
      !isolate->GetGroup().SandboxContains(begin)) {
    return local_new_array_buffer(isolate, begin, length);
  }
  auto owner = new std::shared_ptr<v8::BackingStore>(store);
  auto backing = v8::ArrayBuffer::NewBackingStore(begin, length, [](void*, size_t, void* owner) {
    delete static_cast<std::shared_ptr<v8::BackingStore>*>(owner);
  }, owner);
  return to_ffi(v8::ArrayBuffer::New(isolate, std::move(backing)));
}

size_t local_array_buffer_byte_length(const Local& buffer) {
  return local_as_ref_from_ffi<v8::ArrayBuffer>(buffer)->ByteLength();
}

uint8_t* local_array_buffer_data(const Local& buffer) {
  return static_cast<uint8_t*>(local_as_ref_from_ffi<v8::ArrayBuffer>(buffer)->Data());
}

uintptr_t local_array_buffer_contents(const Local& buffer, size_t& byteLength) {
  auto buf = local_as_ref_from_ffi<v8::ArrayBuffer>(buffer);
  byteLength = buf->ByteLength();
  return byteLength == 0 ? 0 : reinterpret_cast<uintptr_t>(buf->Data());
}

size_t local_array_buffer_get_backing_store(const Local& buffer) {
  return reinterpret_cast<size_t>(new std::shared_ptr<v8::BackingStore>(
      local_as_ref_from_ffi<v8::ArrayBuffer>(buffer)->GetBackingStore()));
}

size_t local_array_buffer_copy_to(const Local& buffer, ::rust::Vec<uint8_t>& out) {
  auto buf = local_as_ref_from_ffi<v8::ArrayBuffer>(buffer);
  return copyInto(kj::arrayPtr(static_cast<const uint8_t*>(buf->Data()), buf->ByteLength()), out);
}

// Local<SharedArrayBuffer>
size_t local_shared_array_buffer_get_backing_store(const Local& buffer) {
  return reinterpret_cast<size_t>(new std::shared_ptr<v8::BackingStore>(
      local_as_ref_from_ffi<v8::SharedArrayBuffer>(buffer)->GetBackingStore()));
}

size_t local_shared_array_buffer_byte_length(const Local& buffer) {
  return local_as_ref_from_ffi<v8::SharedArrayBuffer>(buffer)->ByteLength();
}

size_t local_shared_array_buffer_copy_to(const Local& buffer, ::rust::Vec<uint8_t>& out) {
  auto buf = local_as_ref_from_ffi<v8::SharedArrayBuffer>(buffer);
  return copyInto(kj::arrayPtr(static_cast<const uint8_t*>(buf->Data()), buf->ByteLength()), out);
}

// Local<WasmModuleObject>
kj::Own<CompiledWasmModule> local_wasm_module_object_get_compiled_module(const Local& module) {
  return kj::heap(local_as_ref_from_ffi<v8::WasmModuleObject>(module)->GetCompiledModule());
}

static_assert(v8::WasmModuleObject::CompileOptions::Builtins::kJsString == 1,
    "WasmBuiltins::JS_STRING in v8.rs");

MaybeLocal wasm_module_object_compile(Isolate* isolate,
    ::rust::Slice<const uint8_t> bytes,
    uint32_t builtins,
    ::rust::Str importedStringConstantsModule,
    ::rust::Str sourceUrl) {
  // Compile() takes no context, but throws a WebAssembly.CompileError, so it is not entered while
  // something else is pending.
  if (exceptionPending(isolate)) return maybe_local_to_ffi(v8::MaybeLocal<v8::WasmModuleObject>());
  // As jsg::Lock::requireWasmObjectAllowed() does: V8 does not ask the embedder here.
  if (::workerd::jsg::IsolateBase::from(isolate).refuseWasmInZygote()) {
    isolate->ThrowException(v8::Exception::Error(v8::String::NewFromUtf8Literal(isolate,
        "A WebAssembly object cannot be created while a startup snapshot is being prepared.")));
    return maybe_local_to_ffi(v8::MaybeLocal<v8::WasmModuleObject>());
  }
  v8::WasmModuleObject::CompileOptions options;
  options.builtins = static_cast<int>(builtins);
  // V8 reads the module name as a C string.
  kj::String stringConstantsModule;
  if (importedStringConstantsModule.size() > 0) {
    stringConstantsModule = kj::str(kj::ArrayPtr<const char>(
        importedStringConstantsModule.data(), importedStringConstantsModule.size()));
    options.imported_string_constants_module = stringConstantsModule.cStr();
  }
  options.source_url = std::string_view(sourceUrl.data(), sourceUrl.size());
  return maybe_local_to_ffi(v8::WasmModuleObject::Compile(
      isolate, std::span<const uint8_t>(bytes.data(), bytes.size()), options));
}

// CompiledWasmModule
const uint8_t* compiled_wasm_module_get_wire_bytes(
    const CompiledWasmModule& module, size_t& length) {
  // GetWireBytesRef() is not const, but only reads the bytes, atomically, and V8 never replaces
  // them once the module object exists.
  auto bytes = const_cast<CompiledWasmModule&>(module).GetWireBytesRef();
  length = bytes.size();
  return bytes.data();
}

// Local<ArrayBufferView>
size_t local_array_buffer_view_byte_offset(const Local& view) {
  return local_as_ref_from_ffi<v8::ArrayBufferView>(view)->ByteOffset();
}

size_t local_array_buffer_view_byte_length(const Local& view) {
  return local_as_ref_from_ffi<v8::ArrayBufferView>(view)->ByteLength();
}

uint8_t* local_array_buffer_view_buffer_data(const Local& view) {
  return static_cast<uint8_t*>(
      local_as_ref_from_ffi<v8::ArrayBufferView>(view)->GetBuffer()->Data());
}

uintptr_t local_array_buffer_view_data(const Local& view, size_t& byte_length, bool& is_shared) {
  auto bytes = viewBytes(local_as_ref_from_ffi<v8::ArrayBufferView>(view), &is_shared);
  byte_length = bytes.size();
  return reinterpret_cast<uintptr_t>(bytes.begin());
}

size_t local_array_buffer_view_copy_to(const Local& view, ::rust::Vec<uint8_t>& out) {
  return copyInto(viewBytes(local_as_ref_from_ffi<v8::ArrayBufferView>(view)), out);
}

Local local_array_buffer_view_get_buffer(Isolate* isolate, const Local& view) {
  return to_ffi(local_as_ref_from_ffi<v8::ArrayBufferView>(view)->GetBuffer());
}

size_t local_array_buffer_view_element_size(const Local& view) {
  auto& v8Val = local_as_ref_from_ffi<v8::Value>(view);
  if (v8Val->IsUint8Array() || v8Val->IsInt8Array() || v8Val->IsUint8ClampedArray()) return 1;
  if (v8Val->IsUint16Array() || v8Val->IsInt16Array()) return 2;
  if (v8Val->IsUint32Array() || v8Val->IsInt32Array() || v8Val->IsFloat32Array()) return 4;
  if (v8Val->IsFloat64Array() || v8Val->IsBigInt64Array() || v8Val->IsBigUint64Array()) return 8;
  return 0;  // DataView — no fixed element size
}

bool local_array_buffer_view_is_integer_type(const Local& view) {
  auto& v8Val = local_as_ref_from_ffi<v8::Value>(view);
  // Float32Array, Float64Array, and DataView are not integer types.
  return v8Val->IsTypedArray() && !v8Val->IsFloat32Array() && !v8Val->IsFloat64Array();
}

// BackingStore
size_t backing_store_new_resizable(size_t byte_length, size_t max_byte_length) {
  return reinterpret_cast<size_t>(new std::shared_ptr<v8::BackingStore>(
      v8::ArrayBuffer::NewResizableBackingStore(byte_length, max_byte_length)));
}

void backing_store_drop(size_t ptr) {
  delete reinterpret_cast<std::shared_ptr<v8::BackingStore>*>(ptr);
}

uint8_t* backing_store_data(size_t ptr) {
  return static_cast<uint8_t*>(
      reinterpret_cast<std::shared_ptr<v8::BackingStore>*>(ptr)->get()->Data());
}

size_t backing_store_byte_length(size_t ptr) {
  return reinterpret_cast<std::shared_ptr<v8::BackingStore>*>(ptr)->get()->ByteLength();
}

size_t backing_store_max_byte_length(size_t ptr) {
  return reinterpret_cast<std::shared_ptr<v8::BackingStore>*>(ptr)->get()->MaxByteLength();
}

bool backing_store_is_shared(size_t ptr) {
  return reinterpret_cast<std::shared_ptr<v8::BackingStore>*>(ptr)->get()->IsShared();
}

bool backing_store_is_resizable_by_user_javascript(size_t ptr) {
  return reinterpret_cast<std::shared_ptr<v8::BackingStore>*>(ptr)
      ->get()
      ->IsResizableByUserJavaScript();
}

size_t backing_store_copy_to(size_t ptr, size_t offset, size_t length, ::rust::Vec<uint8_t>& out) {
  auto& store = **reinterpret_cast<std::shared_ptr<v8::BackingStore>*>(ptr);
  auto storeLength = store.ByteLength();
  if (offset > storeLength) return 0;
  length = kj::min(length, storeLength - offset);
  return copyInto(kj::arrayPtr(static_cast<const uint8_t*>(store.Data()) + offset, length), out);
}

// ArrayBuffer detach/detachable/was-detached
bool local_array_buffer_detach(Isolate* isolate, const Local& buffer) {
  // Detach() runs no JavaScript, but enters V8 with the current context, which V8 does not allow
  // while an exception or a termination is pending.
  if (exceptionPending(isolate)) return false;
  auto arrayBuffer = local_as_ref_from_ffi<v8::ArrayBuffer>(buffer);
  // V8 aborts on a buffer it can't detach, so throw C++ detachInPlace()'s TypeError instead.
  if (arrayBuffer->IsImmutable()) {
    isolate->ThrowException(v8::Exception::TypeError(
        v8::String::NewFromUtf8Literal(isolate, "ArrayBuffer is immutable")));
    return false;
  }
  if (!arrayBuffer->IsDetachable()) {
    isolate->ThrowException(v8::Exception::TypeError(
        v8::String::NewFromUtf8Literal(isolate, "ArrayBuffer is not detachable")));
    return false;
  }
  // V8 throws, and returns nothing, when the buffer's detach key does not match.
  return arrayBuffer->Detach(v8::Local<v8::Value>()).IsJust();
}

bool local_array_buffer_was_detached(const Local& buffer) {
  return local_as_ref_from_ffi<v8::ArrayBuffer>(buffer)->WasDetached();
}

bool local_array_buffer_is_resizable_by_user_javascript(const Local& buffer) {
  return local_as_ref_from_ffi<v8::ArrayBuffer>(buffer)->IsResizableByUserJavaScript();
}

bool local_array_buffer_is_immutable(const Local& buffer) {
  return local_as_ref_from_ffi<v8::ArrayBuffer>(buffer)->IsImmutable();
}

bool local_array_buffer_is_detachable(const Local& buffer) {
  return local_as_ref_from_ffi<v8::ArrayBuffer>(buffer)->IsDetachable();
}

// ArrayBuffer is_shared (value-level check)
bool local_array_buffer_is_shared(const Local& value) {
  return local_as_ref_from_ffi<v8::Value>(value)->IsSharedArrayBuffer();
}

// TypedArray creation functions
DEFINE_TYPED_ARRAY_NEW(uint8_array, Uint8Array, uint8_t)
DEFINE_TYPED_ARRAY_NEW(uint16_array, Uint16Array, uint16_t)
DEFINE_TYPED_ARRAY_NEW(uint32_array, Uint32Array, uint32_t)
DEFINE_TYPED_ARRAY_NEW(int8_array, Int8Array, int8_t)
DEFINE_TYPED_ARRAY_NEW(int16_array, Int16Array, int16_t)
DEFINE_TYPED_ARRAY_NEW(int32_array, Int32Array, int32_t)
DEFINE_TYPED_ARRAY_NEW(float32_array, Float32Array, float)
DEFINE_TYPED_ARRAY_NEW(float64_array, Float64Array, double)
DEFINE_TYPED_ARRAY_NEW(bigint64_array, BigInt64Array, int64_t)
DEFINE_TYPED_ARRAY_NEW(biguint64_array, BigUint64Array, uint64_t)

// Wrappers
MaybeLocal wrappable_get_wrapper(Isolate* isolate, Wrappable& wrappable, bool& wrappedElsewhere) {
  // Checked first, also while an exception is pending: the caller must then leak its reference
  // rather than release it, which would need the other isolate's lock. Reading the wrapper's
  // isolate enters nothing in V8.
  wrappedElsewhere = wrappable.hasWrapper() && wrappable.getIsolate() != isolate;
  if (wrappedElsewhere || exceptionPending(isolate)) {
    return MaybeLocal{.ptr = 0};
  }
  KJ_IF_SOME(handle, wrappable.tryGetHandle(isolate)) {
    return maybe_local_to_ffi(v8::MaybeLocal<v8::Value>(handle));
  }
  return MaybeLocal{.ptr = 0};
}

MaybeLocal wrap_resource(Isolate* isolate, Wrappable& wrappable, const Global& tmpl) {
  if (exceptionPending(isolate)) {
    return MaybeLocal{.ptr = 0};
  }

  auto& global_tmpl = global_as_ref_from_ffi<v8::FunctionTemplate>(tmpl);
  auto local_tmpl = v8::Local<v8::FunctionTemplate>::New(isolate, global_tmpl);
  v8::Local<v8::Object> object;
  if (!local_tmpl->InstanceTemplate()->NewInstance(isolate->GetCurrentContext()).ToLocal(&object)) {
    // Leave the exception pending; see `call_into_js()`.
    return MaybeLocal{.ptr = 0};
  }

  // attachWrapper sets up the CppgcShim and the TracedReference. The Rust resource tag on the
  // object's CppHeap pointer is what marks it as a Rust resource for tryUnwrapRustWrappable().
  wrappable.attachWrapper(isolate, object, true,
      static_cast<v8::CppHeapPointerTag>(::workerd::jsg::kRustResourceWrappableTag));

  return maybe_local_to_ffi(v8::MaybeLocal<v8::Value>(object));
}

void wrappable_attach_wrapper(kj::Rc<Wrappable> wrappable, FunctionCallbackInfo& args) {
  auto* isolate = args.GetIsolate();
  auto object = args.This();

  // Only the new object of a construct call, which wraps nothing yet, takes a Wrappable. An object
  // that wraps one keeps it alive through its one CppHeap pointer, and the callbacks running on
  // the object borrow from it, so it is never replaced.
  KJ_REQUIRE(args.IsConstructCall(), "a resource is attached to `this` only in a construct call");
  KJ_REQUIRE(object->IsApiWrapper(), "`this` was not made from a resource's instance template");
  KJ_REQUIRE(::workerd::jsg::Wrappable::unwrapFromShimAnyType(isolate, object) == nullptr,
      "`this` already wraps a resource");

  // attachWrapper sets up the CppgcShim and the TracedReference. The Rust resource tag on the
  // object's CppHeap pointer is what marks it as a Rust resource for tryUnwrapRustWrappable().
  wrappable->attachWrapper(isolate, object, true,
      static_cast<v8::CppHeapPointerTag>(::workerd::jsg::kRustResourceWrappableTag));
}

MaybeLocal wrappable_attach_opaque_wrapper(Isolate* isolate, kj::Rc<Wrappable> wrappable) {
  if (exceptionPending(isolate)) return MaybeLocal{.ptr = 0};
  // Like the data of the functions C++ JSG wraps (FunctionWrapper::wrap() in jsg/function.h), and
  // the values wrapOpaque() carries through promises.
  return maybe_local_to_ffi(v8::MaybeLocal<v8::Value>(
      wrappable->attachOpaqueWrapper(isolate->GetCurrentContext(), /*needsGcTracing=*/true)));
}

namespace {
// The Rust Wrappable that `wrappable` is, if it is one. C++ JSG has opaque wrappers of its own,
// so the type is checked, as ::workerd::jsg::downcastWrappable() does.
kj::Maybe<kj::Rc<Wrappable>> asRustWrappable(::workerd::jsg::Wrappable& wrappable) {
  const auto& actualType = typeid(wrappable);
  if (&actualType == &typeid(Wrappable) || actualType == typeid(Wrappable)) {
    return kj::downcast<Wrappable>(wrappable).toRc();
  }
  return kj::none;
}
}  // namespace

kj::Maybe<kj::Rc<Wrappable>> wrappable_try_unwrap_opaque(Isolate* isolate, const Local& value) {
  KJ_IF_SOME(wrappable,
      ::workerd::jsg::Wrappable::tryUnwrapOpaque(
          isolate, local_as_ref_from_ffi<v8::Value>(value))) {
    return asRustWrappable(wrappable);
  }
  return kj::none;
}

// Unwrappers

bool unwrap_string(Isolate* isolate, Local value, ::rust::String& result) {
  if (exceptionPending(isolate)) return false;
  auto v8Value = local_from_ffi<v8::Value>(kj::mv(value));
  // Fast path: a string primitive needs no coercion and can't throw. (String wrapper objects are
  // not IsString.)
  v8::Local<v8::String> v8Str;
  if (v8Value->IsString()) {
    v8Str = v8Value.As<v8::String>();
  } else if (!v8Value->ToString(isolate->GetCurrentContext()).ToLocal(&v8Str)) {
    return false;
  }
  result = toRustString(isolate, v8Str);
  return true;
}

bool unwrap_string_wtf8(
    Isolate* isolate, Local value, ::rust::Vec<uint8_t>& result, size_t& written) {
  // V8 writes from the start of the buffer, over any bytes already there.
  KJ_REQUIRE(result.empty());
  if (exceptionPending(isolate)) return false;
  auto v8Value = local_from_ffi<v8::Value>(kj::mv(value));
  v8::Local<v8::String> v8Str;
  if (v8Value->IsString()) {
    v8Str = v8Value.As<v8::String>();
  } else if (!v8Value->ToString(isolate->GetCurrentContext()).ToLocal(&v8Str)) {
    return false;
  }
  // As C++ JSG's JsString::toString() does: without kReplaceInvalidUtf8, V8 writes each lone
  // surrogate as its three WTF-8 bytes. V8 writes at most the capacity it is given. One byte
  // more is reserved, so that a caller can append a NUL, as kj::String has, without growing it.
  auto capacity = v8Str->Utf8Length(isolate);
  result.reserve(capacity + 1);
  written = v8Str->WriteUtf8(isolate, reinterpret_cast<char*>(result.data()), capacity);
  return true;
}

bool unwrap_boolean(Isolate* isolate, Local value) {
  return local_from_ffi<v8::Value>(kj::mv(value))->ToBoolean(isolate)->Value();
}

bool unwrap_number(Isolate* isolate, Local value, double& result) {
  if (exceptionPending(isolate)) return false;
  auto v8Value = local_from_ffi<v8::Value>(kj::mv(value));
  // Fast path: a number primitive needs no coercion and can't throw.
  if (v8Value->IsNumber()) {
    result = v8Value.As<v8::Number>()->Value();
    return true;
  }
  return v8Value->NumberValue(isolate->GetCurrentContext()).To(&result);
}

namespace {
// The Rust Wrappable that `v8_val` is the wrapper of, or kj::none for any other value: the
// wrappers of Rust resources, and nothing else, have kRustResourceWrappableTag. Creates no
// handles, so fast callbacks can use it without a HandleScope.
kj::Maybe<Wrappable&> tryUnwrapRustWrappable(Isolate* isolate, v8::Local<v8::Value> v8_val) {
  // Non-object values (numbers, strings, booleans, etc.) are never wrapped resources.
  if (!v8_val->IsObject()) return kj::none;
  KJ_IF_SOME(wrappable,
      ::workerd::jsg::Wrappable::tryUnwrapFromShimWithTag(
          isolate, v8_val.As<v8::Object>(), ::workerd::jsg::kRustResourceWrappableTag)) {
    return static_cast<Wrappable&>(wrappable);
  }
  return kj::none;
}
}  // namespace

kj::Maybe<kj::Rc<Wrappable>> unwrap_resource(Isolate* isolate, Local value) {
  KJ_IF_SOME(wrappable, tryUnwrapRustWrappable(isolate, local_from_ffi<v8::Value>(kj::mv(value)))) {
    return wrappable.toRc();
  }
  return kj::none;
}

v8::MaybeLocal<v8::Object> prototypeForInstanceSearch(v8::Local<v8::Value> value) {
  if (!value->IsObject() || value->IsProxy()) return {};
  auto prototype = value.As<v8::Object>()->GetPrototype();
  if (!prototype->IsObject() || prototype->IsProxy()) return {};
  return prototype.As<v8::Object>();
}

kj::Maybe<kj::Rc<Wrappable>> unwrap_resource_in_prototype_chain(
    Isolate* isolate, Local value, size_t type_id_lo, size_t type_id_hi) {
  auto resourceOfType = [&](v8::Local<v8::Value> object) -> kj::Maybe<Wrappable&> {
    KJ_IF_SOME(wrappable, tryUnwrapRustWrappable(isolate, object)) {
      const auto& trait = wrappable.trait_object;
      // A cleared trait object no longer holds its resource, as `TraitObjectPtr::resolve()` in
      // v8.rs treats it.
      if (trait.data_ptr != 0 && trait.type_id_lo == type_id_lo && trait.type_id_hi == type_id_hi) {
        return wrappable;
      }
    }
    return kj::none;
  };
  auto current = local_from_ffi<v8::Value>(kj::mv(value));
  // Checking `value` itself creates no handles.
  KJ_IF_SOME(wrappable, resourceOfType(current)) {
    return wrappable.toRc();
  }
  v8::HandleScope scope(isolate);
  v8::Local<v8::Object> prototype;
  while (prototypeForInstanceSearch(current).ToLocal(&prototype)) {
    KJ_IF_SOME(wrappable, resourceOfType(prototype)) {
      return wrappable.toRc();
    }
    current = prototype;
  }
  return kj::none;
}

const TraitObjectPtr* unwrap_resource_trait_object(Isolate* isolate, Local value) {
  KJ_IF_SOME(wrappable, tryUnwrapRustWrappable(isolate, local_from_ffi<v8::Value>(kj::mv(value)))) {
    return &wrappable.trait_object;
  }
  return nullptr;
}

// Local<TypedArray>
Local uint8_array_from_buffer(
    Isolate* isolate, const Local& buffer, size_t byte_offset, size_t length) {
  auto arrayBuffer = local_as_ref_from_ffi<v8::ArrayBuffer>(buffer);
  KJ_REQUIRE(
      byte_offset <= arrayBuffer->ByteLength() && length <= arrayBuffer->ByteLength() - byte_offset,
      "Uint8Array view is out of bounds of its ArrayBuffer");
  return to_ffi(v8::Uint8Array::New(arrayBuffer, byte_offset, length));
}

size_t local_typed_array_length(const Local& array) {
  return local_as_ref_from_ffi<v8::TypedArray>(array)->Length();
}

uintptr_t local_typed_array_buffer_data(const Local& array) {
  return reinterpret_cast<uintptr_t>(
      local_as_ref_from_ffi<v8::TypedArray>(array)->GetBuffer()->Data());
}

size_t local_typed_array_byte_offset(const Local& array) {
  return local_as_ref_from_ffi<v8::TypedArray>(array)->ByteOffset();
}

size_t local_typed_array_byte_length(const Local& array) {
  return local_as_ref_from_ffi<v8::TypedArray>(array)->ByteLength();
}

// TypedArray element getter functions
DEFINE_TYPED_ARRAY_GET(uint8_array, Uint8Array, uint8_t)
DEFINE_TYPED_ARRAY_GET(uint16_array, Uint16Array, uint16_t)
DEFINE_TYPED_ARRAY_GET(uint32_array, Uint32Array, uint32_t)
DEFINE_TYPED_ARRAY_GET(int8_array, Int8Array, int8_t)
DEFINE_TYPED_ARRAY_GET(int16_array, Int16Array, int16_t)
DEFINE_TYPED_ARRAY_GET(int32_array, Int32Array, int32_t)
DEFINE_TYPED_ARRAY_GET(float32_array, Float32Array, float)
DEFINE_TYPED_ARRAY_GET(float64_array, Float64Array, double)
DEFINE_TYPED_ARRAY_GET(bigint64_array, BigInt64Array, int64_t)
DEFINE_TYPED_ARRAY_GET(biguint64_array, BigUint64Array, uint64_t)
DEFINE_TYPED_ARRAY_GET(uint8clamped_array, Uint8ClampedArray, uint8_t)

// Global<T>
void global_reset(Global& value) {
  global_as_ref_from_ffi<v8::Value>(value)->Reset();
}

Global global_clone(Isolate* isolate, const Global& value) {
  auto& original = global_as_ref_from_ffi<v8::Value>(value);
  return to_ffi(v8::Global<v8::Value>(isolate, original));
}

Local global_to_local(Isolate* isolate, const Global& value) {
  auto& glbl = global_as_ref_from_ffi<v8::Value>(value);
  v8::Local<v8::Value> local = v8::Local<v8::Value>::New(isolate, glbl);
  return to_ffi(kj::mv(local));
}

// Wrappable - data access
const TraitObjectPtr& wrappable_get_trait_object(const Wrappable& wrappable) {
  return wrappable.trait_object;
}

void wrappable_clear_trait_object(Wrappable& wrappable) {
  wrappable.trait_object = {0, 0, 0, 0};
}

kj::uint wrappable_strong_refcount(const Wrappable& wrappable) {
  return wrappable.getStrongRefcount();
}

// Wrappable lifecycle
kj::Rc<Wrappable> wrappable_new(size_t size, size_t align, uintptr_t& storage) {
  return Wrappable::allocate(size, align, storage);
}

void wrappable_init(Wrappable& wrappable, TraitObjectPtr ptr) {
  wrappable.init(ptr);
}

void wrappable_init_unreferenced(Wrappable& wrappable, TraitObjectPtr ptr) {
  wrappable.trait_object = kj::mv(ptr);
}

kj::Rc<Wrappable> wrappable_to_rc(Wrappable& wrappable) {
  return wrappable.toRc();
}

void wrappable_add_strong_ref(Wrappable& wrappable) {
  wrappable.addStrongRef();
}

bool wrappable_is_condemned(const Wrappable& wrappable) {
  return wrappable.isCondemned();
}

bool wrappable_try_condemn(Wrappable& wrappable) {
  if (!wrappable.isCondemned()) return false;
  wrappable.condemn();
  return true;
}

void wrappable_remove_strong_ref(Wrappable& wrappable) {
  wrappable.removeStrongRef();
}

void wrappable_visit_global(GcVisitor* visitor, uintptr_t* global, TracedReference& traced) {
  auto* gcVisitor = gc_visitor_from_ffi(visitor);
  auto& strongHandle = *reinterpret_cast<v8::Global<v8::Value>*>(global);
  auto& tracedHandle = traced_ref_from_ffi(traced);
  gcVisitor->visit(strongHandle, tracedHandle);
}

Isolate* gc_visitor_v8_isolate(GcVisitor* visitor) {
  return gc_visitor_from_ffi(visitor)->v8Isolate();
}

void global_clear_weak(uintptr_t* global) {
  auto& handle = *reinterpret_cast<v8::Global<v8::Value>*>(global);
  if (!handle.IsEmpty()) {
    handle.ClearWeak<void>();
  }
}

// MemoryTracker
Isolate* memory_tracker_isolate(MemoryTracker& tracker) {
  return tracker.isolate();
}

void memory_tracker_track_field_with_size(
    MemoryTracker& tracker, const char* edge_name, size_t size, const char* node_name) {
  if (node_name == nullptr) {
    tracker.trackFieldWithSize(memoryTrackerEdgeName(edge_name), size);
  } else {
    tracker.trackFieldWithSize(memoryTrackerEdgeName(edge_name), size, kj::StringPtr(node_name));
  }
}

void memory_tracker_track_wrappable(
    MemoryTracker& tracker, const char* edge_name, const Wrappable& wrappable) {
  // As the base class, so that the node is the one HeapTracer adds for the same Wrappable.
  tracker.trackField(
      memoryTrackerEdgeName(edge_name), static_cast<const ::workerd::jsg::Wrappable*>(&wrappable));
}

void memory_tracker_track_wrappable_leaf(
    MemoryTracker& tracker, const char* edge_name, const Wrappable& wrappable) {
  auto* isolate = tracker.isolate();
  v8::HandleScope scope(isolate);
  // Reading the wrapper changes nothing, but tryGetHandle() is not const.
  auto& base = const_cast<::workerd::jsg::Wrappable&>(
      static_cast<const ::workerd::jsg::Wrappable&>(wrappable));
  KJ_IF_SOME(handle, base.tryGetHandle(isolate)) {
    tracker.trackField(memoryTrackerEdgeName(edge_name), handle);
  } else {
    // The name is a literal, as `jsgGetMemoryName()` says.
    tracker.trackFieldWithSize(memoryTrackerEdgeName(edge_name), wrappable.jsgGetMemorySelfSize(),
        wrappable.jsgGetMemoryName());
  }
}

void memory_tracker_track_global(
    MemoryTracker& tracker, const char* edge_name, const Global& global) {
  if (global.ptr == 0) return;
  auto* isolate = tracker.isolate();
  v8::HandleScope scope(isolate);
  tracker.trackField(memoryTrackerEdgeName(edge_name),
      v8::Local<v8::Value>::New(isolate, global_as_ref_from_ffi<v8::Value>(global)));
}

bool memory_tracker_push_retainer(MemoryTracker& tracker,
    size_t address,
    size_t type,
    const char* name,
    size_t size,
    const char* edge_name) {
  return tracker.pushRetainer(reinterpret_cast<const void*>(address),
      reinterpret_cast<const void*>(type), name, size, memoryTrackerEdgeName(edge_name));
}

void memory_tracker_push_container(
    MemoryTracker& tracker, const char* name, size_t size, const char* edge_name) {
  tracker.pushContainer(name, size, memoryTrackerEdgeName(edge_name));
}

void memory_tracker_pop_node(MemoryTracker& tracker) {
  tracker.popNode();
}

size_t memory_tracker_depth(const MemoryTracker& tracker) {
  return tracker.depth();
}

void wrappable_visit_ref(
    Wrappable& wrappable, uintptr_t* ref_parent, bool* ref_strong, GcVisitor* visitor) {
  auto* gcVisitor = gc_visitor_from_ffi(visitor);

  // Convert opaque uintptr_t to kj::Maybe<Wrappable&>
  kj::Maybe<::workerd::jsg::Wrappable&> parentMaybe;
  if (*ref_parent != 0) {
    parentMaybe = *reinterpret_cast<::workerd::jsg::Wrappable*>(*ref_parent);
  }

  wrappable.visitRef(*gcVisitor, parentMaybe, *ref_strong);

  // Write back
  KJ_IF_SOME(p, parentMaybe) {
    *ref_parent = reinterpret_cast<uintptr_t>(&p);
  } else {
    *ref_parent = 0;
  }
}

namespace {

// V8's `ReturnValue::Set(double)` goes through `Number::New`, which allocates a local handle even
// when the result is a Smi. `Set(int32_t)` stores a Smi in place. For a double that is an int32
// and not -0, it produces the same value `Number::New` would.
void setReturnNumber(auto returnValue, double value) {
  if (value >= std::numeric_limits<int32_t>::min() &&
      value <= std::numeric_limits<int32_t>::max()) {
    auto integer = static_cast<int32_t>(value);
    if (integer == value && (integer != 0 || !std::signbit(value))) {
      returnValue.Set(integer);
      return;
    }
  }
  returnValue.Set(value);
}

}  // namespace

// FunctionCallbackInfo
Isolate* fci_get_isolate(FunctionCallbackInfo* args) {
  return args->GetIsolate();
}

Local fci_get_this(FunctionCallbackInfo* args) {
  return to_ffi(args->This());
}

size_t fci_get_length(FunctionCallbackInfo* args) {
  return args->Length();
}

bool fci_is_construct_call(FunctionCallbackInfo* args) {
  return args->IsConstructCall();
}

Local fci_get_arg(FunctionCallbackInfo* args, size_t index) {
  return to_ffi((*args)[index]);
}

void fci_set_return_value(FunctionCallbackInfo* args, Local value) {
  args->GetReturnValue().Set(local_from_ffi<v8::Value>(kj::mv(value)));
}

void fci_set_return_number(FunctionCallbackInfo* args, double value) {
  setReturnNumber(args->GetReturnValue(), value);
}

void fci_set_return_boolean(FunctionCallbackInfo* args, bool value) {
  args->GetReturnValue().Set(value);
}

kj::Maybe<kj::Rc<Wrappable>> fci_get_data_wrappable(FunctionCallbackInfo* args) {
  auto data = ::workerd::jsg::callbackData(*args).As<v8::Value>();
  KJ_IF_SOME(wrappable, ::workerd::jsg::Wrappable::tryUnwrapOpaque(args->GetIsolate(), data)) {
    // C++ JSG's wrapped functions also have an opaque wrapper as their data.
    return asRustWrappable(wrappable);
  }
  return kj::none;
}

Isolate* pci_get_isolate(PropertyCallbackInfo* info) {
  return info->GetIsolate();
}

Local pci_get_this(PropertyCallbackInfo* info) {
  return to_ffi(info->Holder());
}

void pci_set_return_value(PropertyCallbackInfo* info, Local value) {
  info->GetReturnValue().Set(local_from_ffi<v8::Value>(kj::mv(value)));
}

void pci_set_return_number(PropertyCallbackInfo* info, double value) {
  setReturnNumber(info->GetReturnValue(), value);
}

void pci_set_return_boolean(PropertyCallbackInfo* info, bool value) {
  info->GetReturnValue().Set(value);
}

Isolate* psci_get_isolate(PropertySetterCallbackInfo* info) {
  return info->GetIsolate();
}

Local psci_get_this(PropertySetterCallbackInfo* info) {
  return to_ffi(info->Holder());
}

Isolate* pqci_get_isolate(PropertyQueryCallbackInfo* info) {
  return info->GetIsolate();
}

Local pqci_get_this(PropertyQueryCallbackInfo* info) {
  return to_ffi(info->Holder());
}

// FastApiCallbackOptions
TraitObjectPtr fast_api_unwrap_receiver(FastApiCallbackOptions* options, Local receiver) {
  KJ_IF_SOME(wrappable,
      tryUnwrapRustWrappable(options->isolate, local_from_ffi<v8::Value>(kj::mv(receiver)))) {
    return wrappable.trait_object;
  }
  return {};
}

void fast_api_throw_exception(FastApiCallbackOptions* options,
    ExceptionType exceptionType,
    ::rust::Slice<const uint8_t> message) {
  // `isolate_throw_exception` would throw nothing, so create nothing.
  if (options->isolate->IsExecutionTerminating()) return;
  v8::HandleScope scope(options->isolate);
  isolate_throw_exception(
      options->isolate, exception_create_from_bytes(options->isolate, exceptionType, message));
}

void fast_api_throw_internal_error(FastApiCallbackOptions* options, ::rust::Str internalMessage) {
  v8::HandleScope scope(options->isolate);
  isolate_throw_internal_error(options->isolate, internalMessage, InternalErrorLog::Error);
}

void fast_api_terminate_execution(FastApiCallbackOptions* options) {
  isolate_terminate_execution(options->isolate);
}

namespace {
v8::CTypeInfo cTypeOf(FastApiType type) {
  switch (type) {
    case FastApiType::Void:
      return v8::CTypeInfo(v8::CTypeInfo::Type::kVoid);
    case FastApiType::Bool:
      return v8::CTypeInfo(v8::CTypeInfo::Type::kBool);
    case FastApiType::Int32:
      return v8::CTypeInfo(v8::CTypeInfo::Type::kInt32);
    case FastApiType::Uint32:
      return v8::CTypeInfo(v8::CTypeInfo::Type::kUint32);
    case FastApiType::Float64:
      return v8::CTypeInfo(v8::CTypeInfo::Type::kFloat64);
  }
  KJ_UNREACHABLE;
}

// V8 keeps a pointer to the CFunction, so it lives for the rest of the process.
struct FastCFunction {
  FastCFunction(const FastApiDescriptor& descriptor)
      : returnType(cTypeOf(descriptor.return_type)),
        argTypes(buildArgTypes(descriptor)),
        info(returnType, argTypes.size(), argTypes.begin()),
        function(reinterpret_cast<const void*>(descriptor.callback), &info) {}

  static kj::Array<v8::CTypeInfo> buildArgTypes(const FastApiDescriptor& descriptor) {
    auto builder = kj::heapArrayBuilder<v8::CTypeInfo>(descriptor.arg_types.size() + 2);
    builder.add(v8::CTypeInfo(v8::CTypeInfo::Type::kV8Value));
    for (auto type: descriptor.arg_types) {
      builder.add(cTypeOf(type));
    }
    builder.add(v8::CTypeInfo(v8::CTypeInfo::kCallbackOptionsType));
    return builder.finish();
  }

  v8::CTypeInfo returnType;
  kj::Array<v8::CTypeInfo> argTypes;
  v8::CFunctionInfo info;
  v8::CFunction function;
};

const v8::CFunction& getFastCFunction(const FastApiDescriptor& descriptor) {
  using Map = kj::HashMap<size_t, kj::Own<FastCFunction>>;
  static kj::MutexGuarded<Map> functions;
  auto lock = functions.lockExclusive();
  return lock
      ->findOrCreate(descriptor.callback, [&]() -> Map::Entry {
    return {descriptor.callback, kj::heap<FastCFunction>(descriptor)};
  })->function;
}

// The descriptor callback of a wildcard property, as in C++ JSG's WildcardPropertyCallbacks
// (resource.h): a wildcard property is never an own property, so `hasOwnProperty()` is false
// and `Object.getOwnPropertyDescriptor()` is undefined for it.
v8::Intercepted wildcardPropertyDescriptor(
    v8::Local<v8::Name> name, const v8::PropertyCallbackInfo<v8::Value>& info) {
  return v8::Intercepted::kNo;
}

// The Rust callbacks of a wildcard property return the `v8::Intercepted` as a `u32`, and take
// the `v8::Local<v8::Name>` as a `usize` and the `PropertyCallbackInfo` by pointer.
static_assert(std::is_same_v<std::underlying_type_t<v8::Intercepted>, uint32_t>);
static_assert(static_cast<uint32_t>(v8::Intercepted::kYes) == 0);
static_assert(static_cast<uint32_t>(v8::Intercepted::kNo) == 1);
static_assert(std::is_trivially_copyable_v<v8::Local<v8::Name>>);
static_assert(sizeof(v8::Local<v8::Name>) == sizeof(size_t));

// Installs the wildcard property on `instance`, with the flags of C++ JSG's
// WildcardPropertyCallbacks: properties of the object or its prototypes take precedence
// (`kNonMasking`), symbols are not intercepted (`kOnlyInterceptStrings`), and the debugger may
// call the callbacks while evaluating without side effects (`kHasNoSideEffect`).
template <typename RegisterExternalRef>
void setWildcardProperty(v8::Local<v8::ObjectTemplate> instance,
    const WildcardPropertyDescriptor& wildcard,
    RegisterExternalRef& registerExternalRef) {
  registerExternalRef(wildcard.getter_callback);
  registerExternalRef(wildcard.query_callback);
  registerExternalRef(reinterpret_cast<size_t>(&wildcardPropertyDescriptor));
  instance->SetHandler(v8::NamedPropertyHandlerConfiguration(
      reinterpret_cast<v8::NamedPropertyGetterCallback>(wildcard.getter_callback), nullptr,
      reinterpret_cast<v8::NamedPropertyQueryCallback>(wildcard.query_callback), nullptr, nullptr,
      nullptr, &wildcardPropertyDescriptor, v8::Local<v8::Value>(),
      static_cast<v8::PropertyHandlerFlags>(
          static_cast<int>(v8::PropertyHandlerFlags::kNonMasking) |
          static_cast<int>(v8::PropertyHandlerFlags::kHasNoSideEffect) |
          static_cast<int>(v8::PropertyHandlerFlags::kOnlyInterceptStrings))));
}

// The constructor of a resource without a #[jsg_constructor], with the error that C++ JSG's
// throwIllegalConstructor() throws.
void throwIllegalConstructor(const v8::FunctionCallbackInfo<v8::Value>& args) {
  auto* isolate = args.GetIsolate();
  if (isolate->IsExecutionTerminating()) return;
  isolate->ThrowException(v8::Exception::TypeError(v8::String::NewFromUtf8Literal(
      isolate, "Illegal constructor", v8::NewStringType::kInternalized)));
}

v8::Intrinsic v8Intrinsic(Intrinsic intrinsic) {
  switch (intrinsic) {
    case Intrinsic::IteratorPrototype:
      return v8::kIteratorPrototype;
  }
  KJ_UNREACHABLE;
}

// Builds that enable cfi-icall, V8 included, check the indirect call V8 makes to a function
// callback through its C++ thunk, which it uses while the CPU profiler or side-effect checks are
// active. The check traps unless the callee is a C++ function of type v8::FunctionCallback. Rust
// is compiled without CFI (see kj-rs's future.h), so a resource template never hands V8 a Rust
// callback directly: it gets this trampoline instead, with the Rust callback as its data (see
// rustCallbackData()).
__attribute__((no_sanitize("cfi-icall"))) void callRustFunctionCallback(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  auto callback = reinterpret_cast<v8::FunctionCallback>(
      ::workerd::jsg::callbackData(info).As<v8::Value>().As<v8::External>()->Value(
          v8::kExternalPointerTypeTagDefault));
  callback(info);
}

// The data of a function template whose callback is callRustFunctionCallback().
v8::Local<v8::External> rustCallbackData(v8::Isolate* isolate, size_t callback) {
  return v8::External::New(
      isolate, reinterpret_cast<void*>(callback), v8::kExternalPointerTypeTagDefault);
}
}  // namespace

Global create_resource_template(Isolate* isolate, const ResourceDescriptor& descriptor) {
  // Construct lazily.
  v8::EscapableHandleScope scope(isolate);

  // Every callback address baked into the templates below must be registered as a V8
  // external reference so that templates (and functions instantiated from them) can be
  // serialized into a startup snapshot. No-op unless the isolate is in a snapshot mode.
  auto registerExternalRef = [&](size_t callback) {
    workerd::jsg::isolateRegisterExternalReference(isolate, static_cast<intptr_t>(callback));
  };
  registerExternalRef(reinterpret_cast<size_t>(&callRustFunctionCallback));

  const bool specCompliant = workerd::jsg::getSpecCompliantPropertyAttributes(isolate);

  // Per Web IDL, a function's .length is its number of required arguments. Mirrors
  // ResourceTypeBuilder::registerMethod and getTemplate() in resource.h.
  auto specLength = [&](uint32_t length) { return specCompliant ? static_cast<int>(length) : 0; };

  v8::Local<v8::FunctionTemplate> constructor;
  KJ_IF_SOME(descriptor, descriptor.constructor) {
    constructor = v8::FunctionTemplate::New(isolate, &callRustFunctionCallback,
        rustCallbackData(isolate, descriptor.callback), v8::Local<v8::Signature>(),
        specLength(descriptor.length));
    registerExternalRef(descriptor.callback);
  } else {
    constructor = v8::FunctionTemplate::New(isolate, &throwIllegalConstructor);
    registerExternalRef(reinterpret_cast<size_t>(&throwIllegalConstructor));
  }

  auto prototype = constructor->PrototypeTemplate();

  // Signatures protect our methods from being invoked with the wrong `this`.
  auto signature = v8::Signature::New(isolate, constructor);

  auto instance = constructor->InstanceTemplate();

  // A resource's name comes from Rust source, so it is far shorter than V8's limit.
  auto classname = newUtf8String(isolate,
      kj::arrayPtr(descriptor.name.data(), descriptor.name.size()), v8::NewStringType::kNormal)
                       .ToLocalChecked();

  if (workerd::jsg::getShouldSetToStringTag(isolate)) {
    prototype->Set(v8::Symbol::GetToStringTag(isolate), classname, v8::PropertyAttribute::DontEnum);
  }

  auto internalMarker =
      v8::Symbol::For(isolate, ::workerd::jsg::v8StrIntern(isolate, "cloudflare:internal-class"));
  prototype->Set(internalMarker, internalMarker,
      static_cast<v8::PropertyAttribute>(v8::PropertyAttribute::DontEnum |
          v8::PropertyAttribute::DontDelete | v8::PropertyAttribute::ReadOnly));

  if (workerd::jsg::getShouldSetImmutablePrototype(isolate)) {
    constructor->ReadOnlyPrototype();
  }

  constructor->SetClassName(classname);

  const bool fastApiEnabled = ::workerd::jsg::IsolateBase::from(isolate).isFastApiEnabled();

  auto makeMethod = [&](const MethodDescriptor& method, v8::Local<v8::Signature> methodSignature) {
    registerExternalRef(method.callback);
    auto data = rustCallbackData(isolate, method.callback);
    if (fastApiEnabled) {
      KJ_IF_SOME(fast, method.fast) {
        const auto& cFunction = getFastCFunction(fast);
        registerExternalRef(reinterpret_cast<size_t>(&cFunction));
        return v8::FunctionTemplate::NewWithCFunctionOverloads(isolate, &callRustFunctionCallback,
            data, methodSignature, specLength(method.length), v8::ConstructorBehavior::kThrow,
            v8::SideEffectType::kHasSideEffect, {&cFunction, 1});
      }
    }
    return v8::FunctionTemplate::New(isolate, &callRustFunctionCallback, data, methodSignature,
        specLength(method.length), v8::ConstructorBehavior::kThrow);
  };

  for (const auto& method: descriptor.static_methods) {
    auto functionTemplate = makeMethod(method, v8::Local<v8::Signature>());
    functionTemplate->RemovePrototype();
    constructor->Set(makeInternedStr(isolate, method.name), functionTemplate);
  }

  for (const auto& method: descriptor.methods) {
    auto functionTemplate = makeMethod(method, signature);
    auto name = makeInternedStr(isolate, method.name);
    prototype->Set(name, functionTemplate);
  }

  // Mirrors ResourceTypeBuilder::registerDispose and registerAsyncDispose in resource.h.
  auto setDisposer = [&](v8::Local<v8::Symbol> symbol, size_t callback) {
    registerExternalRef(callback);
    prototype->Set(symbol,
        v8::FunctionTemplate::New(isolate, &callRustFunctionCallback,
            rustCallbackData(isolate, callback), signature, 0, v8::ConstructorBehavior::kThrow),
        v8::PropertyAttribute::DontEnum);
  };
  KJ_IF_SOME(callback, descriptor.dispose) {
    setDisposer(v8::Symbol::GetDispose(isolate), callback);
  }
  KJ_IF_SOME(callback, descriptor.async_dispose) {
    setDisposer(v8::Symbol::GetAsyncDispose(isolate), callback);
  }
  // Mirrors ResourceTypeBuilder::registerIterable, which installs the method as a disposer is.
  KJ_IF_SOME(callback, descriptor.iterable) {
    setDisposer(v8::Symbol::GetIterator(isolate), callback);
  }

  // Mirrors ResourceTypeBuilder constructor (resource.h:1263-1273): always create and install
  // the inspectProperties ObjectTemplate under the kResourceTypeInspect API symbol.  node:util's
  // inspect() checks for this symbol on the prototype to identify JSG resource types and uses
  // the dictionary to enumerate inspect-only properties by name.  This must be present even on
  // resource types with no #[jsg_inspect_property] fields, because inspect() also uses the
  // symbol's presence to decide how to walk the prototype chain.
  auto kResourceTypeInspectStr = ::workerd::jsg::v8StrIntern(isolate, "kResourceTypeInspect");
  auto kResourceTypeInspectSymbol = v8::Symbol::ForApi(isolate, kResourceTypeInspectStr);
  auto inspectProperties = v8::ObjectTemplate::New(isolate);
  prototype->Set(kResourceTypeInspectSymbol, inspectProperties,
      static_cast<v8::PropertyAttribute>(
          v8::PropertyAttribute::ReadOnly | v8::PropertyAttribute::DontEnum));

  for (const auto& prop: descriptor.properties) {
    auto v8Name = makeInternedStr(isolate, prop.name);

    // Helper: build a FunctionTemplate for a getter or setter callback, applying
    // spec_compliant_property_attributes name/length rules when enabled.
    // `isGetter` true → length=0, name="get <prop>"; false → length=1, name="set <prop>".
    auto makePropFn = [&](size_t callback, bool isGetter) {
      registerExternalRef(callback);
      v8::Local<v8::FunctionTemplate> fn;
      if (specCompliant) {
        int len = isGetter ? 0 : 1;
        // Per Web IDL, spec-compliant getters/setters use empty signature (matching C++
        // registerPrototypeProperty/registerReadonlyPrototypeProperty in resource.h:1438-1441).
        fn = v8::FunctionTemplate::New(isolate, &callRustFunctionCallback,
            rustCallbackData(isolate, callback), v8::Local<v8::Signature>(), len,
            v8::ConstructorBehavior::kThrow);
        auto prefix = isGetter ? "get " : "set ";
        fn->SetClassName(::workerd::jsg::v8Str(isolate, kj::str(prefix, prop.name)));
      } else {
        fn = v8::FunctionTemplate::New(
            isolate, &callRustFunctionCallback, rustCallbackData(isolate, callback));
      }
      return fn;
    };

    switch (prop.kind) {
      case PropertyKind::Prototype: {
        // Mirrors registerPrototypeProperty / registerReadonlyPrototypeProperty in resource.h.
        auto getterFn = makePropFn(prop.getter_callback, true /* isGetter */);
        KJ_IF_SOME(setterCb, prop.setter_callback) {
          auto setterFn = makePropFn(setterCb, false /* isGetter */);
          // Normal (non-Unimplemented) prototype properties are enumerable — use None, matching
          // C++ registerPrototypeProperty (resource.h:1454-1455) with Gcb::enumerable = true.
          prototype->SetAccessorProperty(v8Name, getterFn, setterFn, v8::PropertyAttribute::None);
        } else {
          // Read-only prototype properties are also enumerable — use ReadOnly only, matching
          // C++ registerReadonlyPrototypeProperty (resource.h:1498-1501) with Gcb::enumerable = true.
          prototype->SetAccessorProperty(
              v8Name, getterFn, v8::Local<v8::FunctionTemplate>(), v8::PropertyAttribute::ReadOnly);
        }
        break;
      }
      case PropertyKind::Instance: {
        // Mirrors registerInstanceProperty / registerReadonlyInstanceProperty in resource.h: a
        // native data property, which reads as a plain data property from JS.
        // The Rust callbacks take each v8::Local as a usize. That matches the C++ signature on
        // every ABI we target because v8::Local is one trivially copyable pointer.
        static_assert(std::is_trivially_copyable_v<v8::Local<v8::Value>>);
        static_assert(sizeof(v8::Local<v8::Value>) == sizeof(size_t));
        registerExternalRef(prop.getter_callback);
        auto getter = reinterpret_cast<v8::AccessorNameGetterCallback>(prop.getter_callback);
        KJ_IF_SOME(setterCb, prop.setter_callback) {
          registerExternalRef(setterCb);
          instance->SetNativeDataProperty(v8Name, getter,
              reinterpret_cast<v8::AccessorNameSetterCallback>(setterCb), v8::Local<v8::Value>(),
              v8::PropertyAttribute::None);
        } else {
          instance->SetNativeDataProperty(
              v8Name, getter, nullptr, v8::Local<v8::Value>(), v8::PropertyAttribute::ReadOnly);
        }
        break;
      }
      case PropertyKind::LazyInstance:
      case PropertyKind::LazyReadonlyInstance: {
        // Mirrors registerLazyInstanceProperty in resource.h: V8 runs the getter on first access
        // and replaces the property with a data property holding its result. The getter is an
        // AccessorNameGetterCallback, like the Instance kind's (see the static_asserts there).
        registerExternalRef(prop.getter_callback);
        auto getter = reinterpret_cast<v8::AccessorNameGetterCallback>(prop.getter_callback);
        auto attributes = prop.kind == PropertyKind::LazyReadonlyInstance
            ? v8::PropertyAttribute::ReadOnly
            : v8::PropertyAttribute::None;
        instance->SetLazyDataProperty(v8Name, getter, v8::Local<v8::Value>(), attributes);
        break;
      }
      case PropertyKind::Inspect: {
        // Mirrors registerInspectProperty in resource.h (lines 1521-1535).
        //
        // 1. Create a unique per-property symbol (so the getter is inaccessible via string lookup).
        // 2. Register name → symbol in inspectProperties so node:util can enumerate it by name.
        // 3. Install the getter under the unique symbol on the prototype (ReadOnly | DontEnum).
        //
        // spec_compliant_property_attributes has no effect on inspect properties.
        auto symbol = v8::Symbol::New(isolate, v8Name);
        inspectProperties->Set(v8Name, symbol, v8::PropertyAttribute::ReadOnly);
        registerExternalRef(prop.getter_callback);
        auto getterFn = v8::FunctionTemplate::New(
            isolate, &callRustFunctionCallback, rustCallbackData(isolate, prop.getter_callback));
        prototype->SetAccessorProperty(symbol, getterFn, v8::Local<v8::FunctionTemplate>(),
            static_cast<v8::PropertyAttribute>(
                v8::PropertyAttribute::ReadOnly | v8::PropertyAttribute::DontEnum));
        break;
      }
    }
  }

  for (const auto& constant: descriptor.static_constants) {
    auto name = makeInternedStr(isolate, constant.name);
    auto value = v8::Number::New(isolate, constant.value);

    // Per Web IDL, constants are {writable: false, enumerable: true, configurable: false}.
    auto attrs = ::workerd::jsg::getSpecCompliantPropertyAttributes(isolate)
        ? static_cast<v8::PropertyAttribute>(
              v8::PropertyAttribute::ReadOnly | v8::PropertyAttribute::DontDelete)
        : v8::PropertyAttribute::ReadOnly;
    constructor->Set(name, value, attrs);
    prototype->Set(name, value, attrs);
  }

  KJ_IF_SOME(wildcard, descriptor.wildcard_property) {
    setWildcardProperty(instance, wildcard, registerExternalRef);
  }

  // Mirrors registerCallable() (resource.h): the call handler goes on the instance, not the
  // prototype, and V8 runs it with the instance as `this`.
  KJ_IF_SOME(callable, descriptor.callable) {
    instance->SetCallAsFunctionHandler(
        &callRustFunctionCallback, rustCallbackData(isolate, callable));
    registerExternalRef(callable);
  }

  // Mirrors registerInheritIntrinsic() (resource.h): the constructor inherits from a template
  // whose `prototype` is the intrinsic, so the intrinsic is the [[Prototype]] of the type's
  // prototype in every context.
  KJ_IF_SOME(intrinsic, descriptor.inherit_intrinsic) {
    auto intrinsicPrototype = v8::FunctionTemplate::New(isolate);
    intrinsicPrototype->RemovePrototype();
    intrinsicPrototype->SetIntrinsicDataProperty(
        ::workerd::jsg::v8StrIntern(isolate, "prototype"), v8Intrinsic(intrinsic));
    constructor->Inherit(intrinsicPrototype);
  }

  auto result = scope.Escape(constructor);
  return to_ffi(v8::Global<v8::FunctionTemplate>(isolate, result));
}

// FunctionTemplate
MaybeLocal function_template_get_function(Isolate* isolate, const Global& tmpl) {
  if (exceptionPending(isolate)) return maybe_local_to_ffi(v8::MaybeLocal<v8::Value>());
  auto& global_tmpl = global_as_ref_from_ffi<v8::FunctionTemplate>(tmpl);
  auto local_tmpl = v8::Local<v8::FunctionTemplate>::New(isolate, global_tmpl);
  return maybe_local_to_ffi(local_tmpl->GetFunction(isolate->GetCurrentContext()));
}

// Mirrors registerNestedType() (resource.h): the nested type's constructor is a property of the
// prototype, so that it is inherited along with the prototype.
void function_template_set_nested_type(
    Isolate* isolate, const Global& tmpl, ::rust::Str name, const Global& nested) {
  v8::HandleScope scope(isolate);
  auto local_tmpl = v8::Local<v8::FunctionTemplate>::New(
      isolate, global_as_ref_from_ffi<v8::FunctionTemplate>(tmpl));
  auto local_nested = v8::Local<v8::FunctionTemplate>::New(
      isolate, global_as_ref_from_ffi<v8::FunctionTemplate>(nested));
  local_tmpl->PrototypeTemplate()->Set(makeInternedStr(isolate, name), local_nested);
}

// Realm
Realm* realm_from_isolate(Isolate* isolate) {
  return static_cast<Realm*>(isolate->GetData(::workerd::jsg::SetDataIndex::SET_DATA_RUST_REALM));
}

namespace {
// The IsolateBase deferred action hook of an isolate with a Rust Realm.
void drainAwaitingLock(v8::Isolate* isolate) {
  realm_drain_awaiting_lock(isolate);
}

// The IsolateBase dispose hook that a Realm sets when it is dropped, with the reference to its
// IsolateState that it hands over as data.
void isolateDisposeHook(void* data, ::workerd::jsg::IsolateBase::DisposeStage stage) {
  auto* state = static_cast<const IsolateState*>(data);
  switch (stage) {
    case ::workerd::jsg::IsolateBase::DisposeStage::DISPOSING:
      isolate_disposing(state);
      return;
    case ::workerd::jsg::IsolateBase::DisposeStage::DISPOSED:
      isolate_disposed(state);
      return;
  }
  KJ_UNREACHABLE;
}
}  // namespace

bool realm_can_attach(Isolate* isolate) {
  return isolate->GetData(::workerd::jsg::SetDataIndex::SET_DATA_RUST_REALM) == nullptr &&
      !::workerd::jsg::IsolateBase::from(isolate).hasDisposeHook();
}

void realm_attach(Isolate* isolate, Realm& realm) {
  isolate->SetData(::workerd::jsg::SetDataIndex::SET_DATA_RUST_REALM, &realm);
  auto& isolateBase = ::workerd::jsg::IsolateBase::from(isolate);
  isolateBase.setDeferredActionHook(&drainAwaitingLock);
  isolateBase.setDeserializeHook(&deserializeRustResource);
}

bool isolate_has_cpp_deserializer(Isolate* isolate, uint32_t tag) {
  return ::workerd::jsg::IsolateBase::from(isolate).hasDeserializer(tag);
}

void realm_detach(Isolate* isolate, const IsolateState* state) {
  auto& isolateBase = ::workerd::jsg::IsolateBase::from(isolate);
  isolateBase.setDeferredActionHook(nullptr);
  isolateBase.setDeserializeHook(nullptr);
  isolateBase.setDisposeHook(&isolateDisposeHook, const_cast<IsolateState*>(state));
  isolate->SetData(::workerd::jsg::SetDataIndex::SET_DATA_RUST_REALM, nullptr);
}

// JSON
MaybeLocal value_json_parse(Isolate* isolate, const Local& text) {
  if (exceptionPending(isolate)) return {};
  return maybe_local_to_ffi(
      v8::JSON::Parse(isolate->GetCurrentContext(), local_as_ref_from_ffi<v8::String>(text)));
}

bool local_json_stringify(
    Isolate* isolate, const Local& value, const Local& gap, ::rust::String& result) {
  if (exceptionPending(isolate)) return false;
  v8::Local<v8::String> json;
  if (!v8::JSON::Stringify(isolate->GetCurrentContext(), local_as_ref_from_ffi<v8::Value>(value),
          local_as_ref_from_ffi<v8::String>(gap))
           .ToLocal(&json)) {
    return false;
  }
  result = toRustString(isolate, json);
  return true;
}

// Errors
namespace {
Local exceptionCreateFromMessage(ExceptionType exception_type, v8::Local<v8::String> message) {
  switch (exception_type) {
    case ExceptionType::RangeError:
      return to_ffi(v8::Exception::RangeError(message));
    case ExceptionType::ReferenceError:
      return to_ffi(v8::Exception::ReferenceError(message));
    case ExceptionType::SyntaxError:
      return to_ffi(v8::Exception::SyntaxError(message));
    case ExceptionType::TypeError:
      return to_ffi(v8::Exception::TypeError(message));
    default:
      // Error, and the DOMException names, which Rust creates with
      // dom_exception_create_from_bytes() instead. Only a fast callback could pass one here, and
      // it throws only TypeErrors.
      return to_ffi(v8::Exception::Error(message));
  }
}

v8::Local<v8::String> errorMessageFromBytes(
    Isolate* isolate, ::rust::Slice<const uint8_t> message) {
  // kNormal (not kInternalized): error messages are arbitrary, potentially
  // non-UTF-8 byte strings (e.g. filesystem paths) and should not pollute the
  // internalized string table (which is never GC'd). NewFromUtf8 replaces
  // invalid sequences with U+FFFD, matching the legacy jsg::Lock::error() /
  // js.str() behavior.
  //
  // A message longer than V8's limit is cut to fit rather than refused, so that creating an
  // error never fails. The Rust callers cut it at a character boundary first (see
  // `error_message_for_v8` in lib.rs); the cut here keeps the shim total for any caller, and
  // after it NewFromUtf8 cannot refuse the string.
  auto utf8 = kj::arrayPtr(reinterpret_cast<const char*>(message.data()), message.size());
  return newUtf8String(
      isolate, utf8.first(kj::min(utf8.size(), MAX_UTF8_STRING_SIZE)), v8::NewStringType::kNormal)
      .ToLocalChecked();
}
}  // namespace

Local exception_create_from_bytes(
    Isolate* isolate, ExceptionType exception_type, ::rust::Slice<const uint8_t> message) {
  return exceptionCreateFromMessage(exception_type, errorMessageFromBytes(isolate, message));
}

MaybeLocal dom_exception_create_from_bytes(
    Isolate* isolate, ::rust::Str name, ::rust::Slice<const uint8_t> message) {
  // Creating a DOMException instantiates a template in the current context.
  if (exceptionPending(isolate)) return {};
  return maybe_local_to_ffi(::workerd::jsg::newDOMException(
      isolate, kj::arrayPtr(name.data(), name.size()), errorMessageFromBytes(isolate, message)));
}

Local js_error_create_from_bytes(
    Isolate* isolate, JsErrorType error_type, ::rust::Slice<const uint8_t> message) {
  auto text = errorMessageFromBytes(isolate, message);
  switch (error_type) {
    case JsErrorType::Error:
      return to_ffi(v8::Exception::Error(text));
    case JsErrorType::RangeError:
      return to_ffi(v8::Exception::RangeError(text));
    case JsErrorType::TypeError:
      return to_ffi(v8::Exception::TypeError(text));
    case JsErrorType::SyntaxError:
      return to_ffi(v8::Exception::SyntaxError(text));
    case JsErrorType::ReferenceError:
      return to_ffi(v8::Exception::ReferenceError(text));
    case JsErrorType::WasmCompileError:
      return to_ffi(v8::Exception::WasmCompileError(text));
    case JsErrorType::WasmLinkError:
      return to_ffi(v8::Exception::WasmLinkError(text));
    case JsErrorType::WasmRuntimeError:
      return to_ffi(v8::Exception::WasmRuntimeError(text));
    case JsErrorType::WasmSuspendError:
      return to_ffi(v8::Exception::WasmSuspendError(text));
    case JsErrorType::AggregateError:
      return to_ffi(v8::Exception::AggregateError(text));
    case JsErrorType::SuppressedError:
      return to_ffi(v8::Exception::SuppressedError(text));
    case JsErrorType::URIError:
      return to_ffi(v8::Exception::URIError(text));
    case JsErrorType::EvalError:
      return to_ffi(v8::Exception::EvalError(text));
  }
  KJ_UNREACHABLE;
}

bool dom_exception_try_unwrap(Isolate* isolate,
    const Local& value,
    bool& isDomException,
    ::rust::String& name,
    ::rust::String& message) {
  if (exceptionPending(isolate)) return false;
  KJ_IF_SOME(exception,
      ::workerd::jsg::tryGetDOMExceptionNameAndMessage(
          isolate, local_as_ref_from_ffi<v8::Value>(value))) {
    isDomException = true;
    name = ::rust::String::lossy(exception.name.begin(), exception.name.size());
    message = ::rust::String::lossy(exception.message.begin(), exception.message.size());
  } else {
    isDomException = false;
  }
  return true;
}

namespace {
// Logs the message of an internal error that is not created, as `log` says. With
// InternalErrorLog::Error there is no ID to log it with, since no error carries one.
void logInternalMessage(kj::StringPtr message, InternalErrorLog log) {
  switch (log) {
    case InternalErrorLog::Error:
      KJ_LOG(ERROR, message);
      return;
    case InternalErrorLog::Info:
      KJ_LOG(INFO, message);
      return;
  }
  KJ_UNREACHABLE;
}

// Generates a unique error ID and returns a generic "internal error; reference = <id>" JS Error.
// With InternalErrorLog::Error, this is makeInternalError() from util.c++, which it calls: the
// internal message is logged with the ID to KJ_LOG(ERROR) for Sentry. With
// InternalErrorLog::Info, the message is logged to KJ_LOG(INFO) without the ID, as
// reportInternalException() in util.c++ logs an exception marked worker_do_not_log.
v8::Local<v8::Value> createInternalError(
    Isolate* isolate, ::rust::Str internalMessage, InternalErrorLog log) {
  // kj::heapString(data, size) copies exactly `size` bytes and appends a NUL,
  // avoiding the out-of-bounds read that kj::StringPtr(data, size) would cause
  // on non-NUL-terminated Rust &str data.
  auto message = kj::heapString(internalMessage.data(), internalMessage.size());
  switch (log) {
    case InternalErrorLog::Error:
      return ::workerd::jsg::makeInternalError(isolate, message);
    case InternalErrorLog::Info: {
      logInternalMessage(message, log);
      // The text makeInternalError() gives the error.
      auto text = kj::str("internal error; reference = ", ::workerd::makeInternalErrorId());
      return v8::Exception::Error(
          v8::String::NewFromUtf8(isolate, text.cStr(), v8::NewStringType::kNormal, text.size())
              .ToLocalChecked());
    }
  }
  KJ_UNREACHABLE;
}
}  // namespace

Local exception_create_internal(
    Isolate* isolate, ::rust::Str internalMessage, InternalErrorLog log) {
  return to_ffi(createInternalError(isolate, internalMessage, log));
}

uint64_t tunneled_exception_detail_id() {
  return ::workerd::jsg::TUNNELED_EXCEPTION_DETAIL_ID;
}

uint64_t tunneled_exception_enhanced_detail_id() {
  return ::workerd::jsg::TUNNELED_EXCEPTION_ENHANCED_DETAIL_ID;
}

uint64_t js_exception_metadata_detail_id() {
  return ::workerd::jsg::JS_EXCEPTION_METADATA_DETAIL_ID;
}

uint32_t tunneled_exception_serialization_version() {
  return ::workerd::jsg::TUNNELED_EXCEPTION_SERIALIZATION_VERSION;
}

size_t js_exception_metadata_max_field_size() {
  return ::workerd::jsg::JS_EXCEPTION_METADATA_MAX_FIELD_SIZE;
}

bool starts_with_tunneled_error_type(::rust::Str description) {
  return ::workerd::jsg::startsWithTunneledErrorType(
      kj::arrayPtr(description.data(), description.size()));
}

uint64_t durable_object_exception_metadata_detail_id() {
  return ::workerd::jsg::DURABLE_OBJECT_EXCEPTION_METADATA_DETAIL_ID;
}

// TryCatch
bool catch_exception(v8::TryCatch& tryCatch, MaybeLocal& exception) {
  // The rule of jsg::Lock::tryCatch(): nothing caught means a termination, which V8 may already
  // have cleared once all JavaScript frames unwound.
  if (!tryCatch.CanContinue() || !tryCatch.HasCaught() || tryCatch.Exception().IsEmpty()) {
    tryCatch.ReThrow();
    return false;
  }
  exception = maybe_local_to_ffi(v8::MaybeLocal<v8::Value>(tryCatch.Exception()));
  return true;
}

void isolate_try_catch(
    Isolate* isolate, size_t data, ::rust::Fn<bool(size_t)> callback, MaybeLocal& exception) {
  // NOLINTNEXTLINE(custom-raw-v8-trycatch): try_catch() takes the exception out first.
  v8::TryCatch tryCatch(isolate);
  if (callback(data)) {
    catch_exception(tryCatch, exception);
  }
}

// HandleScope
void isolate_handle_scope(Isolate* isolate, size_t data, ::rust::Fn<void(size_t)> callback) {
  v8::HandleScope scope(isolate);
  callback(data);
}

void isolate_escapable_handle_scope(
    Isolate* isolate, size_t data, ::rust::Fn<void(size_t, EscapableHandleScope&)> callback) {
  v8::EscapableHandleScope scope(isolate);
  callback(data, scope);
}

Local escapable_handle_scope_escape(EscapableHandleScope& scope, Local value) {
  return to_ffi(scope.Escape(local_from_ffi<v8::Value>(kj::mv(value))));
}

// Isolate
void isolate_throw_exception(Isolate* isolate, Local exception) {
  if (isolate->IsExecutionTerminating()) return;
  isolate->ThrowException(local_from_ffi<v8::Value>(kj::mv(exception)));
}

void isolate_throw_internal_error(
    Isolate* isolate, ::rust::Str internalMessage, InternalErrorLog log) {
  if (isolate->IsExecutionTerminating()) {
    // Logs the message, but creates no error, since it would not be thrown. See
    // createInternalError() for why the message is copied.
    logInternalMessage(kj::heapString(internalMessage.data(), internalMessage.size()), log);
    return;
  }
  isolate->ThrowException(createInternalError(isolate, internalMessage, log));
}

void isolate_terminate_execution(Isolate* isolate) {
  ::workerd::jsg::IsolateBase::from(isolate).terminateExecution();
}

bool isolate_terminate_execution_now(Isolate* isolate) {
  // Already terminating: the termination is pending, and entering V8 again would run code with it
  // pending, which V8 forbids.
  if (isolate->IsExecutionTerminating()) return true;
  isolate_terminate_execution(isolate);
  // TerminateExecution() only requests the termination; V8 delivers it at its next interrupt
  // check. Running V8 code makes it check at once, as in jsg::Lock::terminateExecutionNow(). The
  // result is empty once the termination is pending; no TryCatch here, so it stays pending.
  //
  // This skips the exceptionPending() check of the shim rules (ffi.h) for an ordinary exception:
  // JSON::Stringify enters through PrepareForExecutionScope, which clears a pending exception, and
  // the termination then takes its place. Replacing the exception is the point here, as it is in
  // jsg::Lock::terminateExecutionNow(), and not entering V8 would leave the termination
  // undelivered, so that JavaScript could catch the exception and run on.
  auto context = isolate->GetCurrentContext();
  KJ_ASSERT(!context.IsEmpty(), "terminating execution now requires an entered context");
  (void)v8::JSON::Stringify(context, v8::String::Empty(isolate));
  return isolate->IsExecutionTerminating();
}

bool isolate_is_execution_terminating(Isolate* isolate) {
  return isolate->IsExecutionTerminating();
}

bool isolate_has_pending_exception(Isolate* isolate) {
  return isolate->HasPendingException();
}

bool isolate_captures_throws_as_rejections(Isolate* isolate) {
  return workerd::jsg::getCaptureThrowsAsRejections(isolate);
}

bool isolate_is_eval_allowed(Isolate* isolate) {
  return ::workerd::jsg::isEvalAllowed(isolate);
}

void isolate_set_allow_eval(Isolate* isolate, bool allow) {
  ::workerd::jsg::setAllowEval(isolate, allow);
}

bool isolate_is_starting_from_snapshot(Isolate* isolate) {
  return ::workerd::jsg::IsolateBase::from(isolate).isStartingFromSnapshot();
}

Local isolate_get_continuation_preserved_embedder_data(Isolate* isolate) {
  return to_ffi(isolate->GetContinuationPreservedEmbedderData().As<v8::Value>());
}

void isolate_set_continuation_preserved_embedder_data(Isolate* isolate, Local value) {
  isolate->SetContinuationPreservedEmbedderData(local_from_ffi<v8::Value>(kj::mv(value)));
}

void ignore_leak(size_t ptr) {
#if KJ_HAS_COMPILER_FEATURE(address_sanitizer) || defined(__SANITIZE_ADDRESS__)
  __lsan_ignore_object(reinterpret_cast<const void*>(ptr));
#endif
}

bool isolate_is_locked(Isolate* isolate) {
  return v8::Locker::IsLocked(isolate);
}

bool isolate_in_context(Isolate* isolate) {
  return isolate->InContext();
}

Local isolate_current_context_global(Isolate* isolate) {
  return to_ffi(isolate->GetCurrentContext()->Global());
}

// ExternalMemory
namespace {

class ExternalMemoryAdjustmentImpl final: public ExternalMemoryAdjustment {
 public:
  explicit ExternalMemoryAdjustmentImpl(::workerd::jsg::ExternalMemoryAdjustment adjustment)
      : adjustment(kj::mv(adjustment)) {}

  ::workerd::jsg::ExternalMemoryAdjustment adjustment;
};

kj::Own<ExternalMemoryAdjustment> wrap(::workerd::jsg::ExternalMemoryAdjustment adjustment) {
  return kj::heap<ExternalMemoryAdjustmentImpl>(kj::mv(adjustment));
}

::workerd::jsg::ExternalMemoryAdjustment& unwrap(ExternalMemoryAdjustment& adjustment) {
  return kj::downcast<ExternalMemoryAdjustmentImpl>(adjustment).adjustment;
}

const ::workerd::jsg::ExternalMemoryAdjustment& unwrap(const ExternalMemoryAdjustment& adjustment) {
  return kj::downcast<const ExternalMemoryAdjustmentImpl>(adjustment).adjustment;
}

// C++ JSG passes an amount on as a ssize_t (an int64_t through IsolateBase), and set() passes
// `amount - getAmount()`, so an amount above SSIZE_MAX would wrap to a fall below zero, which
// throws. Capped, every operand is in range, and the amount still aborts as too large.
size_t capAmount(size_t amount) {
  return kj::min(amount, static_cast<size_t>(std::numeric_limits<ssize_t>::max()));
}

}  // namespace

kj::Arc<ExternalMemoryTarget> isolate_external_memory_target(Isolate* isolate) {
  return ::workerd::jsg::IsolateBase::from(isolate).getExternalMemoryTarget();
}

kj::Own<ExternalMemoryAdjustment> isolate_external_memory_adjustment(
    Isolate* isolate, size_t amount) {
  // The caller holds the lock and has entered the isolate, so maybeDeferAdjustment() reports the
  // amount to V8 at once.
  KJ_DASSERT(v8::Isolate::TryGetCurrent() == isolate);
  return wrap(
      ::workerd::jsg::IsolateBase::from(isolate).getExternalMemoryAdjustment(capAmount(amount)));
}

kj::Own<ExternalMemoryAdjustment> external_memory_target_adjustment(
    ExternalMemoryTarget& target, size_t amount) {
  return wrap(target.getAdjustment(capAmount(amount)));
}

bool external_memory_target_is_isolate_alive(ExternalMemoryTarget& target) {
  return target.isIsolateAlive();
}

int64_t external_memory_target_pending_update_for_test(ExternalMemoryTarget& target) {
  return target.getPendingMemoryUpdateForTest();
}

size_t external_memory_adjustment_amount(const ExternalMemoryAdjustment& adjustment) {
  return unwrap(adjustment).getAmount();
}

void external_memory_adjustment_adjust(ExternalMemoryAdjustment& adjustment, ::rust::isize delta) {
  unwrap(adjustment).adjust(delta);
}

void external_memory_adjustment_set(ExternalMemoryAdjustment& adjustment, size_t amount) {
  unwrap(adjustment).set(capAmount(amount));
}

}  // namespace workerd::rust::jsg
