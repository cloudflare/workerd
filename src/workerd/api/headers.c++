#include "headers.h"

#include "simdutf.h"

#include <workerd/io/features.h>
#include <workerd/io/io-context.h>
#include <workerd/util/entropy.h>
#include <workerd/util/header-validation.h>
#include <workerd/util/strings.h>

#include <openssl/siphash.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>

namespace workerd::api {

namespace {

#define COMMON_HEADERS(V)                                                                          \
  V(ACCEPT_CHARSET, "accept-charset")                                                              \
  V(ACCEPT_ENCODING, "accept-encoding")                                                            \
  V(ACCEPT_LANGUAGE, "accept-language")                                                            \
  V(ACCEPT_RANGES, "accept-ranges")                                                                \
  V(ACCEPT, "accept")                                                                              \
  V(ACCESS_CONTROL_ALLOW_ORIGIN, "access-control-allow-origin")                                    \
  V(AGE, "age")                                                                                    \
  V(ALLOW, "allow")                                                                                \
  V(AUTHORIZATION, "authorization")                                                                \
  V(CACHE_CONTROL, "cache-control")                                                                \
  V(CONTENT_DISPOSITION, "content-disposition")                                                    \
  V(CONTENT_ENCODING, "content-encoding")                                                          \
  V(CONTENT_LANGUAGE, "content-language")                                                          \
  V(CONTENT_LENGTH, "content-length")                                                              \
  V(CONTENT_LOCATION, "content-location")                                                          \
  V(CONTENT_RANGE, "content-range")                                                                \
  V(CONTENT_TYPE, "content-type")                                                                  \
  V(COOKIE, "cookie")                                                                              \
  V(DATE, "date")                                                                                  \
  V(ETAG, "etag")                                                                                  \
  V(EXPECT, "expect")                                                                              \
  V(EXPIRES, "expires")                                                                            \
  V(FROM, "from")                                                                                  \
  V(HOST, "host")                                                                                  \
  V(IF_MATCH, "if-match")                                                                          \
  V(IF_MODIFIED_SINCE, "if-modified-since")                                                        \
  V(IF_NONE_MATCH, "if-none-match")                                                                \
  V(IF_RANGE, "if-range")                                                                          \
  V(IF_UNMODIFIED_SINCE, "if-unmodified-since")                                                    \
  V(LAST_MODIFIED, "last-modified")                                                                \
  V(LINK, "link")                                                                                  \
  V(LOCATION, "location")                                                                          \
  V(MAX_FORWARDS, "max-forwards")                                                                  \
  V(PROXY_AUTHENTICATE, "proxy-authenticate")                                                      \
  V(PROXY_AUTHORIZATION, "proxy-authorization")                                                    \
  V(RANGE, "range")                                                                                \
  V(REFERER, "referer")                                                                            \
  V(REFRESH, "refresh")                                                                            \
  V(RETRY_AFTER, "retry-after")                                                                    \
  V(SERVER, "server")                                                                              \
  V(SET_COOKIE, "set-cookie")                                                                      \
  V(STRICT_TRANSPORT_SECURITY, "strict-transport-security")                                        \
  V(TRANSFER_ENCODING, "transfer-encoding")                                                        \
  V(USER_AGENT, "user-agent")                                                                      \
  V(VARY, "vary")                                                                                  \
  V(VIA, "via")                                                                                    \
  V(WWW_AUTHENTICATE, "www-authenticate")

// Constexpr array of lowercase common header names (must match CommonHeaderName enum order
// and must be kept in sync with the ordinal values defined in http-over-capnp.capnp). Since
// it is extremely unlikely that those will change often, we hardcode them here for runtime
// efficiency.
constexpr kj::StringPtr COMMON_HEADER_NAMES[] = {nullptr,  // 0: invalid
#define V(_, str) str##_kj,
  COMMON_HEADERS(V)
#undef V
};

static_assert(std::size(COMMON_HEADER_NAMES) == (Headers::MAX_COMMON_HEADER_ID + 1),
    "COMMON_HEADER_NAMES must have an entry for each CommonHeaderName enum value");
static_assert(Headers::MAX_COMMON_HEADER_ID < 64, "commonMask requires <= 63 common headers");
#define V(id, str)                                                                                 \
  static_assert(COMMON_HEADER_NAMES[static_cast<uint>(capnp::CommonHeaderName::id)] == str##_kj);
COMMON_HEADERS(V)
#undef V

inline constexpr kj::StringPtr getCommonHeaderName(uint id) {
  KJ_ASSERT(id > 0 && id <= Headers::MAX_COMMON_HEADER_ID, "Invalid common header ID");
  return COMMON_HEADER_NAMES[id];
}

// Maps ASCII uppercase letters to +32 and everything else to 0, for branch-free ASCII lowercasing.
// clang-format off
constexpr kj::byte CASE_CONVERSION_TABLE[] = {
   0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
   0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
   0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
   0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
   0, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32,
  32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32,  0,  0,  0,  0,  0,
   0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
   0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
   0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
   0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
   0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
   0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
   0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
   0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
   0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
   0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
};
// clang-format on

static_assert(std::numeric_limits<kj::byte>::max() < kj::size(CASE_CONVERSION_TABLE));

constexpr uint32_t FNV_OFFSET_BASIS = 2166136261u;
constexpr uint32_t FNV_PRIME = 16777619u;

// Adds one lowercased byte to an FNV-1a hash.
inline constexpr uint32_t fnvStep(uint32_t hash, uint8_t lower) {
  return (hash ^ lower) * FNV_PRIME;
}

inline constexpr uint32_t fnvFinalize(uint32_t hash) {
  return (hash >> 16) ^ hash;
}

inline constexpr char asciiLower(char c) {
  auto b = static_cast<uint8_t>(c);
  return static_cast<char>(b + CASE_CONVERSION_TABLE[b]);
}

// Case-insensitive equality where `lowerA` is guaranteed lowercase.
constexpr bool strcaseeqLower(kj::StringPtr lowerA, kj::StringPtr b) {
  if (lowerA.size() != b.size()) return false;

  size_t i = 0;
  while (i + sizeof(uint64_t) <= lowerA.size()) {
    uint64_t wa = (static_cast<uint64_t>(static_cast<uint8_t>(lowerA[i + 0])) << 0) |
        (static_cast<uint64_t>(static_cast<uint8_t>(lowerA[i + 1])) << 8) |
        (static_cast<uint64_t>(static_cast<uint8_t>(lowerA[i + 2])) << 16) |
        (static_cast<uint64_t>(static_cast<uint8_t>(lowerA[i + 3])) << 24) |
        (static_cast<uint64_t>(static_cast<uint8_t>(lowerA[i + 4])) << 32) |
        (static_cast<uint64_t>(static_cast<uint8_t>(lowerA[i + 5])) << 40) |
        (static_cast<uint64_t>(static_cast<uint8_t>(lowerA[i + 6])) << 48) |
        (static_cast<uint64_t>(static_cast<uint8_t>(lowerA[i + 7])) << 56);

    uint8_t b0 = b[i + 0];
    uint8_t b1 = b[i + 1];
    uint8_t b2 = b[i + 2];
    uint8_t b3 = b[i + 3];
    uint8_t b4 = b[i + 4];
    uint8_t b5 = b[i + 5];
    uint8_t b6 = b[i + 6];
    uint8_t b7 = b[i + 7];

    uint64_t normalizedB = (static_cast<uint64_t>(b0 + CASE_CONVERSION_TABLE[b0]) << 0) |
        (static_cast<uint64_t>(b1 + CASE_CONVERSION_TABLE[b1]) << 8) |
        (static_cast<uint64_t>(b2 + CASE_CONVERSION_TABLE[b2]) << 16) |
        (static_cast<uint64_t>(b3 + CASE_CONVERSION_TABLE[b3]) << 24) |
        (static_cast<uint64_t>(b4 + CASE_CONVERSION_TABLE[b4]) << 32) |
        (static_cast<uint64_t>(b5 + CASE_CONVERSION_TABLE[b5]) << 40) |
        (static_cast<uint64_t>(b6 + CASE_CONVERSION_TABLE[b6]) << 48) |
        (static_cast<uint64_t>(b7 + CASE_CONVERSION_TABLE[b7]) << 56);

    if (wa != normalizedB) return false;
    i += sizeof(uint64_t);
  }

  for (; i < lowerA.size(); ++i) {
    if (lowerA[i] != asciiLower(b[i])) return false;
  }
  return true;
}

// Case-insensitive FNV-1a hash (used at compile time for the common header table).
constexpr uint32_t caseInsensitiveHash(kj::StringPtr name) {
  uint32_t hash = FNV_OFFSET_BASIS;
  for (unsigned char b: name) {
    hash = fnvStep(hash, b + CASE_CONVERSION_TABLE[b]);
  }
  return fnvFinalize(hash);
}

constexpr size_t HEADER_MAP_SIZE = 512;

struct HeaderHashTable final {
  struct Entry {
    kj::StringPtr name;
    uint16_t id = 0;
  };

  Entry entries[HEADER_MAP_SIZE] = {};
  uint32_t commonHashes[Headers::MAX_COMMON_HEADER_ID + 1] = {};

  size_t kMaxEntrySize = 0;
  size_t kMinEntrySize = kj::maxValue;

  constexpr HeaderHashTable() {
    for (uint16_t i = 1; i <= Headers::MAX_COMMON_HEADER_ID; ++i) {
      auto name = COMMON_HEADER_NAMES[i];
      uint32_t h = caseInsensitiveHash(name);
      size_t slot = h % HEADER_MAP_SIZE;
      entries[slot] = {name, i};
      commonHashes[i] = h;
      kMaxEntrySize = std::max(kMaxEntrySize, name.size());
      kMinEntrySize = std::min(kMinEntrySize, name.size());
    }
  }

  inline constexpr uint16_t find(kj::StringPtr name, uint32_t h) const {
    if (name.size() < kMinEntrySize || name.size() > kMaxEntrySize) {
      return 0;
    }
    size_t slot = h % HEADER_MAP_SIZE;
    const auto& entry = entries[slot];
    if (entry.id != 0 && strcaseeqLower(entry.name, name)) {
      return entry.id;
    }
    return 0;
  }

  constexpr uint16_t find(kj::StringPtr name) const {
    return find(name, caseInsensitiveHash(name));
  }

  constexpr bool isPerfectTest() const {
    for (uint i = 1; i <= Headers::MAX_COMMON_HEADER_ID; ++i) {
      auto name = COMMON_HEADER_NAMES[i];
      size_t slot = caseInsensitiveHash(name) % HEADER_MAP_SIZE;
      if (entries[slot].id != i) return false;
      if (!strcaseeqLower(entries[slot].name, name)) return false;
    }
    return true;
  }

  constexpr bool isLowerTest() const {
    for (uint i = 1; i <= Headers::MAX_COMMON_HEADER_ID; ++i) {
      auto name = COMMON_HEADER_NAMES[i];
      for (char c: name) {
        if ('A' <= c && c <= 'Z') return false;
      }
    }
    return true;
  }
};

constexpr HeaderHashTable HEADER_HASH_TABLE;
static_assert(HEADER_HASH_TABLE.kMaxEntrySize == 27);
static_assert(HEADER_HASH_TABLE.kMinEntrySize == 3);
static_assert(HEADER_HASH_TABLE.isPerfectTest());
static_assert(HEADER_HASH_TABLE.isLowerTest());
static_assert(HEADER_HASH_TABLE.find("accept-charset"_kj) == 1);
static_assert(HEADER_HASH_TABLE.find("AcCePt-ChArSeT"_kj) == 1);
static_assert(std::size(COMMON_HEADER_NAMES) == (Headers::MAX_COMMON_HEADER_ID + 1));

// Maps each byte to its ASCII lowercase value if it is a valid HTTP token character, or 0 if not.
// Lets validateAndResolveName() validate and hash in a single pass over `name`.
constexpr std::array<uint8_t, 256> makeTokenLowerTable() {
  std::array<uint8_t, 256> t{};
  for (uint i = 0; i < 256; ++i) {
    char c = static_cast<char>(i);
    if (util::isHttpTokenChar(c)) {
      t[i] = static_cast<uint8_t>(i + CASE_CONVERSION_TABLE[i]);
    }
  }
  return t;
}
constexpr auto TOKEN_LOWER_TABLE = makeTokenLowerTable();

struct ResolvedName {
  uint16_t commonId;
  uint32_t hash;
};

// Validates `name` as an HTTP token and resolves its common ID and 32-bit case-insensitive hash
// in a single pass, without allocating a lowercased copy.
inline ResolvedName validateAndResolveName(kj::StringPtr name) {
  uint32_t hash = FNV_OFFSET_BASIS;
  const auto* p = reinterpret_cast<const uint8_t*>(name.begin());
  size_t len = name.size();
  for (size_t i = 0; i < len; ++i) {
    uint8_t lower = TOKEN_LOWER_TABLE[p[i]];
    JSG_REQUIRE(lower != 0, TypeError, "Invalid header name.");
    hash = fnvStep(hash, lower);
  }
  hash = fnvFinalize(hash);
  if (uint16_t commonId = HEADER_HASH_TABLE.find(name, hash)) {
    KJ_DASSERT(commonId > 0 && commonId <= Headers::MAX_COMMON_HEADER_ID);
    return {commonId, hash};
  }
  return {0, hash};
}

void maybeWarnIfBadHeaderString(kj::StringPtr name, kj::StringPtr str) {
  KJ_IF_SOME(context, IoContext::tryCurrent()) {
    if (context.hasWarningHandler()) {
      if (!simdutf::validate_ascii(str.begin(), str.size())) {
        // The string contains non-ASCII characters. While any 8-bit value is technically valid
        // in HTTP headers, we encode header strings as UTF-8, so we want to warn the user that
        // their header name/value may not be what they may expect based on what browsers do.
        auto utf8Hex = kj::strArray(
            KJ_MAP(b, str) { return kj::str("\\x", kj::hex(static_cast<kj::byte>(b))); }, "");
        context.logWarning(kj::str("A header value for \"", name,
            "\" contains non-ASCII "
            "characters: \"",
            str, "\" (raw bytes: \"", utf8Hex,
            "\"). As a quirk to support Unicode, we are encoding "
            "values as UTF-8 in the header, but in a browser this would likely result in a "
            "TypeError exception. Consider encoding this string in ASCII for compatibility with "
            "browser implementations of the Fetch specification."));
      }
    }
  }
}

// Left- and right-trim HTTP whitespace from `value`, validate, and warn if non-ASCII.
// Returns an ArrayPtr view into `value` (trimmed views are not NUL-terminated; Storage::appendText
// copies the bytes and appends a NUL terminator).
kj::ArrayPtr<const char> normalizeHeaderValueView(kj::StringPtr name, kj::StringPtr value) {
  if (value.size() == 0) {
    return value;
  }

  const char* begin = value.begin();
  const char* end = value.end();

  while (begin < end && util::isHttpWhitespace(*begin)) {
    ++begin;
  }
  while (begin < end && util::isHttpWhitespace(*(end - 1))) {
    --end;
  }

  size_t newSize = end - begin;
  if (newSize == value.size()) {
    JSG_REQUIRE(workerd::util::isValidHeaderValue(value), TypeError, "Invalid header value.");
    maybeWarnIfBadHeaderString(name, value);
    return value;
  }

  auto trimmed = kj::ArrayPtr<const char>(begin, newSize);
  JSG_REQUIRE(workerd::util::isValidHeaderValue(trimmed), TypeError, "Invalid header value.");
  maybeWarnIfBadHeaderString(name, value);
  return trimmed;
}

// Case-insensitive hash that places header names in Headers::Storage's index. Names can come from a
// remote peer, and it is easy to find any number of names with the same FNV-1a hash, which would
// all probe the same slots. SipHash with a random per-process key makes slots unpredictable.
//
// Not inlined, so lookups in header sets too small for an index don't pay for its stack buffer.
KJ_NOINLINE uint64_t keyedNameHash(kj::StringPtr name) {
  static const std::array<uint64_t, 2> key = [] {
    std::array<uint64_t, 2> result;
    getEntropy(kj::asBytes(result));
    return result;
  }();

  KJ_STACK_ARRAY(kj::byte, lower, name.size(), 256, 256);
  for (size_t i = 0; i < name.size(); ++i) {
    lower[i] = static_cast<kj::byte>(asciiLower(name[i]));
  }
  return SIPHASH_24(key.data(), lower.begin(), lower.size());
}

constexpr uint32_t NONE_INDEX = std::numeric_limits<uint32_t>::max();
constexpr uint32_t SLOT_EMPTY = 0;
constexpr uint32_t SLOT_TOMBSTONE = std::numeric_limits<uint32_t>::max();

}  // namespace

// =======================================================================================
// Headers::Storage
//
// Compact, atomically refcounted copy-on-write storage shared across copies of a Headers object
// (including snapshotClone() and unwrapped copies destroyed without the isolate lock).
//
// Each distinct header name has one head entry (`isHead`). Duplicate values for the same name are
// linked in insertion order through `nextSame`, and the head maintains `tailSame` so `append()` is
// O(1) even for many duplicates of one header (e.g. Set-Cookie). All entries in a group share the
// head's `(nameOffset, nameLen)` so the first spelling seen is preserved.
//
// Above INDEX_THRESHOLD entries, `indexSlots` maps each distinct header name to `headIndex + 1`,
// keeping lookup, set, append, and delete O(1) per distinct name (and O(k) to read/delete a name
// with k values). Live names and tombstones together fill at most half the slots, and a name's slot
// comes from keyedNameHash(), so probes stay short whatever the names are, and always reach an empty
// slot. Slot order differs between processes, so nothing observable may depend on it.

struct Headers::Storage final: public kj::AtomicRefcounted {
  struct Entry {
    uint32_t nameOffset;
    uint32_t nameLen;  // 0 => default lowercase spelling of commonId (or "" if commonId == 0)
    uint32_t valueOffset;
    uint32_t valueLen;  // 0 => empty string ""_kj
    uint32_t hash;      // case-insensitive FNV-1a hash, to skip most name comparisons
    uint32_t nextSame;  // next entry index with the same name, or NONE_INDEX
    uint32_t tailSame;  // valid on head entries: last entry index with the same name
    uint16_t commonId;  // 0 = uncommon, 1..MAX_COMMON_HEADER_ID = CommonHeaderName
    bool isHead;        // first entry of its name; false on duplicates and deleted entries
  };
  static_assert(sizeof(Entry) == 32);

