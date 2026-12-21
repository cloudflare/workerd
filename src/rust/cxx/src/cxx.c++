#include "../include/cxx.h"

#include "simdutf.h"

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <memory>
#include <ranges>
#include <vector>

extern "C" {
void cxxbridge1$cxx_string$init(std::string *s, const std::uint8_t *ptr, std::size_t len) noexcept {
  new (s) std::string(reinterpret_cast<const char *>(ptr), len);
}

void cxxbridge1$cxx_string$destroy(std::string *s) noexcept {
  using std::string;
  s->~string();
}

const char *cxxbridge1$cxx_string$data(const std::string &s) noexcept {
  return s.data();
}

std::size_t cxxbridge1$cxx_string$length(const std::string &s) noexcept {
  return s.length();
}

void cxxbridge1$cxx_string$clear(std::string &s) noexcept {
  s.clear();
}

void cxxbridge1$cxx_string$reserve_total(std::string &s, size_t new_cap) noexcept {
  s.reserve(new_cap);
}

void cxxbridge1$cxx_string$push(std::string &s, const std::uint8_t *ptr, std::size_t len) noexcept {
  s.append(reinterpret_cast<const char *>(ptr), len);
}

// Latin-1 to UTF-8, for cxxbridge1$string$from_latin1 in rust_string.rs
bool cxxbridge1$latin1$validate_ascii(const char *ptr, std::size_t len) noexcept {
  return simdutf::validate_ascii(ptr, len);
}

std::size_t cxxbridge1$latin1$utf8_length(const char *ptr, std::size_t len) noexcept {
  return simdutf::utf8_length_from_latin1(ptr, len);
}

std::size_t cxxbridge1$latin1$convert_to_utf8(
    const char *ptr, std::size_t len, char *out) noexcept {
  return simdutf::convert_latin1_to_utf8(ptr, len, out);
}

// UTF-16 to UTF-8, for cxxbridge1$string$from_utf16_lossy in rust_string.rs.
// Unpaired surrogates become U+FFFD, as in String::from_utf16_lossy.
std::size_t cxxbridge1$utf16$utf8_length_lossy(const char16_t *ptr, std::size_t len) noexcept {
  return simdutf::utf8_length_from_utf16_with_replacement(ptr, len).count;
}

std::size_t cxxbridge1$utf16$convert_to_utf8_lossy(
    const char16_t *ptr, std::size_t len, char *out) noexcept {
  return simdutf::convert_utf16_to_utf8_with_replacement(ptr, len, out);
}

// rust::String
void cxxbridge1$string$new(rust::String *self) noexcept;
void cxxbridge1$string$clone(rust::String *self, const rust::String &other) noexcept;
void cxxbridge1$string$from_latin1(rust::String *self, const char *ptr, std::size_t len) noexcept;
bool cxxbridge1$string$from_utf8(rust::String *self, const char *ptr, std::size_t len) noexcept;
void cxxbridge1$string$from_utf8_lossy(
    rust::String *self, const char *ptr, std::size_t len) noexcept;
bool cxxbridge1$string$from_utf16(
    rust::String *self, const char16_t *ptr, std::size_t len) noexcept;
void cxxbridge1$string$from_utf16_lossy(
    rust::String *self, const char16_t *ptr, std::size_t len) noexcept;
void cxxbridge1$string$drop(rust::String *self) noexcept;
const char *cxxbridge1$string$ptr(const rust::String *self) noexcept;
std::size_t cxxbridge1$string$len(const rust::String *self) noexcept;
std::size_t cxxbridge1$string$capacity(const rust::String *self) noexcept;
void cxxbridge1$string$reserve_additional(rust::String *self, size_t additional) noexcept;
void cxxbridge1$string$reserve_total(rust::String *self, size_t new_cap) noexcept;

// rust::Str
void cxxbridge1$str$new(rust::Str *self) noexcept;
void cxxbridge1$str$ref(rust::Str *self, const rust::String *string) noexcept;
bool cxxbridge1$str$from(rust::Str *self, const char *ptr, std::size_t len) noexcept;
const char *cxxbridge1$str$ptr(const rust::Str *self) noexcept;
std::size_t cxxbridge1$str$len(const rust::Str *self) noexcept;

// rust::Slice
void cxxbridge1$slice$new(void *self, const void *ptr, std::size_t len) noexcept;
void *cxxbridge1$slice$ptr(const void *self) noexcept;
std::size_t cxxbridge1$slice$len(const void *self) noexcept;
}  // extern "C"

