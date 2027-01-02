// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
#include "mimetype-js.h"

#include <workerd/util/mimetype/ffi.rs.h>

namespace workerd::api {

namespace ffi = rust::mimetype;

namespace {

::rust::Slice<const uint8_t> bytes(kj::ArrayPtr<const char> s) {
  return {reinterpret_cast<const uint8_t*>(s.begin()), s.size()};
}

kj::ArrayPtr<const char> chars(::rust::Slice<const uint8_t> s) {
  return kj::arrayPtr(reinterpret_cast<const char*>(s.data()), s.size());
}

jsg::JsString readString(jsg::Lock& js, jsg::JsArray list, uint32_t index) {
  auto value = list.get(js, index);
  return JSG_REQUIRE_NONNULL(
      value.tryCast<jsg::JsString>(), TypeError, "a MIME parameter list must hold only strings");
}

char asciiLower(char c) {
  return 'A' <= c && c <= 'Z' ? c + ('a' - 'A') : c;
}

// The ASCII-lowercased `s` as a JS string. `s` is a token, which is ASCII.
jsg::JsString lowercaseStr(jsg::Lock& js, kj::ArrayPtr<const char> s) {
  kj::SmallArray<char, 64> lower(s.size());
  for (size_t i = 0; i < s.size(); i++) {
    lower[i] = asciiLower(s[i]);
  }
  return js.str(lower.asPtr());
}

// A parameter name as written, which hashes and compares ignoring ASCII case, as names do.
struct CaselessName {
  kj::ArrayPtr<const char> chars;

  bool operator==(const CaselessName& other) const {
    if (chars.size() != other.chars.size()) return false;
    for (size_t i = 0; i < chars.size(); i++) {
      if (asciiLower(chars[i]) != asciiLower(other.chars[i])) return false;
    }
    return true;
  }

  // FNV-1a over the lowercased bytes.
  kj::uint hashCode() const {
    kj::uint hash = 2166136261u;
    for (char c: chars) {
      hash = (hash ^ static_cast<unsigned char>(asciiLower(c))) * 16777619u;
    }
    return hash;
  }
};

// Adds the parameters the Rust parser finds to `parts` as MimeType keeps them: the name
// lowercased, and the first value of a name kept.
class JsParamSink final: public ffi::ParamSink {
 public:
  JsParamSink(jsg::Lock& js, kj::Vector<jsg::JsValue>& parts): js(js), parts(parts) {}

  void add(::rust::Slice<const uint8_t> name, ::rust::Slice<const uint8_t> value) override {
    // A name is a slice of the input, which outlives the parse.
    CaselessName key{chars(name)};
    if (names.contains(key)) return;
    names.insert(key);
    parts.add(lowercaseStr(js, key.chars));
    parts.add(js.str(chars(value)));
  }

 private:
  jsg::Lock& js;
  kj::Vector<jsg::JsValue>& parts;
  kj::HashSet<CaselessName> names;
};

// JS strings as UTF-8, written into one buffer, for the Rust serializer.
class Utf8Strings {
 public:
  explicit Utf8Strings(jsg::Lock& js, kj::ArrayPtr<const jsg::JsString> strings)
      : buffer(totalLength(js, strings)),
        slices(strings.size()) {
    // writeInto() can leave part of the buffer untouched for a string corrupted inside the V8
    // sandbox, so the buffer must not hold leftover memory.
    buffer.asPtr().fill(0);
    size_t offset = 0;
    for (size_t i = 0; i < strings.size(); i++) {
      auto written = strings[i].writeInto(js, buffer.asPtr().slice(offset)).written;
      slices[i] = buffer.asPtr().slice(offset, offset + written);
      offset += written;
    }
  }

  ::rust::Slice<const uint8_t> operator[](size_t i) const {
    return bytes(slices[i]);
  }

 private:
  kj::SmallArray<char, 512> buffer;
  kj::SmallArray<kj::ArrayPtr<const char>, 24> slices;