  // Above this distinct-header or entry count, `indexSlots` is populated so lookups by name and
  // appends stay O(1) per distinct name without penalizing typical requests.
  static constexpr size_t INDEX_THRESHOLD = 64;

  // Bit `id` (1..MAX_COMMON_HEADER_ID) is set iff a live group has `commonId == id`.
  uint64_t commonMask = 0;

  // Backing arena holding NUL-terminated names and values. Entries hold integer offsets into
  // `text`, so growing `text` never invalidates them.
  kj::Vector<char> text;
  kj::Vector<Entry> entries;

  size_t liveCount = 0;
  size_t distinctCount = 0;
  size_t deadEntries = 0;
  size_t deadBytes = 0;

  // Open-addressed hash table storing ONE slot per distinct live header name (`headIndex + 1`),
  // SLOT_EMPTY (0), or SLOT_TOMBSTONE. Empty (0 bytes allocated) for typical header sets.
  kj::Array<uint32_t> indexSlots;
  size_t tombstones = 0;

  kj::StringPtr namePtr(const Entry& e) const {
    if (e.nameLen == 0) {
      return e.commonId != 0 ? getCommonHeaderName(e.commonId) : ""_kj;
    }
    return kj::StringPtr(text.begin() + e.nameOffset, e.nameLen);
  }