namespace rust {
inline namespace cxxbridge1 {

template <typename Exception>
void panic [[noreturn]] (const char *msg) {
#ifdef RUST_CXX_NO_EXCEPTIONS
  std::fprintf(stderr, "Error: %s. Aborting.\n", msg);
  std::abort();
#else
  throw Exception(msg);
#endif
}

template void panic<std::out_of_range> [[noreturn]] (const char *msg);

template <typename T>
static bool is_aligned(const void *ptr) noexcept {
  auto iptr = reinterpret_cast<std::uintptr_t>(ptr);
  return !(iptr % alignof(T));
}

String::String() noexcept {
  cxxbridge1$string$new(this);
}

String::String(const String &other) noexcept {
  cxxbridge1$string$clone(this, other);
}

String::String(String &&other) noexcept: repr(other.repr) {
  cxxbridge1$string$new(&other);
}

String::~String() noexcept {
  cxxbridge1$string$drop(this);
}

static void initString(String *self, const char *s, std::size_t len) {
  if (!cxxbridge1$string$from_utf8(self, s, len)) {
    panic<std::invalid_argument>("data for rust::String is not utf-8");
  }
}

static void initString(String *self, const char16_t *s, std::size_t len) {
  if (!cxxbridge1$string$from_utf16(self, s, len)) {
    panic<std::invalid_argument>("data for rust::String is not utf-16");
  }
}

String::String(const std::string &s) {
  initString(this, s.data(), s.length());
}

String::String(const char *s) {
  assert(s != nullptr);
  initString(this, s, std::strlen(s));
}

String::String(const char *s, std::size_t len) {
  assert(s != nullptr || len == 0);
  initString(this, s == nullptr && len == 0 ? reinterpret_cast<const char *>(1) : s, len);
}

#ifdef __cpp_char8_t
String::String(const char8_t *s): String(reinterpret_cast<const char *>(s)) {}

String::String(const char8_t *s, std::size_t len): String(reinterpret_cast<const char *>(s), len) {}
#endif

String::String(const char16_t *s) {
  assert(s != nullptr);
  assert(is_aligned<char16_t>(s));
  initString(this, s, std::char_traits<char16_t>::length(s));
}

String::String(const char16_t *s, std::size_t len) {
  assert(s != nullptr || len == 0);
  assert(is_aligned<char16_t>(s));
  initString(this, s == nullptr && len == 0 ? reinterpret_cast<const char16_t *>(2) : s, len);
}

struct String::lossy_t {};

String::String(lossy_t, const char *s, std::size_t len) noexcept {
  cxxbridge1$string$from_utf8_lossy(
      this, s == nullptr && len == 0 ? reinterpret_cast<const char *>(1) : s, len);
}

String::String(lossy_t, const char16_t *s, std::size_t len) noexcept {
  cxxbridge1$string$from_utf16_lossy(
      this, s == nullptr && len == 0 ? reinterpret_cast<const char16_t *>(2) : s, len);
}

String String::lossy(const std::string &s) noexcept {
  return String::lossy(s.data(), s.length());
}

String String::lossy(const char *s) noexcept {
  assert(s != nullptr);
  return String::lossy(s, std::strlen(s));
}

String String::lossy(const char *s, std::size_t len) noexcept {
  assert(s != nullptr || len == 0);
  return String(lossy_t{}, s, len);
}

String String::lossy(const char16_t *s) noexcept {
  assert(s != nullptr);
  assert(is_aligned<char16_t>(s));
  return String(lossy_t{}, s, std::char_traits<char16_t>::length(s));
}

String String::lossy(const char16_t *s, std::size_t len) noexcept {
  assert(s != nullptr || len == 0);
  assert(is_aligned<char16_t>(s));
  return String(lossy_t{}, s, len);
}

struct String::latin1_t {};

String::String(latin1_t, const char *s, std::size_t len) noexcept {
  cxxbridge1$string$from_latin1(
      this, s == nullptr && len == 0 ? reinterpret_cast<const char *>(1) : s, len);
}

String String::latin1(const char *s, std::size_t len) noexcept {
  assert(s != nullptr || len == 0);
  return String(latin1_t{}, s, len);
}

String &String::operator=(const String &other) & noexcept {
  if (this != &other) {
    cxxbridge1$string$drop(this);
    cxxbridge1$string$clone(this, other);
  }
  return *this;
}

String &String::operator=(String &&other) & noexcept {
  cxxbridge1$string$drop(this);
  this->repr = other.repr;
  cxxbridge1$string$new(&other);
  return *this;
}

String::operator std::string() const {
  return std::string(this->data(), this->size());
}

const char *String::data() const noexcept {
  return cxxbridge1$string$ptr(this);
}

std::size_t String::size() const noexcept {
  return cxxbridge1$string$len(this);
}

std::size_t String::length() const noexcept {
  return cxxbridge1$string$len(this);
}

bool String::empty() const noexcept {
  return this->size() == 0;
}

const char *String::c_str() noexcept {
  auto len = this->length();
  cxxbridge1$string$reserve_additional(this, 1);
  auto ptr = this->data();
  const_cast<char *>(ptr)[len] = '\0';
  return ptr;
}

std::size_t String::capacity() const noexcept {
  return cxxbridge1$string$capacity(this);
}

void String::reserve(std::size_t new_cap) noexcept {
  cxxbridge1$string$reserve_total(this, new_cap);
}

String::iterator String::begin() noexcept {
  return const_cast<char *>(this->data());
}

String::iterator String::end() noexcept {
  return const_cast<char *>(this->data()) + this->size();
}

String::const_iterator String::begin() const noexcept {
  return this->cbegin();
}

String::const_iterator String::end() const noexcept {
  return this->cend();
}

String::const_iterator String::cbegin() const noexcept {
  return this->data();
}

String::const_iterator String::cend() const noexcept {
  return this->data() + this->size();
}

bool String::operator==(const String &rhs) const noexcept {
  return rust::Str(*this) == rust::Str(rhs);
}

bool String::operator!=(const String &rhs) const noexcept {
  return rust::Str(*this) != rust::Str(rhs);
}

bool String::operator<(const String &rhs) const noexcept {
  return rust::Str(*this) < rust::Str(rhs);
}

bool String::operator<=(const String &rhs) const noexcept {
  return rust::Str(*this) <= rust::Str(rhs);
}

bool String::operator>(const String &rhs) const noexcept {
  return rust::Str(*this) > rust::Str(rhs);
}

bool String::operator>=(const String &rhs) const noexcept {
  return rust::Str(*this) >= rust::Str(rhs);
}

void String::swap(String &rhs) noexcept {
  using std::swap;
  swap(this->repr, rhs.repr);
}

String::String(unsafe_bitcopy_t, const String &bits) noexcept: repr(bits.repr) {}

std::ostream &operator<<(std::ostream &os, const String &s) {
  os.write(s.data(), static_cast<std::streamsize>(s.size()));
  return os;
}

Str::Str() noexcept {
  cxxbridge1$str$new(this);
}

Str::Str(const String &s) noexcept {
  cxxbridge1$str$ref(this, &s);
}

static void initStr(Str *self, const char *ptr, std::size_t len) {
  if (!cxxbridge1$str$from(self, ptr, len)) {
    panic<std::invalid_argument>("data for rust::Str is not utf-8");
  }
}

Str::Str(const std::string &s) {
  initStr(this, s.data(), s.length());
}

Str::Str(const char *s) {
  assert(s != nullptr);
  initStr(this, s, std::strlen(s));
}

Str::Str(const char *s, std::size_t len) {
  assert(s != nullptr || len == 0);
  initStr(this, s == nullptr && len == 0 ? reinterpret_cast<const char *>(1) : s, len);
}

Str::operator std::string() const {
  return std::string(this->data(), this->size());
}

#if __cplusplus >= 201703L
Str::operator std::string_view() const {
  return std::string_view(this->data(), this->size());
}
#endif

const char *Str::data() const noexcept {
  return cxxbridge1$str$ptr(this);
}

std::size_t Str::size() const noexcept {
  return cxxbridge1$str$len(this);
}

std::size_t Str::length() const noexcept {
  return this->size();
}

bool Str::empty() const noexcept {
  return this->size() == 0;
}

Str::const_iterator Str::begin() const noexcept {
  return this->cbegin();
}

Str::const_iterator Str::end() const noexcept {
  return this->cend();
}

Str::const_iterator Str::cbegin() const noexcept {
  return this->data();
}

Str::const_iterator Str::cend() const noexcept {
  return this->data() + this->size();
}

bool Str::operator==(const Str &rhs) const noexcept {
  return this->size() == rhs.size() && std::equal(this->begin(), this->end(), rhs.begin());
}

bool Str::operator!=(const Str &rhs) const noexcept {
  return !(*this == rhs);
}

bool Str::operator<(const Str &rhs) const noexcept {
  return std::lexicographical_compare(this->begin(), this->end(), rhs.begin(), rhs.end());
}

bool Str::operator<=(const Str &rhs) const noexcept {
  // std::mismatch(this->begin(), this->end(), rhs.begin(), rhs.end()), except
  // without Undefined Behavior on C++11 if rhs is shorter than *this.
  const_iterator liter = this->begin(), lend = this->end(), riter = rhs.begin(), rend = rhs.end();
  while (liter != lend && riter != rend && *liter == *riter) {
    ++liter, ++riter;
  }
  if (liter == lend) {
    return true;  // equal or *this is a prefix of rhs
  } else if (riter == rend) {
    return false;  // rhs is a prefix of *this
  } else {
    return *liter <= *riter;
  }
}

bool Str::operator>(const Str &rhs) const noexcept {
  return rhs < *this;
}

bool Str::operator>=(const Str &rhs) const noexcept {
  return rhs <= *this;
}

void Str::swap(Str &rhs) noexcept {
  using std::swap;
  swap(this->repr, rhs.repr);
}

std::ostream &operator<<(std::ostream &os, const Str &s) {
  os.write(s.data(), static_cast<std::streamsize>(s.size()));
  return os;
}

void sliceInit(void *self, const void *ptr, std::size_t len) noexcept {
  cxxbridge1$slice$new(self, ptr, len);
}

void *slicePtr(const void *self) noexcept {
  return cxxbridge1$slice$ptr(self);
}

std::size_t sliceLen(const void *self) noexcept {
  return cxxbridge1$slice$len(self);
}

// Rust specifies that usize is ABI compatible with C's uintptr_t.
// https://rust-lang.github.io/unsafe-code-guidelines/layout/scalars.html#isize-and-usize
// However there is no direct Rust equivalent for size_t. C does not guarantee
// that size_t and uintptr_t are compatible. In practice though, on all
// platforms supported by Rust, they are identical for ABI purposes. See the
// libc crate which unconditionally defines libc::size_t = usize. We expect the
// same here and these assertions are just here to explicitly document that.
// *Note that no assumption is made about C++ name mangling of signatures
// containing these types, not here nor anywhere in CXX.*
static_assert(sizeof(std::size_t) == sizeof(std::uintptr_t), "unsupported size_t size");
static_assert(alignof(std::size_t) == alignof(std::uintptr_t), "unsupported size_t alignment");
static_assert(sizeof(rust::isize) == sizeof(std::intptr_t), "unsupported ssize_t size");
static_assert(alignof(rust::isize) == alignof(std::intptr_t), "unsupported ssize_t alignment");

static_assert(std::is_trivially_copy_constructible_v<Str>, "trivial Str(const Str &)");
static_assert(std::is_trivially_copy_assignable_v<Str>, "trivial operator=(const Str &)");
static_assert(std::is_trivially_destructible_v<Str>, "trivial ~Str()");

static_assert(std::is_trivially_copy_constructible_v<Slice<const std::uint8_t>>,
    "trivial Slice(const Slice &)");
static_assert(
    std::is_trivially_move_constructible_v<Slice<const std::uint8_t>>, "trivial Slice(Slice &&)");
static_assert(std::is_trivially_copy_assignable_v<Slice<const std::uint8_t>>,
    "trivial Slice::operator=(const Slice &) for const slices");
static_assert(std::is_trivially_move_assignable_v<Slice<const std::uint8_t>>,
    "trivial Slice::operator=(Slice &&)");
static_assert(std::is_trivially_destructible_v<Slice<const std::uint8_t>>, "trivial ~Slice()");

static_assert(
    std::is_trivially_copy_constructible_v<Slice<std::uint8_t>>, "trivial Slice(const Slice &)");
static_assert(
    std::is_trivially_move_constructible_v<Slice<std::uint8_t>>, "trivial Slice(Slice &&)");
static_assert(!std::is_copy_assignable_v<Slice<std::uint8_t>>,
    "delete Slice::operator=(const Slice &) for mut slices");
static_assert(
    std::is_trivially_move_assignable_v<Slice<std::uint8_t>>, "trivial Slice::operator=(Slice &&)");
static_assert(std::is_trivially_destructible_v<Slice<std::uint8_t>>, "trivial ~Slice()");

// <ranges> is only included here, not in cxx.h, to keep it out of every includer's parse time.
static_assert(std::ranges::contiguous_range<Slice<const std::uint8_t>>);
static_assert(std::contiguous_iterator<Slice<const std::uint8_t>::iterator>);

static_assert(std::is_same_v<Vec<std::uint8_t>::const_iterator, Vec<const std::uint8_t>::iterator>,
    "Vec<T>::const_iterator == Vec<const T>::iterator");
static_assert(
    std::is_same_v<Vec<const std::uint8_t>::const_iterator, Vec<const std::uint8_t>::iterator>,
    "Vec<const T>::const_iterator == Vec<const T>::iterator");
static_assert(!std::is_same_v<Vec<std::uint8_t>::const_iterator, Vec<std::uint8_t>::iterator>,
    "Vec<T>::const_iterator != Vec<T>::iterator");

static_assert(sizeof(repr::Result) == sizeof(std::size_t));
static_assert(alignof(repr::Result) == alignof(std::size_t));
// assert that 0x1 is not a valid kj::Exception* (repr::Result::canceled)
static_assert(alignof(kj::Exception) >= alignof(std::size_t));

// kj::Exception bridge
extern "C" {

// Detail structure matching Rust's KjExceptionDetail
struct ExceptionDetail {
  uint64_t type_id;
  size_t data_len;
  const uint8_t *data_ptr;
};

static_assert(sizeof(ExceptionDetail) == 24,  // NOLINT(cppcoreguidelines-avoid-magic-numbers)
    "ExceptionDetail size must be 24 bytes to match Rust KjExceptionDetail");

// create new kj::Exception with optional details
kj::Exception *cxxbridge1$kjException$new(int32_t exceptionType,
    const char *ptr,
    std::size_t len,
    const char *file,
    std::size_t fileLen,
    int32_t line,
    const ExceptionDetail *details,
    std::size_t detailsCount) noexcept {
  auto type = static_cast<kj::Exception::Type>(exceptionType);
  auto exception = new kj::Exception(
      type, kj::str(kj::ArrayPtr(file, fileLen)), line, kj::str(kj::ArrayPtr(ptr, len)));

  // Add details to the exception if provided
  if (details != nullptr && detailsCount > 0) {
    for (size_t i = 0; i < detailsCount; ++i) {
      const auto &detail = details[i];
      auto data = kj::heapArray<kj::byte>(detail.data_len);
      data.asPtr().copyFrom(kj::arrayPtr(detail.data_ptr, detail.data_len));
      exception->setDetail(detail.type_id, kj::mv(data));
    }
  }

  return exception;
}

// get description of kj::Exception
const char *cxxbridge1$kjException$getDescription(kj::Exception *err) noexcept {
  return err->getDescription().cStr();
}

// get description of kj::Exception with its length, which counts any embedded NUL bytes.
const char *cxxbridge1$kjException$getDescriptionBytes(
    const kj::Exception *err, std::size_t *len) noexcept {
  auto description = err->getDescription();
  *len = description.size();
  return description.begin();
}

// get type of kj::Exception
int32_t cxxbridge1$kjException$getType(kj::Exception *err) noexcept {
  return static_cast<int32_t>(err->getType());
}

// get details count of kj::Exception
size_t cxxbridge1$kjException$getDetailsCount(kj::Exception *err) noexcept {
  return err->getDetails().size();
}

// get details of kj::Exception
void cxxbridge1$kjException$getDetails(
    kj::Exception *err, ExceptionDetail *output, size_t maxCount) noexcept {
  auto details = err->getDetails();
  auto count = std::min(maxCount, details.size());

  for (size_t i = 0; i < count; ++i) {
    const auto &detail = details[i];
    output[i].type_id = detail.id;
    output[i].data_len = detail.value.size();
    output[i].data_ptr = detail.value.begin();
  }
}

// find a detail of kj::Exception by id; its bytes stay owned by the exception.
bool cxxbridge1$kjException$getDetail(
    const kj::Exception *err, uint64_t typeId, const uint8_t **ptr, std::size_t *len) noexcept {
  KJ_IF_SOME(value, err->getDetail(typeId)) {
    *ptr = value.begin();
    *len = value.size();
    return true;
  }
  return false;
}

// set a detail of kj::Exception, replacing any detail with the same id.
void cxxbridge1$kjException$setDetail(
    kj::Exception *err, uint64_t typeId, const uint8_t *ptr, std::size_t len) noexcept {
  auto data = kj::heapArray<kj::byte>(len);
  if (len > 0) {
    data.asPtr().copyFrom(kj::arrayPtr(ptr, len));
  }
  err->setDetail(typeId, kj::mv(data));
}

// replace the description of kj::Exception, keeping everything else it holds.
void cxxbridge1$kjException$setDescription(
    kj::Exception *err, const char *ptr, std::size_t len) noexcept {
  err->setDescription(kj::str(kj::ArrayPtr(ptr, len)));
}

// copy a kj::Exception into a new one allocated by new.
kj::Exception *cxxbridge1$kjException$clone(const kj::Exception *err) noexcept {
  return new kj::Exception(err->clone());
}

// delete kj::Exception allocated by new.
void cxxbridge1$kjException$dropInPlace(kj::Exception *err) noexcept {
  delete err;
}

// create new kj::CanceledException
kj::CanceledException *cxxbridge1$kjCanceledException$new() noexcept {
  return new kj::CanceledException{};
}

// delete kj::CanceledException allocated by new.
void cxxbridge1$kjCanceledException$dropInPlace(kj::CanceledException *err) noexcept {
  delete err;
}

// kj::Exception::getFile wrapper
const char *cxxbridge1$kjException$getFile(kj::Exception *err) noexcept {
  return err->getFile();
}

// kj::Exception::getLine wrapper
int cxxbridge1$kjException$getLine(kj::Exception *err) noexcept {
  return err->getLine();
}

}  // extern "C"

namespace detail {
// On some platforms size_t is the same C++ type as one of the sized integer
// types; on others it is a distinct type. Only in the latter case do we need to
// define a specialized impl of rust::Vec<size_t>, because in the former case it
// would collide with one of the other specializations.
using usize_if_unique =
    std::conditional_t<std::is_same_v<size_t, uint64_t> || std::is_same_v<size_t, uint32_t>,
        struct usize_ignore,
        size_t>;
using isize_if_unique =
    std::conditional_t<std::is_same_v<rust::isize, int64_t> || std::is_same_v<rust::isize, int32_t>,
        struct isize_ignore,
        rust::isize>;
// Similarly, on some platforms char may just be an alias for [u]int8_t.
using char_if_unique =
    std::conditional_t<std::is_same_v<char, uint8_t> || std::is_same_v<char, int8_t>,
        struct char_ignore,
        char>;

}  // namespace detail

}  // namespace cxxbridge1
}  // namespace rust

