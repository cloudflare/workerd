// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <rust/cxx.h>
#include <unicode/ucnv.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>

namespace workerd::rust::encoding {

static_assert(sizeof(UChar) == sizeof(uint16_t) && alignof(UChar) == alignof(uint16_t),
    "UChar must be layout-compatible with uint16_t");

// RAII wrapper around ICU's UConverter for legacy CJK decoding when text_decoder_cjk_decoder is
// off.
struct IcuConverter {
  UConverter* raw;

  explicit IcuConverter(UConverter* c): raw(c) {}
  ~IcuConverter() {
    if (raw != nullptr) ucnv_close(raw);
  }
  IcuConverter(const IcuConverter&) = delete;
  IcuConverter& operator=(const IcuConverter&) = delete;
};

// Opens an ICU converter for one of the legacy CJK encoding names ("big5", "euc-jp", "euc-kr",
// "gb18030", "iso-2022-jp", "shift_jis"). Returns null on failure.
inline std::unique_ptr<IcuConverter> icu_converter_open(::rust::Str name, bool fatal) {
  char nameBuf[32] = {};
  if (name.size() >= sizeof(nameBuf)) return nullptr;
  std::memcpy(nameBuf, name.data(), name.size());
  nameBuf[name.size()] = '\0';

  UErrorCode status = U_ZERO_ERROR;
  UConverter* raw = ucnv_open(nameBuf, &status);
  if (U_FAILURE(status) || raw == nullptr) {
    if (raw != nullptr) ucnv_close(raw);
    return nullptr;
  }
  if (fatal) {
    status = U_ZERO_ERROR;
    ucnv_setToUCallBack(raw, UCNV_TO_U_CALLBACK_STOP, nullptr, nullptr, nullptr, &status);
    if (U_FAILURE(status)) {
      ucnv_close(raw);
      return nullptr;
    }
  }
  auto* wrapper = new (std::nothrow) IcuConverter(raw);
  if (wrapper == nullptr) {
    ucnv_close(raw);
    return nullptr;
  }
  return std::unique_ptr<IcuConverter>(wrapper);
}

// Runs one step of ucnv_toUnicode on `input` into `output[..outputLen]`, setting
// `readOut` to bytes consumed and `writtenOut` to UTF-16 code units written.
// Returns:
//   0 = complete (resets `cnv` if `flush` is true)
//   1 = output buffer full (U_BUFFER_OVERFLOW_ERROR; caller should grow and retry remaining input)
//   2 = decode error (resets `cnv` if `flush` is true)
inline uint8_t icu_converter_decode_step(IcuConverter& cnv,
    ::rust::Slice<const uint8_t> input,
    uint16_t* output,
    size_t outputLen,
    bool flush,
    size_t& readOut,
    size_t& writtenOut) {
  UErrorCode status = U_ZERO_ERROR;
  static constexpr char DUMMY_IN = 0;
  UChar dummyOut = 0;
  const char* sourceStart = input.empty() ? &DUMMY_IN : reinterpret_cast<const char*>(input.data());
  const char* source = sourceStart;
  const char* sourceLimit = sourceStart + input.size();
  UChar* destStart = outputLen == 0 ? &dummyOut : reinterpret_cast<UChar*>(output);
  UChar* dest = destStart;
  UChar* destLimit = destStart + outputLen;

  ucnv_toUnicode(cnv.raw, &dest, destLimit, &source, sourceLimit, nullptr, flush, &status);
  readOut = static_cast<size_t>(source - sourceStart);
  writtenOut = static_cast<size_t>(dest - destStart);
  if (status == U_BUFFER_OVERFLOW_ERROR) {
    return 1;
  }
  if (flush) {
    ucnv_reset(cnv.raw);
  }
  return U_FAILURE(status) ? 2 : 0;
}

inline void icu_converter_reset(IcuConverter& cnv) {
  ucnv_reset(cnv.raw);
}

}  // namespace workerd::rust::encoding