  kj::StringPtr valuePtr(const Entry& e) const {
    if (e.valueLen == 0) {
      return ""_kj;
    }
    return kj::StringPtr(text.begin() + e.valueOffset, e.valueLen);
  }

  // The most bytes a header can take up in `text`: its name and value, each with a NUL.
  static size_t maxTextBytes(kj::StringPtr name, kj::StringPtr value) {
    return name.size() + value.size() + 2;
  }

  void reserve(size_t entryCount, size_t textBytes) {
    entries.reserve(entryCount);
    text.reserve(textBytes);
  }

  uint32_t appendText(kj::ArrayPtr<const char> s) {
    if (s.size() == 0) {
      return 0;
    }
    KJ_REQUIRE(s.size() < std::numeric_limits<uint32_t>::max() - text.size(),
        "Headers storage exceeded maximum size");
    uint32_t offset = static_cast<uint32_t>(text.size());
    text.resize(offset + s.size() + 1);
    memcpy(text.begin() + offset, s.begin(), s.size());
    text[offset + s.size()] = '\0';
    return offset;
  }

  bool headMatches(const Entry& e, uint16_t commonId, uint32_t hash, kj::StringPtr name) const {
    if (commonId != 0) {
      return e.commonId == commonId;
    }
    return e.commonId == 0 && e.hash == hash && e.nameLen == name.size() &&
        (e.nameLen == 0 || strcaseeq(namePtr(e), name));
  }