extern "C" {
void cxxbridge1$unique_ptr$std$string$null(std::unique_ptr<std::string> *ptr) noexcept {
  new (ptr) std::unique_ptr<std::string>();
}
void cxxbridge1$unique_ptr$std$string$raw(
    std::unique_ptr<std::string> *ptr, std::string *raw) noexcept {
  new (ptr) std::unique_ptr<std::string>(raw);
}
const std::string *cxxbridge1$unique_ptr$std$string$get(
    const std::unique_ptr<std::string> &ptr) noexcept {
  return ptr.get();
}
std::string *cxxbridge1$unique_ptr$std$string$release(std::unique_ptr<std::string> &ptr) noexcept {
  return ptr.release();
}
void cxxbridge1$unique_ptr$std$string$drop(std::unique_ptr<std::string> *ptr) noexcept {
  ptr->~unique_ptr();
}
}  // extern "C"

namespace {
const std::size_t kMaxExpectedWordsInString = 8;
static_assert(alignof(std::string) <= alignof(void *), "unexpectedly large std::string alignment");
static_assert(sizeof(std::string) <= kMaxExpectedWordsInString * sizeof(void *),
    "unexpectedly large std::string size");
}  // namespace

#define STD_VECTOR_OPS(RUST_TYPE, CXX_TYPE)                                                        \
  std::vector<CXX_TYPE> *cxxbridge1$std$vector$##RUST_TYPE##$new() noexcept {                      \
    return new std::vector<CXX_TYPE>();                                                            \
  }                                                                                                \
  std::size_t cxxbridge1$std$vector$##RUST_TYPE##$size(const std::vector<CXX_TYPE> &s) noexcept {  \
    return s.size();                                                                               \
  }                                                                                                \
  CXX_TYPE *cxxbridge1$std$vector$##RUST_TYPE##$get_unchecked(                                     \
      std::vector<CXX_TYPE> *s, std::size_t pos) noexcept {                                        \
    return &(*s)[pos];                                                                             \
  }                                                                                                \
  void cxxbridge1$unique_ptr$std$vector$##RUST_TYPE##$null(                                        \
      std::unique_ptr<std::vector<CXX_TYPE>> *ptr) noexcept {                                      \
    new (ptr) std::unique_ptr<std::vector<CXX_TYPE>>();                                            \
  }                                                                                                \
  void cxxbridge1$unique_ptr$std$vector$##RUST_TYPE##$raw(                                         \
      std::unique_ptr<std::vector<CXX_TYPE>> *ptr, std::vector<CXX_TYPE> *raw) noexcept {          \
    new (ptr) std::unique_ptr<std::vector<CXX_TYPE>>(raw);                                         \
  }                                                                                                \
  const std::vector<CXX_TYPE> *cxxbridge1$unique_ptr$std$vector$##RUST_TYPE##$get(                 \
      const std::unique_ptr<std::vector<CXX_TYPE>> &ptr) noexcept {                                \
    return ptr.get();                                                                              \
  }                                                                                                \
  std::vector<CXX_TYPE> *cxxbridge1$unique_ptr$std$vector$##RUST_TYPE##$release(                   \
      std::unique_ptr<std::vector<CXX_TYPE>> &ptr) noexcept {                                      \
    return ptr.release();                                                                          \
  }                                                                                                \
  void cxxbridge1$unique_ptr$std$vector$##RUST_TYPE##$drop(                                        \
      std::unique_ptr<std::vector<CXX_TYPE>> *ptr) noexcept {                                      \
    ptr->~unique_ptr();                                                                            \
  }