  static size_t totalLength(jsg::Lock& js, kj::ArrayPtr<const jsg::JsString> strings) {
    size_t total = 0;
    for (auto& s: strings) {
      const size_t len = s.utf8Length(js);
      // Every input byte is written to the serialized output, which js.str() rejects above
      // v8::String::kMaxLength. Rejecting here avoids allocating a large buffer only to fail there.
      JSG_REQUIRE(len <= v8::String::kMaxLength && total <= v8::String::kMaxLength - len,
          RangeError, "String is too long for a V8 string");
      total += len;
    }
    return total;
  }
};

// The names and values in `params`, read once. `params` must have an even length and hold an own
// string at every index below its length; reading stops at the first hole or non-string so a
// sparse array with a huge length cannot trigger a large allocation.
kj::Vector<jsg::JsString> readParamStrings(jsg::Lock& js, jsg::JsArray params, size_t extra) {
  const uint32_t count = params.size();
  JSG_REQUIRE(count % 2 == 0, TypeError,
      "a MIME parameter list must have a name and a value for each parameter");
  constexpr size_t kMaxInitialReserve = 64;
  kj::Vector<jsg::JsString> strings(kj::min(extra + count, kMaxInitialReserve));
  for (auto i: kj::zeroTo(count)) {
    JSG_REQUIRE(
        params.hasOwnIndex(js, i), TypeError, "a MIME parameter list must not contain holes");
    strings.add(readString(js, params, i));
  }
  return strings;
}

// Views of the first `views.size()` names and values in `utf8`.
void fillParamViews(kj::ArrayPtr<ffi::Param> views, const Utf8Strings& utf8) {
  for (size_t i = 0; i < views.size(); i++) {
    views[i] = ffi::Param{.name = utf8[2 * i], .value = utf8[2 * i + 1]};
  }
}

// Writes `len` bytes with `write`, which returns how many it wrote, and returns them as a JS
// string.
template <typename Write>
jsg::JsString serializeToJs(jsg::Lock& js, size_t len, Write&& write) {
  JSG_REQUIRE(len <= v8::String::kMaxLength, RangeError, "String is too long for a V8 string");
  kj::SmallArray<char, 256> out(len);
  auto written = write(::rust::Slice<uint8_t>(reinterpret_cast<uint8_t*>(out.begin()), len));
  KJ_ASSERT(written == len, "MIME type serialized to an unexpected length");
  return js.str(out.asPtr());
}

}  // namespace

kj::Maybe<jsg::JsArray> parseMimeTypeToJs(jsg::Lock& js, jsg::JsString input) {
  kj::SmallArray<char, 256> utf8(input.utf8Length(js));
  utf8.asPtr().fill(0);
  auto inputChars = utf8.asPtr().first(input.writeInto(js, utf8.asPtr()).written);

  kj::Vector<jsg::JsValue> parts(8);
  // The type and subtype go first, once the parse finds them; the parameters arrive during it.
  parts.add(js.undefined());
  parts.add(js.undefined());
  JsParamSink sink(js, parts);
  auto essence = ffi::parse(bytes(inputChars), sink);
  if (essence.type_.empty()) return kj::none;
  parts[0] = lowercaseStr(js, chars(essence.type_));
  parts[1] = lowercaseStr(js, chars(essence.subtype));
  return js.arr(parts.asPtr());
}

jsg::JsString serializeMimeTypeFromJs(
    jsg::Lock& js, jsg::JsString type, jsg::JsString subtype, jsg::JsArray params) {
  auto strings = readParamStrings(js, params, 2);
  const size_t paramCount = strings.size() / 2;
  strings.add(type);
  strings.add(subtype);
  Utf8Strings utf8(js, strings);
  kj::SmallArray<ffi::Param, 8> views(paramCount);
  fillParamViews(views, utf8);
  auto typeBytes = utf8[2 * paramCount];
  auto subtypeBytes = utf8[2 * paramCount + 1];
  auto viewSlice = ::rust::Slice<const ffi::Param>(views.begin(), views.size());
  return serializeToJs(
      js, ffi::serialized_len(typeBytes, subtypeBytes, viewSlice), [&](::rust::Slice<uint8_t> out) {
    return ffi::serialize(typeBytes, subtypeBytes, viewSlice, out);
  });
}

jsg::JsString serializeMimeParamsFromJs(jsg::Lock& js, jsg::JsArray params) {
  auto strings = readParamStrings(js, params, 0);
  const size_t paramCount = strings.size() / 2;
  Utf8Strings utf8(js, strings);
  kj::SmallArray<ffi::Param, 8> views(paramCount);
  fillParamViews(views, utf8);
  auto viewSlice = ::rust::Slice<const ffi::Param>(views.begin(), views.size());
  return serializeToJs(js, ffi::params_serialized_len(viewSlice),
      [&](::rust::Slice<uint8_t> out) { return ffi::serialize_params(viewSlice, out); });
}

}  // namespace workerd::api