  // The slot where probing for a name starts. `name` is ignored for a common header.
  size_t firstSlot(uint16_t commonId, kj::StringPtr name) const {
    return keyedNameHash(commonId != 0 ? getCommonHeaderName(commonId) : name) &
        (indexSlots.size() - 1);
  }

  void indexInsertHead(uint32_t headIdx) {
    const auto& head = entries[headIdx];
    size_t mask = indexSlots.size() - 1;
    size_t slot = firstSlot(head.commonId, namePtr(head));
    while (indexSlots[slot] != SLOT_EMPTY && indexSlots[slot] != SLOT_TOMBSTONE) {
      slot = (slot + 1) & mask;
    }
    if (indexSlots[slot] == SLOT_TOMBSTONE) {
      --tombstones;
    }
    indexSlots[slot] = headIdx + 1;
  }

  void rebuildIndex() {
    tombstones = 0;
    // Leave at least a third of the usable slots free. Sizing for exactly half full would make
    // every later delete and append of a name rebuild the index again.
    size_t cap = 128;
    while (cap < distinctCount * 3) {
      cap *= 2;
    }
    indexSlots = kj::heapArray<uint32_t>(cap);
    indexSlots.asPtr().fill(SLOT_EMPTY);
    for (uint32_t i = 0; i < entries.size(); ++i) {
      if (entries[i].isHead) {
        indexInsertHead(i);
      }
    }
  }

  // findHead() for storage that has an index. Records the slot containing the head in `outSlot`, if
  // provided. Not inlined, to keep the scan of small header sets in findHead() tight.
  KJ_NOINLINE kj::Maybe<uint32_t> findIndexedHead(
      uint16_t commonId, uint32_t hash, kj::StringPtr name, size_t* outSlot) const {
    size_t mask = indexSlots.size() - 1;
    size_t slot = firstSlot(commonId, name);
    while (true) {
      uint32_t raw = indexSlots[slot];
      if (raw == SLOT_EMPTY) {
        return kj::none;
      }
      if (raw != SLOT_TOMBSTONE) {
        uint32_t idx = raw - 1;
        if (headMatches(entries[idx], commonId, hash, name)) {
          if (outSlot != nullptr) *outSlot = slot;
          return idx;
        }
      }
      slot = (slot + 1) & mask;
    }
  }

  // Finds the group head index for `(commonId, hash, name)`, or kj::none if absent.
  // If `outSlot` is provided and `indexSlots` is active, records the slot containing the head.
  kj::Maybe<uint32_t> findHead(
      uint16_t commonId, uint32_t hash, kj::StringPtr name, size_t* outSlot = nullptr) const {
    if (commonId != 0 && (commonMask & (1ull << commonId)) == 0) {
      return kj::none;
    }

    if (indexSlots.size() > 0) {
      return findIndexedHead(commonId, hash, name, outSlot);
    }

    for (uint32_t i = 0; i < entries.size(); ++i) {
      const auto& e = entries[i];
      if (e.isHead && headMatches(e, commonId, hash, name)) {
        return i;
      }
    }
    return kj::none;
  }

  bool hasMatch(uint16_t commonId, uint32_t hash, kj::StringPtr name) const {
    if (commonId != 0) {
      return (commonMask & (1ull << commonId)) != 0;
    }
    return findHead(0, hash, name) != kj::none;
  }

  kj::String joinChain(uint32_t headIdx) const {
    uint32_t second = entries[headIdx].nextSame;
    if (second == NONE_INDEX) {
      return kj::str(valuePtr(entries[headIdx]));
    }
    size_t total = entries[headIdx].valueLen;
    for (uint32_t idx = second; idx != NONE_INDEX; idx = entries[idx].nextSame) {
      total += 2 + entries[idx].valueLen;
    }
    auto out = kj::heapString(total);
    char* dst = out.begin();
    auto first = valuePtr(entries[headIdx]);
    if (first.size() > 0) {
      memcpy(dst, first.begin(), first.size());
      dst += first.size();
    }
    for (uint32_t idx = second; idx != NONE_INDEX; idx = entries[idx].nextSame) {
      dst[0] = ',';
      dst[1] = ' ';
      dst += 2;
      auto v = valuePtr(entries[idx]);
      if (v.size() > 0) {
        memcpy(dst, v.begin(), v.size());
        dst += v.size();
      }
    }
    return out;
  }

  kj::Maybe<kj::String> getJoined(uint16_t commonId, uint32_t hash, kj::StringPtr name) const {
    return findHead(commonId, hash, name).map([&](uint32_t headIdx) { return joinChain(headIdx); });
  }

  void appendEntry(
      uint16_t commonId, uint32_t hash, kj::StringPtr name, kj::ArrayPtr<const char> value) {
    uint32_t valueOffset = value.size() > 0 ? appendText(value) : 0;
    uint32_t valueLen = static_cast<uint32_t>(value.size());
    uint32_t newIdx = static_cast<uint32_t>(entries.size());

    KJ_IF_SOME(headIdx, findHead(commonId, hash, name)) {
      uint32_t nameOffset = entries[headIdx].nameOffset;
      uint32_t nameLen = entries[headIdx].nameLen;
      uint32_t oldTail = entries[headIdx].tailSame;
      entries.add(Entry{
        .nameOffset = nameOffset,
        .nameLen = nameLen,
        .valueOffset = valueOffset,
        .valueLen = valueLen,
        .hash = hash,
        .nextSame = NONE_INDEX,
        .tailSame = NONE_INDEX,
        .commonId = commonId,
        .isHead = false,
      });
      entries[oldTail].nextSame = newIdx;
      entries[headIdx].tailSame = newIdx;
      ++liveCount;
      if (indexSlots.size() == 0 && entries.size() > INDEX_THRESHOLD) {
        rebuildIndex();
      }
      return;
    }

    appendNewHead(commonId, hash, name, valueOffset, valueLen);
  }

  void appendNewHead(uint16_t commonId,
      uint32_t hash,
      kj::StringPtr name,
      uint32_t valueOffset,
      uint32_t valueLen) {
    uint32_t nameOffset = 0;
    uint32_t nameLen = 0;
    if (commonId != 0 && name == getCommonHeaderName(commonId)) {
      nameOffset = 0;
      nameLen = 0;
    } else if (name.size() > 0) {
      nameOffset = appendText(name);
      nameLen = static_cast<uint32_t>(name.size());
    }

    uint32_t newIdx = static_cast<uint32_t>(entries.size());
    entries.add(Entry{
      .nameOffset = nameOffset,
      .nameLen = nameLen,
      .valueOffset = valueOffset,
      .valueLen = valueLen,
      .hash = hash,
      .nextSame = NONE_INDEX,
      .tailSame = newIdx,
      .commonId = commonId,
      .isHead = true,
    });
    if (commonId != 0) {
      commonMask |= (1ull << commonId);
    }
    ++liveCount;
    ++distinctCount;

    if (indexSlots.size() > 0) {
      if ((distinctCount + tombstones) * 2 > indexSlots.size()) {
        rebuildIndex();
      } else {
        indexInsertHead(newIdx);
      }
    } else if (entries.size() > INDEX_THRESHOLD) {
      rebuildIndex();
    }
  }