#define STD_VECTOR_TRIVIAL_OPS(RUST_TYPE, CXX_TYPE)                                                \
  void cxxbridge1$std$vector$##RUST_TYPE##$push_back(                                              \
      std::vector<CXX_TYPE> *v, CXX_TYPE *value) noexcept {                                        \
    v->push_back(std::move(*value));                                                               \
    rust::destroy(value);                                                                          \
  }                                                                                                \
  void cxxbridge1$std$vector$##RUST_TYPE##$pop_back(                                               \
      std::vector<CXX_TYPE> *v, CXX_TYPE *out) noexcept {                                          \
    new (out) CXX_TYPE(std::move(v->back()));                                                      \
    v->pop_back();                                                                                 \
  }

#define RUST_VEC_EXTERNS(RUST_TYPE, CXX_TYPE)                                                      \
  void cxxbridge1$rust_vec$##RUST_TYPE##$new(rust::Vec<CXX_TYPE> *ptr) noexcept;                   \
  void cxxbridge1$rust_vec$##RUST_TYPE##$drop(rust::Vec<CXX_TYPE> *ptr) noexcept;                  \
  std::size_t cxxbridge1$rust_vec$##RUST_TYPE##$len(const rust::Vec<CXX_TYPE> *ptr) noexcept;      \
  std::size_t cxxbridge1$rust_vec$##RUST_TYPE##$capacity(const rust::Vec<CXX_TYPE> *ptr) noexcept; \
  const CXX_TYPE *cxxbridge1$rust_vec$##RUST_TYPE##$data(const rust::Vec<CXX_TYPE> *ptr) noexcept; \
  void cxxbridge1$rust_vec$##RUST_TYPE##$reserve_total(                                            \
      rust::Vec<CXX_TYPE> *ptr, std::size_t new_cap) noexcept;                                     \
  void cxxbridge1$rust_vec$##RUST_TYPE##$set_len(                                                  \
      rust::Vec<CXX_TYPE> *ptr, std::size_t len) noexcept;                                         \
  void cxxbridge1$rust_vec$##RUST_TYPE##$truncate(                                                 \
      rust::Vec<CXX_TYPE> *ptr, std::size_t len) noexcept;

