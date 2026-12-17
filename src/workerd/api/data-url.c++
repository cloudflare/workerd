#include "data-url.h"

#include "simdutf.h"

#include <workerd/util/strings.h>

#include <kj/debug.h>
#include <kj/vector.h>

namespace workerd::api {
namespace {

kj::Array<kj::byte> decodeDataUrlBase64(kj::ArrayPtr<const kj::byte> input) {
  kj::Vector<char> filtered(input.size());

  // DataUrl historically ignored kj::decodeBase64().hadErrors. That decoder skips bytes outside
  // the base64 alphabet, including padding, and decodes the remaining characters. Preserve that
  // permissive behavior before passing the input to simdutf's stricter decoder.
  for (kj::byte c: input) {
    if (isAlpha(c) || isDigit(c) || c == '+' || c == '/') {
      filtered.add(static_cast<char>(c));
    }
  }

  auto base64 = filtered.asPtr();
  // KJ drops a final lone base64 character because it cannot produce a complete byte. simdutf
  // rejects inputs whose length is 1 modulo 4, so trim that character to preserve KJ's result.
  if (base64.size() % 4 == 1) {
    base64 = base64.first(base64.size() - 1);
  }

  if (base64.size() == 0) {
    return nullptr;
  }

  auto size = simdutf::maximal_binary_length_from_base64(base64.begin(), base64.size());
  auto decoded = kj::heapArray<kj::byte>(size);
  // The default loose tail handling preserves KJ's acceptance of unpadded two- and three-character
  // tails and non-zero unused bits.
  auto result = simdutf::base64_to_binary(
      base64.begin(), base64.size(), decoded.asChars().begin(), simdutf::base64_default);
  if (result.error != simdutf::SUCCESS || result.count == 0) {
    return nullptr;
  }
  KJ_ASSERT(result.count <= size);
  return decoded.first(result.count).attach(kj::mv(decoded));
}

// Fast pre-check matching the WHATWG URL spec's leading C0/space trim and ASCII tab/LF/CR
// stripping before scheme parsing, so non-"data:" URLs avoid calling jsg::Url::tryParse().
bool hasDataSchemePrefix(kj::StringPtr url) {
  const char* p = url.begin();
  const char* end = url.end();

  // Per WHATWG URL spec, strip leading C0 control or space (U+0000..U+0020).
  while (p < end && static_cast<unsigned char>(*p) <= 0x20) {
    ++p;
  }

  // Match "data:" case-insensitively, skipping ASCII tab/LF/CR stripped anywhere before parsing.
  static constexpr unsigned char kDataScheme[] = {'d', 'a', 't', 'a', ':'};
  size_t matched = 0;
  while (p < end && matched < sizeof(kDataScheme)) {
    unsigned char c = static_cast<unsigned char>(*p++);
    if (c == '\t' || c == '\n' || c == '\r') {
      continue;
    }
    unsigned char expected = kDataScheme[matched];
    if (expected == ':') {
      if (c != ':') return false;
    } else if ((c | 0x20) != expected) {
      return false;
    }
    ++matched;
  }

  return matched == sizeof(kDataScheme);
}

}  // namespace

kj::Maybe<DataUrl> DataUrl::tryParse(kj::StringPtr url) {
  if (!hasDataSchemePrefix(url)) {
    return kj::none;
  }
  KJ_IF_SOME(parsed, jsg::Url::tryParse(url)) {
    return from(parsed);
  }
  return kj::none;
}

kj::Maybe<DataUrl> DataUrl::from(const jsg::Url& url) {
  if (url.getProtocol() != "data:"_kj) return kj::none;
  auto clone = url.clone(jsg::Url::EquivalenceOption::IGNORE_FRAGMENTS);

  // Remove the "data:" prefix.
  auto href = clone.getHref().slice(5);

  // We scan for the first comma, which separates the MIME type from the data.
  // Per the fetch spec, it doesn't matter if the comma is within a quoted
  // string value in the MIME type... which is fun.

  static const auto isBase64 = [](kj::ArrayPtr<const char> label) -> bool {
    KJ_IF_SOME(pos, label.findLast(';')) {
      auto res = trimLeadingAndTrailingWhitespace(label.slice(pos + 1));
      return res.size() == 6 && (res[0] | 0x20) == 'b' && (res[1] | 0x20) == 'a' &&
          (res[2] | 0x20) == 's' && (res[3] | 0x20) == 'e' && (res[4] == '6') && (res[5] == '4');
    }
    return false;
  };

  static const auto create = [](auto input, auto decoded) {
    KJ_IF_SOME(parsed, MimeType::tryParse(input)) {
      return DataUrl(kj::mv(parsed), kj::mv(decoded));
    } else {
      return DataUrl(MimeType::PLAINTEXT_ASCII.clone(), kj::mv(decoded));
    }
  };

  KJ_IF_SOME(pos, href.findFirst(',')) {
    auto unparsed = href.first(pos);
    auto data = href.slice(pos + 1);

    // We need to trim leading and trailing whitespace from the mimetype
    unparsed = trimLeadingAndTrailingWhitespace(unparsed);

    // Determine if the data is base64 encoded
    kj::Array<kj::byte> decoded = nullptr;
    if (isBase64(unparsed)) {
      unparsed = unparsed.first(KJ_ASSERT_NONNULL(unparsed.findLast(';')));
      decoded = decodeDataUrlBase64(jsg::Url::percentDecode(data.asBytes()));
    } else {
      decoded = jsg::Url::percentDecode(data.asBytes());
    }

    if (unparsed.startsWith(";"_kj)) {
      // If the mime type starts with ;, then the spec tells us to
      // prepend "text/plain" to the mime type.
      auto fixed = kj::str("text/plain", unparsed);
      return create(fixed.asPtr(), kj::mv(decoded));
    }

    return create(unparsed, kj::mv(decoded));
  }

  // If there are no commas, the data: url is invalid.
  return kj::none;
}

}  // namespace workerd::api