  void setEntry(
      uint16_t commonId, uint32_t hash, kj::StringPtr name, kj::ArrayPtr<const char> value) {
    uint32_t newValueOffset = value.size() > 0 ? appendText(value) : 0;
    uint32_t newValueLen = static_cast<uint32_t>(value.size());

    KJ_IF_SOME(headIdx, findHead(commonId, hash, name)) {
      auto& head = entries[headIdx];
      if (head.valueLen > 0) {
        deadBytes += head.valueLen + 1;
      }
      head.valueOffset = newValueOffset;
      head.valueLen = newValueLen;

      uint32_t dup = head.nextSame;
      head.nextSame = NONE_INDEX;
      head.tailSame = headIdx;
      while (dup != NONE_INDEX) {
        auto& d = entries[dup];
        uint32_t next = d.nextSame;
        if (d.valueLen > 0) {
          deadBytes += d.valueLen + 1;
        }
        d.nextSame = NONE_INDEX;
        --liveCount;
        ++deadEntries;
        dup = next;
      }
      maybeCompact();
      return;
    }

    appendNewHead(commonId, hash, name, newValueOffset, newValueLen);
  }

  void deleteAtHead(uint32_t headIdx, size_t slot) {
    uint16_t commonId = entries[headIdx].commonId;
    if (entries[headIdx].nameLen > 0) {
      deadBytes += entries[headIdx].nameLen + 1;
    }
    uint32_t idx = headIdx;
    while (idx != NONE_INDEX) {
      auto& e = entries[idx];
      uint32_t next = e.nextSame;
      if (e.valueLen > 0) {
        deadBytes += e.valueLen + 1;
      }
      e.isHead = false;
      e.nextSame = NONE_INDEX;
      e.tailSame = NONE_INDEX;
      --liveCount;
      ++deadEntries;
      idx = next;
    }
    --distinctCount;
    if (commonId != 0) {
      commonMask &= ~(1ull << commonId);
    }
    if (indexSlots.size() > 0) {
      indexSlots[slot] = SLOT_TOMBSTONE;
      ++tombstones;
    }
    maybeCompact();
  }

  bool deleteEntries(uint16_t commonId, uint32_t hash, kj::StringPtr name) {
    size_t slot = 0;
    KJ_IF_SOME(headIdx, findHead(commonId, hash, name, &slot)) {
      deleteAtHead(headIdx, slot);
      return true;
    }
    return false;
  }

  void maybeCompact() {
    bool tooManyDeadEntries = deadEntries > entries.size() / 2 && entries.size() > 32;
    bool tooManyDeadBytes = deadBytes > text.size() / 2 && text.size() > 1024;
    if (tooManyDeadEntries || tooManyDeadBytes) {
      auto compacted = cloneCompacted();
      text = kj::mv(compacted->text);
      entries = kj::mv(compacted->entries);
      indexSlots = kj::mv(compacted->indexSlots);
      liveCount = compacted->liveCount;
      distinctCount = compacted->distinctCount;
      deadEntries = 0;
      deadBytes = 0;
      tombstones = 0;
    }
  }

  kj::Own<Storage> cloneCompacted() const {
    auto dst = kj::atomicRefcounted<Storage>();
    dst->commonMask = commonMask;
    dst->liveCount = liveCount;
    dst->distinctCount = distinctCount;
    dst->entries.reserve(liveCount);

    if (deadEntries == 0 && deadBytes == 0) {
      dst->entries.addAll(entries);
      dst->text.addAll(text);
      // Every entry keeps its position, so the index stays valid as it is.
      if (indexSlots.size() > 0) {
        dst->indexSlots = kj::heapArray<uint32_t>(indexSlots.asPtr());
        dst->tombstones = tombstones;
      }
      return dst;
    }

    size_t liveTextEstimate = text.size() > deadBytes ? (text.size() - deadBytes) : 0;
    dst->text.reserve(liveTextEstimate);

    // Walk every live group head and copy its name once, then its values in insertion order.
    for (const auto& head: entries) {
      if (!head.isHead) continue;
      uint32_t newNameOffset = head.nameLen > 0 ? dst->appendText(namePtr(head)) : 0;
      uint32_t newHeadIdx = static_cast<uint32_t>(dst->entries.size());
      uint32_t prevNewIdx = NONE_INDEX;

      uint32_t headIdx = static_cast<uint32_t>(&head - entries.begin());
      for (uint32_t idx = headIdx; idx != NONE_INDEX; idx = entries[idx].nextSame) {
        const auto& e = entries[idx];
        uint32_t newValueOffset = e.valueLen > 0 ? dst->appendText(valuePtr(e)) : 0;
        uint32_t curNewIdx = static_cast<uint32_t>(dst->entries.size());
        dst->entries.add(Entry{
          .nameOffset = newNameOffset,
          .nameLen = head.nameLen,
          .valueOffset = newValueOffset,
          .valueLen = e.valueLen,
          .hash = head.hash,
          .nextSame = NONE_INDEX,
          .tailSame = curNewIdx,
          .commonId = head.commonId,
          .isHead = prevNewIdx == NONE_INDEX,
        });
        if (prevNewIdx != NONE_INDEX) {
          dst->entries[prevNewIdx].nextSame = curNewIdx;
        }
        prevNewIdx = curNewIdx;
      }
      dst->entries[newHeadIdx].tailSame = prevNewIdx;
    }

    if (dst->entries.size() > INDEX_THRESHOLD) {
      dst->rebuildIndex();
    }
    return dst;
  }