#define RUST_VEC_OPS(RUST_TYPE, CXX_TYPE)                                                          \
  template <>                                                                                      \
  Vec<CXX_TYPE>::Vec() noexcept {                                                                  \
    cxxbridge1$rust_vec$##RUST_TYPE##$new(this);                                                   \
  }                                                                                                \
  template <>                                                                                      \
  void Vec<CXX_TYPE>::drop() noexcept {                                                            \
    return cxxbridge1$rust_vec$##RUST_TYPE##$drop(this);                                           \
  }                                                                                                \
  template <>                                                                                      \
  std::size_t Vec<CXX_TYPE>::size() const noexcept {                                               \
    return cxxbridge1$rust_vec$##RUST_TYPE##$len(this);                                            \
  }                                                                                                \
  template <>                                                                                      \
  std::size_t Vec<CXX_TYPE>::capacity() const noexcept {                                           \
    return cxxbridge1$rust_vec$##RUST_TYPE##$capacity(this);                                       \
  }                                                                                                \
  template <>                                                                                      \
  const CXX_TYPE *Vec<CXX_TYPE>::data() const noexcept {                                           \
    return cxxbridge1$rust_vec$##RUST_TYPE##$data(this);                                           \
  }                                                                                                \
  template <>                                                                                      \
  void Vec<CXX_TYPE>::reserve_total(std::size_t new_cap) noexcept {                                \
    cxxbridge1$rust_vec$##RUST_TYPE##$reserve_total(this, new_cap);                                \
  }                                                                                                \
  template <>                                                                                      \
  void Vec<CXX_TYPE>::set_len(std::size_t len) noexcept {                                          \
    cxxbridge1$rust_vec$##RUST_TYPE##$set_len(this, len);                                          \
  }                                                                                                \
  template <>                                                                                      \
  void Vec<CXX_TYPE>::truncate(std::size_t len) {                                                  \
    cxxbridge1$rust_vec$##RUST_TYPE##$truncate(this, len);                                         \
  }

#define SHARED_PTR_OPS(RUST_TYPE, CXX_TYPE)                                                        \
  static_assert(sizeof(std::shared_ptr<CXX_TYPE>) == 2 * sizeof(void *), "");                      \
  static_assert(alignof(std::shared_ptr<CXX_TYPE>) == alignof(void *), "");                        \
  void cxxbridge1$std$shared_ptr$##RUST_TYPE##$null(std::shared_ptr<CXX_TYPE> *ptr) noexcept {     \
    new (ptr) std::shared_ptr<CXX_TYPE>();                                                         \
  }                                                                                                \
  CXX_TYPE *cxxbridge1$std$shared_ptr$##RUST_TYPE##$uninit(                                        \
      std::shared_ptr<CXX_TYPE> *ptr) noexcept {                                                   \
    CXX_TYPE *uninit = reinterpret_cast<CXX_TYPE *>(new rust::MaybeUninit<CXX_TYPE>);              \
    new (ptr) std::shared_ptr<CXX_TYPE>(uninit);                                                   \
    return uninit;                                                                                 \
  }                                                                                                \
  void cxxbridge1$std$shared_ptr$##RUST_TYPE##$clone(                                              \
      const std::shared_ptr<CXX_TYPE> &self, std::shared_ptr<CXX_TYPE> *ptr) noexcept {            \
    new (ptr) std::shared_ptr<CXX_TYPE>(self);                                                     \
  }                                                                                                \
  const CXX_TYPE *cxxbridge1$std$shared_ptr$##RUST_TYPE##$get(                                     \
      const std::shared_ptr<CXX_TYPE> &self) noexcept {                                            \
    return self.get();                                                                             \
  }                                                                                                \
  void cxxbridge1$std$shared_ptr$##RUST_TYPE##$drop(                                               \
      const std::shared_ptr<CXX_TYPE> *self) noexcept {                                            \
    self->~shared_ptr();                                                                           \
  }                                                                                                \
  static_assert(sizeof(std::weak_ptr<CXX_TYPE>) == 2 * sizeof(void *), "");                        \
  static_assert(alignof(std::weak_ptr<CXX_TYPE>) == alignof(void *), "");                          \
  void cxxbridge1$std$weak_ptr$##RUST_TYPE##$null(std::weak_ptr<CXX_TYPE> *ptr) noexcept {         \
    new (ptr) std::weak_ptr<CXX_TYPE>();                                                           \
  }                                                                                                \
  void cxxbridge1$std$weak_ptr$##RUST_TYPE##$clone(                                                \
      const std::weak_ptr<CXX_TYPE> &self, std::weak_ptr<CXX_TYPE> *ptr) noexcept {                \
    new (ptr) std::weak_ptr<CXX_TYPE>(self);                                                       \
  }                                                                                                \
  void cxxbridge1$std$weak_ptr$##RUST_TYPE##$downgrade(                                            \
      const std::shared_ptr<CXX_TYPE> &shared, std::weak_ptr<CXX_TYPE> *weak) noexcept {           \
    new (weak) std::weak_ptr<CXX_TYPE>(shared);                                                    \
  }                                                                                                \
  void cxxbridge1$std$weak_ptr$##RUST_TYPE##$upgrade(                                              \
      const std::weak_ptr<CXX_TYPE> &weak, std::shared_ptr<CXX_TYPE> *shared) noexcept {           \
    new (shared) std::shared_ptr<CXX_TYPE>(weak.lock());                                           \
  }                                                                                                \
  void cxxbridge1$std$weak_ptr$##RUST_TYPE##$drop(const std::weak_ptr<CXX_TYPE> *self) noexcept {  \
    self->~weak_ptr();                                                                             \
  }