  kj::StringPtr jsgGetMemoryName() const {
    return "HeadersStorage"_kjc;
  }
  size_t jsgGetMemorySelfSize() const {
    return sizeof(Storage);
  }
  void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const {
    tracker.trackFieldWithSize("text", text.capacity());
    tracker.trackFieldWithSize("entries", entries.capacity() * sizeof(Entry));
    if (indexSlots.size() > 0) {
      tracker.trackFieldWithSize("indexSlots", indexSlots.size() * sizeof(uint32_t));
    }
  }
};

Headers::Storage& Headers::ensureMutableStorage() {
  KJ_IF_SOME(s, storage) {
    if (s->isShared()) {
      auto copy = s->cloneCompacted();
      auto* raw = copy.get();
      storage = kj::mv(copy);
      return *raw;
    }
    // Exclusive owner (isShared() uses ACQUIRE): safe to mutate in place.
    return const_cast<Storage&>(*s);
  } else {
    auto created = kj::atomicRefcounted<Storage>();
    auto* raw = created.get();
    storage = kj::mv(created);
    return *raw;
  }
}

// =======================================================================================
// Headers constructors & lifecycle

Headers::Headers(): guard(Guard::NONE) {}
Headers::Headers(Guard guard): guard(guard) {}
Headers::~Headers() noexcept(false) = default;

Headers::Headers(jsg::Lock& js, jsg::Dict<kj::String, kj::String> dict): guard(Guard::NONE) {
  if (dict.fields.size() == 0) {
    return;
  }
  auto owned = kj::atomicRefcounted<Storage>();
  auto& s = *owned;
  size_t textBytes = 0;
  for (const auto& field: dict.fields) {
    textBytes += Storage::maxTextBytes(field.name, field.value);
  }
  s.reserve(dict.fields.size(), textBytes);
  for (auto& field: dict.fields) {
    auto normalized = normalizeHeaderValueView(field.name, field.value);
    auto resolved = validateAndResolveName(field.name);
    s.appendEntry(resolved.commonId, resolved.hash, field.name, normalized);
  }
  storage = kj::mv(owned);
}

Headers::Headers(jsg::Lock& js, const Headers& other): guard(Guard::NONE) {
  KJ_IF_SOME(s, other.storage) {
    storage = kj::atomicAddRef(*s);
  }
}

Headers::Headers(jsg::Lock& js, const kj::HttpHeaders& other, Guard guard): guard(guard) {
  size_t count = 0;
  size_t textBytes = 0;
  other.forEach([&](kj::StringPtr name, kj::StringPtr value) {
    ++count;
    textBytes += Storage::maxTextBytes(name, value);
  });
  if (count == 0) {
    return;
  }

  auto owned = kj::atomicRefcounted<Storage>();
  auto& s = *owned;
  s.reserve(count, textBytes);
  // The values were already normalized and validated when they were added to `other`.
  other.forEach([&](kj::StringPtr name, kj::StringPtr value) {
    auto resolved = validateAndResolveName(name);
    s.appendEntry(resolved.commonId, resolved.hash, name, value);
  });
  storage = kj::mv(owned);
}

jsg::Ref<Headers> Headers::clone(jsg::Lock& js) const {
  auto result = js.alloc<Headers>(js, *this);
  result->guard = guard;
  return kj::mv(result);
}

kj::Maybe<kj::Own<jsg::Wrappable>> Headers::snapshotClone() const {
  auto clone = kj::refcounted<Headers>();
  clone->guard = guard;
  KJ_IF_SOME(s, storage) {
    clone->storage = kj::atomicAddRef(*s);
  }
  return ownAsWrappable(kj::mv(clone));
}

// =======================================================================================
// Export & iteration

void Headers::shallowCopyTo(kj::HttpHeaders& out) {
  KJ_IF_SOME(s, storage) {
    if (s->liveCount == 0) return;
    if (s->liveCount == 1 && s->entries.size() == 1) {
      const auto& e = s->entries[0];
      out.addPtrPtr(s->namePtr(e), s->valuePtr(e));
      return;
    }

    // Emit common headers in CommonHeaderName ID order (preserving insertion order per ID),
    // then uncommon headers stably sorted by their preserved first-seen spelling (for
    // reproducibility across tests).
    uint32_t commonHeads[MAX_COMMON_HEADER_ID + 1] = {};  // stores headIdx + 1, 0 = absent

    struct UncommonGroup {
      kj::StringPtr name;
      uint32_t headIdx = 0;
    };
    constexpr size_t STACK_CAP = 64;
    UncommonGroup stackUncommon[STACK_CAP] = {};
    kj::Vector<UncommonGroup> heapUncommon;
    size_t uncommonCount = 0;

    for (uint32_t i = 0; i < s->entries.size(); ++i) {
      const auto& e = s->entries[i];
      if (!e.isHead) continue;
      if (e.commonId != 0) {
        commonHeads[e.commonId] = i + 1;
      } else {
        UncommonGroup ug{s->namePtr(e), i};
        if (!heapUncommon.empty()) {
          heapUncommon.add(ug);
        } else if (uncommonCount < STACK_CAP) {
          stackUncommon[uncommonCount] = ug;
        } else {
          heapUncommon.reserve(s->distinctCount);
          for (const auto& existing: stackUncommon) {
            heapUncommon.add(existing);
          }
          heapUncommon.add(ug);
        }
        ++uncommonCount;
      }
    }

    uint64_t mask = s->commonMask;
    while (mask != 0) {
      uint id = static_cast<uint>(std::countr_zero(mask));
      mask &= mask - 1;
      uint32_t idx = commonHeads[id] - 1;
      kj::StringPtr name = s->namePtr(s->entries[idx]);
      while (idx != NONE_INDEX) {
        out.addPtrPtr(name, s->valuePtr(s->entries[idx]));
        idx = s->entries[idx].nextSame;
      }
    }

    if (uncommonCount > 0) {
      kj::ArrayPtr<UncommonGroup> uncommon =
          !heapUncommon.empty() ? heapUncommon.asPtr() : kj::arrayPtr(stackUncommon, uncommonCount);
      if (uncommon.size() > 1) {
        std::stable_sort(uncommon.begin(), uncommon.end(),
            [](const UncommonGroup& a, const UncommonGroup& b) { return a.name < b.name; });
      }
      for (const auto& g: uncommon) {
        for (uint32_t idx = g.headIdx; idx != NONE_INDEX; idx = s->entries[idx].nextSame) {
          out.addPtrPtr(g.name, s->valuePtr(s->entries[idx]));
        }
      }
    }
  }
}

kj::Array<Headers::DisplayedHeader> Headers::getDisplayedHeaders(jsg::Lock& js) {
  KJ_IF_SOME(s, storage) {
    if (s->liveCount == 0) {
      return nullptr;
    }

    bool separateSetCookie = FeatureFlags::get(js).getHttpHeadersGetSetCookie();
    constexpr uint SET_COOKIE_ID = static_cast<uint>(capnp::CommonHeaderName::SET_COOKIE);

    if (s->liveCount == 1 && s->entries.size() == 1) {
      const auto& e = s->entries[0];
      kj::String key =
          e.commonId != 0 ? kj::str(getCommonHeaderName(e.commonId)) : toLower(s->namePtr(e));
      auto ret = kj::heapArray<DisplayedHeader>(1);
      ret[0] = DisplayedHeader{.key = kj::mv(key), .value = kj::str(s->valuePtr(e))};
      return ret;
    }

    kj::Vector<DisplayedHeader> vec(s->distinctCount);
    for (uint32_t i = 0; i < s->entries.size(); ++i) {
      const auto& e = s->entries[i];
      if (!e.isHead) continue;
      if (e.commonId != 0) {
        auto name = getCommonHeaderName(e.commonId);
        if (separateSetCookie && e.commonId == SET_COOKIE_ID) {
          for (uint32_t idx = i; idx != NONE_INDEX; idx = s->entries[idx].nextSame) {
            vec.add(DisplayedHeader{
              .key = kj::str(name),
              .value = kj::str(s->valuePtr(s->entries[idx])),
            });
          }
        } else {
          vec.add(DisplayedHeader{
            .key = kj::str(name),
            .value = s->joinChain(i),
          });
        }
      } else {
        vec.add(DisplayedHeader{
          .key = toLower(s->namePtr(e)),
          .value = s->joinChain(i),
        });
      }
    }

    auto ret = vec.releaseAsArray();
    std::stable_sort(
        ret.begin(), ret.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    return kj::mv(ret);
  }
  return nullptr;
}

// =======================================================================================
// Public Fetch API

jsg::Ref<Headers> Headers::constructor(jsg::Lock& js, jsg::Optional<Initializer> init) {
  using StringDict = jsg::Dict<kj::String, kj::String>;

  KJ_IF_SOME(i, init) {
    KJ_SWITCH_ONEOF(kj::mv(i)) {
      KJ_CASE_ONEOF(dict, StringDict) {
        return js.alloc<Headers>(js, kj::mv(dict));
      }
      KJ_CASE_ONEOF(headers, jsg::Ref<Headers>) {
        return js.alloc<Headers>(js, *headers);
        // It's important to note here that we are treating the Headers object
        // as a special case here. Per the fetch spec, we *should* be grabbing
        // the Symbol.iterator off the Headers object and interpreting it as
        // a Sequence<Sequence<kj::String>> (as in the StringPairs case
        // below). However, special casing Headers like we do here is more
        // performant and has other side effects such as preserving the casing
        // of header names that have been received.
        //
        // This does mean that we fail one of the more pathological (and kind
        // of weird) Web Platform Tests for this API:
        //
        //   const h = new Headers();
        //   h[Symbol.iterator] = function * () { yield ["test", "test"]; };
        //   const headers = new Headers(h);
        //   console.log(headers.has("test"));
        //
        // The spec would say headers.has("test") here should be true. With our
        // implementation here, however, we are ignoring the Symbol.iterator so
        // the test fails.
      }
      KJ_CASE_ONEOF(pairs, StringPairs) {
        // Check all sequence lengths first so a length error takes precedence over header name
        // validation, matching the spec.
        size_t textBytes = 0;
        for (const auto& entry: pairs) {
          JSG_REQUIRE(entry.size() == 2, TypeError,
              "To initialize a Headers object from a sequence, each inner sequence "
              "must have exactly two elements.");
          textBytes += Storage::maxTextBytes(entry[0], entry[1]);
        }
        auto result = js.alloc<Headers>();
        if (pairs.size() == 0) {
          return result;
        }
        auto owned = kj::atomicRefcounted<Storage>();
        auto& s = *owned;
        s.reserve(pairs.size(), textBytes);
        for (auto& entry: pairs) {
          auto normalized = normalizeHeaderValueView(entry[0], entry[1]);
          auto resolved = validateAndResolveName(entry[0]);
          s.appendEntry(resolved.commonId, resolved.hash, entry[0], normalized);
        }
        result->storage = kj::mv(owned);
        return result;
      }
    }
  }

  return js.alloc<Headers>();
}

kj::Maybe<kj::String> Headers::get(jsg::Lock& js, kj::String name) {
  return getPtr(js, name);
}

kj::Maybe<kj::String> Headers::getPtr(jsg::Lock& js, kj::StringPtr name) {
  auto resolved = validateAndResolveName(name);
  KJ_IF_SOME(s, storage) {
    return s->getJoined(resolved.commonId, resolved.hash, name);
  }
  return kj::none;
}

kj::Maybe<kj::String> Headers::getCommon(jsg::Lock& js, capnp::CommonHeaderName idx) {
  uint16_t id = static_cast<uint16_t>(idx);
  KJ_DASSERT(id > 0 && id <= Headers::MAX_COMMON_HEADER_ID);
  KJ_IF_SOME(s, storage) {
    return s->getJoined(id, HEADER_HASH_TABLE.commonHashes[id], nullptr);
  }
  return kj::none;
}

kj::Array<kj::StringPtr> Headers::getSetCookie() {
  constexpr uint16_t SET_COOKIE_ID = static_cast<uint16_t>(capnp::CommonHeaderName::SET_COOKIE);
  KJ_IF_SOME(s, storage) {
    KJ_IF_SOME(headIdx,
        s->findHead(SET_COOKIE_ID, HEADER_HASH_TABLE.commonHashes[SET_COOKIE_ID], nullptr)) {
      kj::Vector<kj::StringPtr> values;
      for (uint32_t idx = headIdx; idx != NONE_INDEX; idx = s->entries[idx].nextSame) {
        values.add(s->valuePtr(s->entries[idx]));
      }
      return values.releaseAsArray();
    }
  }
  return nullptr;
}

kj::Array<kj::StringPtr> Headers::getAll(kj::String name) {
  if (!strcaseeqLower("set-cookie"_kj, name)) {
    JSG_FAIL_REQUIRE(TypeError, "getAll() can only be used with the header name \"Set-Cookie\".");
  }

  // getSetCookie() is the standard API here. getAll(...) is our legacy non-standard extension
  // for the same use case. We continue to support getAll for backwards compatibility but moving
  // forward users really should be using getSetCookie.
  return getSetCookie();
}

bool Headers::has(kj::String name) {
  auto resolved = validateAndResolveName(name);
  KJ_IF_SOME(s, storage) {
    return s->hasMatch(resolved.commonId, resolved.hash, name);
  }
  return false;
}

bool Headers::hasCommon(capnp::CommonHeaderName idx) {
  uint16_t id = static_cast<uint16_t>(idx);
  KJ_DASSERT(id > 0 && id <= Headers::MAX_COMMON_HEADER_ID);
  KJ_IF_SOME(s, storage) {
    return (s->commonMask & (1ull << id)) != 0;
  }
  return false;
}

void Headers::set(jsg::Lock& js, kj::String name, kj::String value) {
  checkGuard();
  auto normalized = normalizeHeaderValueView(name, value);
  auto resolved = validateAndResolveName(name);
  ensureMutableStorage().setEntry(resolved.commonId, resolved.hash, name, normalized);
}

void Headers::setCommon(capnp::CommonHeaderName idx, kj::String value) {
  uint16_t id = static_cast<uint16_t>(idx);
  KJ_DASSERT(id > 0 && id <= Headers::MAX_COMMON_HEADER_ID);
  auto name = getCommonHeaderName(id);
  auto normalized = normalizeHeaderValueView(name, value);
  ensureMutableStorage().setEntry(id, HEADER_HASH_TABLE.commonHashes[id], name, normalized);
}

void Headers::append(jsg::Lock& js, kj::String name, kj::String value) {
  checkGuard();
  auto normalized = normalizeHeaderValueView(name, value);
  auto resolved = validateAndResolveName(name);
  ensureMutableStorage().appendEntry(resolved.commonId, resolved.hash, name, normalized);
}

void Headers::delete_(kj::String name) {
  checkGuard();
  auto resolved = validateAndResolveName(name);
  KJ_IF_SOME(s, storage) {
    // Avoid CoW copy when deleting a header that isn't present, and avoid a second lookup when
    // deleting in place.
    size_t slot = 0;
    KJ_IF_SOME(headIdx, s->findHead(resolved.commonId, resolved.hash, name, &slot)) {
      if (s->isShared()) {
        auto& mut = ensureMutableStorage();
        mut.deleteEntries(resolved.commonId, resolved.hash, name);
        if (mut.liveCount == 0) {
          storage = kj::none;
        }
      } else {
        auto& mut = const_cast<Storage&>(*s);
        mut.deleteAtHead(headIdx, slot);
        if (mut.liveCount == 0) {
          storage = kj::none;
        }
      }
    }
  }
}

void Headers::deleteCommon(capnp::CommonHeaderName idx) {
  uint16_t id = static_cast<uint16_t>(idx);
  KJ_DASSERT(id > 0 && id <= Headers::MAX_COMMON_HEADER_ID);
  KJ_IF_SOME(s, storage) {
    if ((s->commonMask & (1ull << id)) == 0) {
      return;
    }
    auto& mut = ensureMutableStorage();
    mut.deleteEntries(id, HEADER_HASH_TABLE.commonHashes[id], nullptr);
    if (mut.liveCount == 0) {
      storage = kj::none;
    }
  }
}

// Each iterator gets its own copy of the displayed headers so mutating the Headers object during
// iteration cannot invalidate or corrupt the iterator, matching browser behavior.
jsg::Ref<Headers::EntryIterator> Headers::entries(jsg::Lock& js) {
  return js.alloc<EntryIterator>(IteratorState<DisplayedHeader>{getDisplayedHeaders(js)});
}

jsg::Ref<Headers::KeyIterator> Headers::keys(jsg::Lock& js) {
  auto headers = getDisplayedHeaders(js);
  kj::Vector<kj::String> keys(headers.size());
  for (auto& header: headers) {
    keys.add(kj::mv(header.key));
  }
  return js.alloc<KeyIterator>(IteratorState<kj::String>(keys.releaseAsArray()));
}

jsg::Ref<Headers::ValueIterator> Headers::values(jsg::Lock& js) {
  // The spec requires that the values iterator still be sorted by key, so extract values from
  // getDisplayedHeaders().
  auto headers = getDisplayedHeaders(js);
  kj::Vector<kj::String> values(headers.size());
  for (auto& header: headers) {
    values.add(kj::mv(header.value));
  }
  return js.alloc<ValueIterator>(IteratorState<kj::String>(values.releaseAsArray()));
}

void Headers::forEach(jsg::Lock& js,
    jsg::Function<void(kj::StringPtr, kj::StringPtr, jsg::Ref<Headers>)> callback,
    jsg::Optional<jsg::Value> thisArg) {
  auto receiver = js.v8Undefined();
  KJ_IF_SOME(arg, thisArg) {
    auto handle = arg.getHandle(js);
    if (!handle->IsNullOrUndefined()) {
      receiver = handle;
    }
  }
  callback.setReceiver(js.v8Ref(receiver));

  for (auto& entry: getDisplayedHeaders(js)) {
    callback(js, entry.value, entry.key, JSG_THIS);
  }
}

bool Headers::inspectImmutable() {
  return guard != Guard::NONE;
}

void Headers::visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
  KJ_IF_SOME(s, storage) {
    tracker.trackField("storage", s.get());
  }
}

// -----------------------------------------------------------------------------
// serialization of headers
//
// http-over-capnp.capnp has a nice list of common header names, taken from the HTTP/2 standard.
// We'll use it as an optimization. Using numeric IDs for common headers drops their original
// capitalization, which is not observable through the JS Headers API.

void Headers::serialize(jsg::Lock& js, jsg::Serializer& serializer) {
  // We serialize as a series of key-value pairs. Each value is a length-delimited string. Each key
  // is a common header ID, or zero to indicate an uncommon header, which is then followed by a
  // length-delimited name.
  serializer.writeRawUint32(static_cast<uint>(guard));

  KJ_IF_SOME(s, storage) {
    serializer.writeRawUint32(static_cast<uint>(s->liveCount));
    if (s->liveCount == 0) {
      return;
    }

    uint32_t commonHeads[MAX_COMMON_HEADER_ID + 1] = {};  // stores headIdx + 1, 0 = absent
    for (uint32_t i = 0; i < s->entries.size(); ++i) {
      const auto& e = s->entries[i];
      if (e.isHead && e.commonId != 0) {
        commonHeads[e.commonId] = i + 1;
      }
    }

    uint64_t mask = s->commonMask;
    while (mask != 0) {
      uint id = static_cast<uint>(std::countr_zero(mask));
      mask &= mask - 1;
      for (uint32_t idx = commonHeads[id] - 1; idx != NONE_INDEX; idx = s->entries[idx].nextSame) {
        serializer.writeRawUint32(id);
        serializer.writeLengthDelimited(s->valuePtr(s->entries[idx]));
      }
    }

    for (uint32_t i = 0; i < s->entries.size(); ++i) {
      const auto& e = s->entries[i];
      if (!e.isHead || e.commonId != 0) continue;
      auto name = s->namePtr(e);
      for (uint32_t idx = i; idx != NONE_INDEX; idx = s->entries[idx].nextSame) {
        serializer.writeRawUint32(0);
        serializer.writeLengthDelimited(name);
        serializer.writeLengthDelimited(s->valuePtr(s->entries[idx]));
      }
    }
  } else {
    serializer.writeRawUint32(0);
  }
}

jsg::Ref<Headers> Headers::deserialize(
    jsg::Lock& js, rpc::SerializationTag tag, jsg::Deserializer& deserializer) {
  auto result = js.alloc<Headers>();
  uint guard = deserializer.readRawUint32();
  KJ_REQUIRE(guard <= static_cast<uint>(Guard::NONE), "unknown guard value");

  uint count = deserializer.readRawUint32();
  JSG_REQUIRE(count <= 1024, DOMDataCloneError,
      "Deserialization failed: header count exceeds maximum (", count, ")");

  if (count > 0) {
    auto owned = kj::atomicRefcounted<Storage>();
    auto& s = *owned;
    s.entries.reserve(count);
    for (auto i KJ_UNUSED: kj::zeroTo(count)) {
      uint commonId = deserializer.readRawUint32();
      if (commonId == 0) {
        auto name = deserializer.readLengthDelimitedString();
        auto value = deserializer.readLengthDelimitedString();
        auto resolved = validateAndResolveName(name);
        s.appendEntry(resolved.commonId, resolved.hash, name, value);
      } else {
        KJ_ASSERT(commonId <= Headers::MAX_COMMON_HEADER_ID);
        auto value = deserializer.readLengthDelimitedString();
        uint16_t id = static_cast<uint16_t>(commonId);
        s.appendEntry(id, HEADER_HASH_TABLE.commonHashes[id], getCommonHeaderName(id), value);
      }
    }
    result->storage = kj::mv(owned);
  }

  // Set the guard last so it doesn't interfere with building the deserialized Headers.
  result->guard = static_cast<Guard>(guard);
  return result;
}

}  // namespace workerd::api