// Usize and isize are the same type as one of the below.
#define FOR_EACH_NUMERIC(MACRO)                                                                    \
  MACRO(u8, std::uint8_t)                                                                          \
  MACRO(u16, std::uint16_t)                                                                        \
  MACRO(u32, std::uint32_t)                                                                        \
  MACRO(u64, std::uint64_t)                                                                        \
  MACRO(i8, std::int8_t)                                                                           \
  MACRO(i16, std::int16_t)                                                                         \
  MACRO(i32, std::int32_t)                                                                         \
  MACRO(i64, std::int64_t)                                                                         \
  MACRO(f32, float)                                                                                \
  MACRO(f64, double)

#define FOR_EACH_TRIVIAL_STD_VECTOR(MACRO)                                                         \
  FOR_EACH_NUMERIC(MACRO)                                                                          \
  MACRO(usize, std::size_t)                                                                        \
  MACRO(isize, rust::isize)

#define FOR_EACH_STD_VECTOR(MACRO)                                                                 \
  FOR_EACH_TRIVIAL_STD_VECTOR(MACRO)                                                               \
  MACRO(string, std::string)

#define FOR_EACH_RUST_VEC(MACRO)                                                                   \
  FOR_EACH_NUMERIC(MACRO)                                                                          \
  MACRO(bool, bool)                                                                                \
  MACRO(char, rust::detail::char_if_unique)                                                        \
  MACRO(usize, rust::detail::usize_if_unique)                                                      \
  MACRO(isize, rust::detail::isize_if_unique)                                                      \
  MACRO(string, rust::String)                                                                      \
  MACRO(str, rust::Str)

#define FOR_EACH_SHARED_PTR(MACRO)                                                                 \
  FOR_EACH_NUMERIC(MACRO)                                                                          \
  MACRO(bool, bool)                                                                                \
  MACRO(usize, std::size_t)                                                                        \
  MACRO(isize, rust::isize)                                                                        \
  MACRO(string, std::string)

extern "C" {
FOR_EACH_STD_VECTOR(STD_VECTOR_OPS)
FOR_EACH_TRIVIAL_STD_VECTOR(STD_VECTOR_TRIVIAL_OPS)
FOR_EACH_RUST_VEC(RUST_VEC_EXTERNS)
FOR_EACH_SHARED_PTR(SHARED_PTR_OPS)
}  // extern "C"

namespace rust {
inline namespace cxxbridge1 {
FOR_EACH_RUST_VEC(RUST_VEC_OPS)
}  // namespace cxxbridge1
}  // namespace rust
