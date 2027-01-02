// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once
// INTERNAL CRYPTO IMPLEMENTATION FILE
//
// Don't include this file unless your name is "crypto*.c++".

#include "crypto.h"

// For fastEncodeBase64Url, widely used in crypto implementation
// NOLINTNEXTLINE(misc-include-cleaner)
#include <workerd/api/util.h>
#include <workerd/jsg/jsvalue.h>

#include <ncrypto.h>
#include <openssl/base.h>
#include <openssl/bn.h>
#include <openssl/err.h>

#include <kj/encoding.h>

#include <cmath>

using BIGNUM = struct bignum_st;

// Wrap calls to OpenSSL's EVP_* interface (and similar APIs) in this macro to
// deal with errors.
#define OSSLCALL(...) OSSLCALL_IMPL((__VA_ARGS__), #__VA_ARGS__, )

// Like OSSLCALL(), but if the call fails, first runs `onFailure` with the OpenSSL errors still
// queued. `onFailure` can throw a more specific error.
#define OSSLCALL_ON_FAILURE(onFailure, ...) OSSLCALL_IMPL((__VA_ARGS__), #__VA_ARGS__, onFailure)

#define OSSLCALL_IMPL(call, code, onFailure)                                                       \
  if (call != 1) {                                                                                 \
    onFailure;                                                                                     \
    ::workerd::api::throwOpensslError(__FILE__, __LINE__, code);                                   \
  }

#define UNWRAP_JWK_BIGNUM(value, ...)                                                              \
  JSG_REQUIRE_NONNULL(decodeBase64Url(JSG_REQUIRE_NONNULL((value), __VA_ARGS__)), __VA_ARGS__)

namespace workerd::api {

struct OpensslUntranslatedError {
  kj::StringPtr library;
  kj::StringPtr reasonName;
};

// Call to throw an exception based on the OpenSSL error code. Usually, you should wrap your call
// in OSSLCALL() to have this invoked automatically.
//
// Some error codes are translated into application-visible errors of type
// `DOMException(OperationError)`, but most errors are considered internal errors.
KJ_NORETURN(void throwOpensslError(const char* file, int line, kj::StringPtr code));

// Consumes the entire OpenSSL error queue & converts it either into friendly names or the raw
// (unfriendly) name that OpenSSL gives the error code.
kj::Vector<kj::OneOf<kj::StringPtr, OpensslUntranslatedError>> consumeAllOpensslErrors();

// Returns a description of the OpenSSL errors (starting with ": ") in the stack & clears them if
// there are any. The expected usage is something like:
//   JSG_REQUIRE(<some OpenSSL call succeeds>, OperationError, "This thing went wrong",
//       tryDescribeOpensslErrors());
// This way if there are any OpenSSL errors to describe it will get rendered as:
//   "jsg.DOMException(OperationError): This thing went wrong: <description>."
// and if there aren't, then this will get rendered as:
//   "jsg.DOMException(OperationError): This thing went wrong."
kj::String tryDescribeOpensslErrors(kj::StringPtr defaultIfNoError = nullptr);

// Like tryDescribeOpensslErrors but dumps all OpenSSL errors even if not user-facing. This is for
// use with `Internal` errors passed to JSG which automagically strip all contextual information so
// that these errors only end up in Sentry.
kj::String internalDescribeOpensslErrors();

// Helper for implementing `sign()`, `digest()` and `importKey()`. Returns a pair containing a
// StringPtr to the normalized name of the given algorithm and the EVP_MD type to use with
// OpenSSL's EVP interface.
//
// Throws if the given algorithm isn't supported.
std::pair<kj::StringPtr, const EVP_MD*> lookupDigestAlgorithm(kj::StringPtr algorithm);

// Looks up a digest by the name a node:crypto API was given, such as createHash() or
// pbkdf2Sync(). BoringSSL only knows its own spelling of each name, so on a miss this also
// accepts the other SHA-1 and SHA-2 names OpenSSL 3 knows, such as "sha-256", "SHA2-512" and
// the digest's OID, in any case, as Node.js does. Returns nullptr for an unknown name.
const EVP_MD* getNodeDigestByName(kj::StringPtr name);

// kj::decodeBase64 doesn't know how to parse URL-encoded variants.
// https://en.wikipedia.org/wiki/Base64#URL_applications
// Due to this, the input string is modified prior to passing to kj::decodeBase64. The mutation
// isn't actually required & it's possible that a non-mutating variant could be written. That's more
// complex to implement outside of kj::decodeBase64 though and the mutating variant is easier to
// implement as a wrapper. Could be sufficient to just add a "urlEncoded" boolean so that
// kj::decodeBase64 can do this in-situ for both cases.
kj::EncodingResult<kj::Array<kj::byte>> decodeBase64Url(kj::String text);

inline int normalizeAesGcmTagLength(double tagLength) {
  if (!jsg::isFinite(tagLength)) return 0;
  JSG_REQUIRE(
      tagLength <= static_cast<int>(kj::maxValue) && tagLength >= static_cast<int>(kj::minValue),
      TypeError, "AES-GCM tagLength is outside the integer range.");
  return static_cast<int>(tagLength);
}

inline void validateAesGcmTagLength(int tagLength) {
  switch (tagLength) {
    case 32:
    case 64:
    case 96:
    case 104:
    case 112:
    case 120:
    case 128:
      return;
    default:
      JSG_FAIL_REQUIRE(DOMOperationError, "Invalid AES-GCM tag length ", tagLength, ".");
  }
}

inline void validateChacha20Poly1305TagLength(double tagLength) {
  JSG_REQUIRE(jsg::isFinite(tagLength), TypeError, "ChaCha20-Poly1305 tagLength must be finite.");
  tagLength = std::trunc(tagLength);
  JSG_REQUIRE(tagLength >= 0 && tagLength <= 255, TypeError,
      "ChaCha20-Poly1305 tagLength must be an octet.");
  JSG_REQUIRE(
      tagLength == 128, DOMOperationError, "ChaCha20-Poly1305 tag length must be 128 bits.");
}

// WebCrypto likes to allow algorithms to be specified as a simple string name, or as a struct
// containing a `name` field and possibly other fields. This helper collapses that.
template <typename T>
T interpretAlgorithmParam(kj::OneOf<kj::String, T>&& param) {
  if (param.template is<kj::String>()) {
    T result;
    result.name = kj::mv(param.template get<kj::String>());
    return result;
  } else {
    return kj::mv(param.template get<T>());
  }
}

// Like `interpretAlgorithmParam` but just get the algorithm name. Works with const input.
template <typename T>
kj::StringPtr getAlgorithmName(const kj::OneOf<kj::String, T>& param) {
  if (param.template is<kj::String>()) {
    return param.template get<kj::String>();
  } else {
    return param.template get<T>().name;
  }
}

class CryptoKey::Impl {
 public:
  // C++ API

  using ImportFunc = kj::Own<Impl>(jsg::Lock& js,
      kj::StringPtr normalizedName,
      kj::StringPtr format,
      SubtleCrypto::ImportKeyData keyData,
      SubtleCrypto::ImportKeyAlgorithm&& algorithm,
      bool extractable,
      kj::ArrayPtr<const kj::String> keyUsages);

  static ImportFunc importAes;
  static ImportFunc importChacha20Poly1305;
  static ImportFunc importHmac;
  static ImportFunc importPbkdf2;
  static ImportFunc importHkdf;
  static ImportFunc importRsa;
  static ImportFunc importEcdsa;
  static ImportFunc importEcdh;
  static ImportFunc importEddsa;
  static ImportFunc importRsaRaw;
  static ImportFunc importMlDsa;
  static ImportFunc importMlKem;
  static ImportFunc importHybridKem;

  using GenerateFunc = kj::OneOf<jsg::Ref<CryptoKey>, CryptoKeyPair>(jsg::Lock& js,
      kj::StringPtr normalizedName,
      SubtleCrypto::GenerateKeyAlgorithm&& algorithm,
      bool extractable,
      kj::ArrayPtr<const kj::String> keyUsages);

  static GenerateFunc generateAes;
  static GenerateFunc generateChacha20Poly1305;
  static GenerateFunc generateHmac;
  static GenerateFunc generateRsa;
  static GenerateFunc generateEcdsa;
  static GenerateFunc generateEcdh;
  static GenerateFunc generateEddsa;
  static GenerateFunc generateMlDsa;
  static GenerateFunc generateMlKem;
  static GenerateFunc generateHybridKem;

  Impl(bool extractable, CryptoKeyUsageSet usages): extractable(extractable), usages(usages) {}

  static kj::Own<CryptoKey::Impl> from(jsg::Lock& js, kj::Own<EVP_PKEY> key);

  bool isExtractable() const {
    return extractable;
  }

  // Throws the errors exportKey() and wrapKey() raise for a key they can't export, in the order
  // the spec checks them: NotSupportedError, then InvalidAccessError.
  void requireExportable() const;

  CryptoKeyUsageSet getUsages() const {
    return usages;
  }

  virtual jsg::JsArrayBuffer encrypt(jsg::Lock& js,
      SubtleCrypto::EncryptAlgorithm&& algorithm,
      kj::ArrayPtr<const kj::byte> plainText) const {
    JSG_FAIL_REQUIRE(DOMNotSupportedError, "The encrypt operation is not implemented for \"",
        getAlgorithmName(), "\".");
  }
  virtual jsg::JsArrayBuffer decrypt(jsg::Lock& js,
      SubtleCrypto::EncryptAlgorithm&& algorithm,
      kj::ArrayPtr<const kj::byte> cipherText) const {
    JSG_FAIL_REQUIRE(DOMNotSupportedError, "The decrypt operation is not implemented for \"",
        getAlgorithmName(), "\".");
  }

  virtual jsg::JsArrayBuffer sign(jsg::Lock& js,
      SubtleCrypto::SignAlgorithm&& algorithm,
      kj::ArrayPtr<const kj::byte> data) const {
    JSG_FAIL_REQUIRE(DOMNotSupportedError, "The sign operation is not implemented for \"",
        getAlgorithmName(), "\".");
  }
  virtual bool verify(jsg::Lock& js,
      SubtleCrypto::SignAlgorithm&& algorithm,
      kj::ArrayPtr<const kj::byte> signature,
      kj::ArrayPtr<const kj::byte> data) const {
    JSG_FAIL_REQUIRE(DOMNotSupportedError, "The verify operation is not implemented for \"",
        getAlgorithmName(), "\".");
  }

  virtual jsg::JsArrayBuffer deriveBits(jsg::Lock& js,
      SubtleCrypto::DeriveKeyAlgorithm&& algorithm,
      kj::Maybe<uint32_t> length) const {
    JSG_FAIL_REQUIRE(DOMNotSupportedError,
        "The deriveKey and deriveBits operations are not implemented for \"", getAlgorithmName(),
        "\".");
  }

  // Returns {sharedKey, ciphertext} as a pair of byte arrays for KEM encapsulation.
  virtual std::pair<jsg::JsArrayBuffer, jsg::JsArrayBuffer> encapsulate(jsg::Lock& js) const {
    JSG_FAIL_REQUIRE(DOMNotSupportedError, "The encapsulate operation is not implemented for \"",
        getAlgorithmName(), "\".");
  }

  // Returns the shared key bytes for KEM decapsulation.
  virtual jsg::JsArrayBuffer decapsulate(
      jsg::Lock& js, kj::ArrayPtr<const kj::byte> ciphertext) const {
    JSG_FAIL_REQUIRE(DOMNotSupportedError, "The decapsulate operation is not implemented for \"",
        getAlgorithmName(), "\".");
  }
  // Returns a new public key Impl derived from this private key.
  virtual kj::Own<CryptoKey::Impl> getPublicKey(jsg::Lock& js, CryptoKeyUsageSet usages) const {
    JSG_FAIL_REQUIRE(DOMNotSupportedError, "The getPublicKey operation is not implemented for \"",
        getAlgorithmName(), "\".");
  }
  virtual jsg::JsArrayBuffer wrapKey(jsg::Lock& js,
      SubtleCrypto::EncryptAlgorithm&& algorithm,
      kj::ArrayPtr<const kj::byte> unwrappedKey) const {
    // For many algorithms, wrapKey() is the same as encrypt(), so as a convenience the default
    // implementation just forwards to it.
    return encrypt(js, kj::mv(algorithm), unwrappedKey);
  }

  virtual jsg::JsArrayBuffer unwrapKey(jsg::Lock& js,
      SubtleCrypto::EncryptAlgorithm&& algorithm,
      kj::ArrayPtr<const kj::byte> wrappedKey) const {
    // For many algorithms, unwrapKey() is the same as decrypt(), so as a convenience the default
    // implementation just forwards to it.
    return decrypt(js, kj::mv(algorithm), wrappedKey);
  }

  // Whether the algorithm supports the Web Crypto export key operation. Override it to return
  // false in any Impl that doesn't override exportKey().
  virtual bool supportsExport() const {
    return true;
  }

  virtual SubtleCrypto::ExportKeyData exportKey(jsg::Lock& js, kj::StringPtr format) const {
    JSG_FAIL_REQUIRE(DOMNotSupportedError, "Unrecognized or unsupported export of \"",
        getAlgorithmName(), "\" requested.");
  }

  // The exportKeyExt variant is used by the Node.js crypto module. It allows the caller to
  // specify a broader range of export formats and types that are not supported by Web
  // Crypto. For instance, Web Crypto limits the export of public keys to only the spki or
  // jwk formats, while Node.js allows pkcs1 or spki formatted as either pem, der, or jwk.
  // For private keys, Node.js allows optionally encrypting the private key using a given
  // cipher and passphrase.
  // Rather than modify the existing exportKey API, we add this new variant to support the
  // Node.js implementation without risking breaking the Web Crypto impl.
  virtual jsg::JsUint8Array exportKeyExt(jsg::Lock& js,
      kj::StringPtr format,
      kj::StringPtr type,
      jsg::Optional<kj::String> cipher = kj::none,
      jsg::Optional<kj::Array<kj::byte>> passphrase = kj::none) const {
    JSG_FAIL_REQUIRE(DOMNotSupportedError, "Unrecognized or unsupported export of \"",
        getAlgorithmName(), "\" requested.");
  }

  virtual kj::StringPtr getAlgorithmName() const = 0;

  // The size in bytes of the key material for Node.js secret keys.
  virtual size_t getSymmetricKeySize() const {
    return 0;
  }

  virtual CryptoKey::AsymmetricKeyDetails getAsymmetricKeyDetail(jsg::Lock& js) const {
    JSG_FAIL_REQUIRE(DOMNotSupportedError,
        "The getAsymmetricKeyDetail operation is not implemented for \"", getAlgorithmName(),
        "\".");
  }

  // JS API implementation

  virtual AlgorithmVariant getAlgorithm(jsg::Lock& js) const = 0;
  virtual kj::StringPtr getType() const {
    return "secret"_kj;
  }

  virtual bool equals(const Impl& other) const = 0;
  virtual bool equals(const kj::Array<kj::byte>& other) const;

  virtual kj::StringPtr jsgGetMemoryName() const {
    return "CryptoKey::Impl";
  }
  virtual size_t jsgGetMemorySelfSize() const {
    return sizeof(Impl);
  }
  virtual void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const {}

  virtual bool verifyX509Public(const X509* cert) const {
    return false;
  }
  virtual bool verifyX509Private(const X509* cert) const {
    return false;
  }

  virtual void visitForGc(jsg::GcVisitor& visitor) {
    // By default, nothing to visit.
  }

 private:
  const bool extractable;
  const CryptoKeyUsageSet usages;
};

struct CryptoAlgorithm {
  // Name, in canonical (all-uppercase) format.
  kj::StringPtr name;

  // Functions to import / generate keys for this algorithm. If nullptr, the respective
  // operation isn't allowed.
  CryptoKey::Impl::ImportFunc* importFunc = nullptr;

  // Functions to import / generate keys for this algorithm. If nullptr, the respective
  // operation isn't allowed.
  CryptoKey::Impl::GenerateFunc* generateFunc = nullptr;
  // TODO(cleanup): I have these as pointers instead of maybe-references because the references
  //   would have to be const in order to enable const-copying, but it turns out you cannot specify
  //   `const` on a reference-to-function (the compiler ignores it as "redundant", but then
  //   template metaprogramming cannot recognize it as const). Maybe we can fix this in KJ, by
  //   making `RemoveConstOrDisable` recognize function references are inherently const.

  // Allow comparison by name, case-insensitive. This is a convenience for placing in an std::set.
  inline bool operator==(const CryptoAlgorithm& other) const {
    return strcasecmp(name.cStr(), other.name.cStr()) == 0;
  }
  // Allow comparison by name, case-insensitive. This is a convenience for placing in an std::set.
  inline bool operator<(const CryptoAlgorithm& other) const {
    return strcasecmp(name.cStr(), other.name.cStr()) < 0;
  }
  // TODO(cleanup): I'd rather use kj::Table with HashIndex but we need a case-insensitive hash
  //   function, which seemed slightly too annoying to implement now.
};

class SslArrayDisposer: public kj::ArrayDisposer {
 public:
  static const SslArrayDisposer INSTANCE;

  void disposeImpl(void* firstElement,
      size_t elementSize,
      size_t elementCount,
      size_t capacity,
      void (*destroyElement)(void*)) const override;
};

template <typename T, void (*sslFree)(T*)>
class SslDisposer: public kj::Disposer {
 public:
  static const SslDisposer INSTANCE;

 protected:
  void disposeImpl(void* pointer) const override {
    sslFree(reinterpret_cast<T*>(pointer));
  }
};

template <typename T, void (*sslFree)(T*)>
const SslDisposer<T, sslFree> SslDisposer<T, sslFree>::INSTANCE;

#define OSSLCALL_OWN(T, code, ...)                                                                 \
  ({                                                                                               \
    T* result = code;                                                                              \
    JSG_REQUIRE(result != nullptr, ##__VA_ARGS__);                                                 \
    kj::Own<T>(result, workerd::api::SslDisposer<T, &T##_free>::INSTANCE);                         \
  })

#define OSSL_NEW(T, ...)                                                                           \
  OSSLCALL_OWN(T, T##_new(__VA_ARGS__), InternalDOMOperationError, "Error allocating crypto")

#define BIGNUM_new BN_new
#define BIGNUM_free BN_clear_free
// BIGNUM obnoxiously doesn't follow the naming convention...
// Using BN_clear_free here ensures that any potentially sensitive information in the
// BIGNUM is also cleansed when it is freed.

using UniqueBignum = std::unique_ptr<BIGNUM, void (*)(BIGNUM*)>;
kj::Maybe<kj::Own<BIGNUM>> toBignum(kj::ArrayPtr<const kj::byte> data);
BIGNUM* toBignumUnowned(kj::ArrayPtr<const kj::byte> data);
// Like toBignumUnowned but returns a UniqueBignum for RAII. Use .release() to transfer
// ownership to RSA_set0_key etc.
UniqueBignum toBignumOwned(kj::ArrayPtr<const kj::byte> data);
kj::Maybe<kj::Array<kj::byte>> bignumToArray(const BIGNUM& bignum);
kj::Maybe<kj::Array<kj::byte>> bignumToArrayPadded(const BIGNUM& bignum);
kj::Maybe<kj::Array<kj::byte>> bignumToArrayPadded(const BIGNUM& bignum, size_t paddedLength);
kj::Maybe<jsg::JsUint8Array> bignumToArray(jsg::Lock& js, const BIGNUM& bignum);
kj::Maybe<jsg::JsUint8Array> bignumToArrayPadded(jsg::Lock& js, const BIGNUM& bignum);
kj::Maybe<jsg::JsUint8Array> bignumToArrayPadded(
    jsg::Lock& js, const BIGNUM& bignum, size_t paddedLength);
kj::Own<BIGNUM> newBignum();

#define OSSL_BIO_MEM()                                                                             \
  ({                                                                                               \
    BIO* result = BIO_new(BIO_s_mem());                                                            \
    JSG_REQUIRE(result != nullptr, InternalDOMOperationError, "Error allocating crypto");          \
    kj::Own<BIO>(result, workerd::api::SslDisposer<BIO, &BIO_free_all>::INSTANCE);                 \
  })

// Adopted from Node.js' crypto implementation. the MarkPopErrorOnReturn
// and ClearErrorOnReturn mechanisms make working with the openssl error
// stack a bit easier...
struct MarkPopErrorOnReturn {
  MarkPopErrorOnReturn() {
    ERR_set_mark();
  }
  ~MarkPopErrorOnReturn() {
    ERR_pop_to_mark();
  }
  KJ_DISALLOW_COPY_AND_MOVE(MarkPopErrorOnReturn);
};

struct ClearErrorOnReturn {
  ClearErrorOnReturn() {
    ERR_clear_error();
  }
  ~ClearErrorOnReturn() {
    ERR_clear_error();
  }
  KJ_DISALLOW_COPY_AND_MOVE(ClearErrorOnReturn);

  uint32_t peekError() {
    return ERR_peek_error();
  }
  uint32_t consumeError() {
    return ERR_get_error();
  }
};

// Returns ceil(a / b) for integers (std::ceil always returns a floating point result).
template <typename T>
static inline T integerCeilDivision(T a, T b) {
  static_assert(std::is_unsigned_v<T>);
  return a == 0 ? 0 : 1 + (a - 1) / b;
}

// A wrapper for kj::Array<kj::byte> that will ensure the memory is overwritten
// with zeroes when destroyed.
class ZeroOnFree {
 public:
  inline ZeroOnFree(kj::Array<kj::byte>&& inner): inner(kj::mv(inner)) {}
  ~ZeroOnFree() noexcept(false);

  inline size_t size() const {
    return inner.size();
  }
  inline const kj::byte* begin() const {
    return inner.begin();
  }
  inline operator kj::ArrayPtr<const kj::byte>() const {
    return inner.asPtr();
  }
  inline operator const kj::Array<kj::byte>&() const {
    return inner;
  }
  inline kj::ArrayPtr<kj::byte> asPtr() {
    return inner.asPtr();
  }
  inline kj::ArrayPtr<const kj::byte> asPtr() const {
    return inner.asPtr();
  }

 private:
  kj::Array<kj::byte> inner;
};

// Check that the requested number of iterations for a key-derivation function
// is acceptable. If the requested iterations is not acceptable, a JS error will
// be thrown. Otherwise the method will return normally.
// Largest standard DH group (modp18) is 8192 bits.
constexpr uint32_t kMaxPrimeBits = 8192;

void checkPbkdfLimits(jsg::Lock& js, size_t iterations);
void checkScryptLimits(jsg::Lock& js, uint32_t N, uint32_t r, uint32_t p);

// Either succeeds with exactly |length| bytes of cryptographically
// strong pseudo-random data, or fails. This function may block.
// Don't assume anything about the contents of |buffer| on error.
// As a special case, |length == 0| can be used to check if the CSPRNG
// is properly seeded without consuming entropy.
bool CSPRNG(kj::ArrayPtr<kj::byte> buffer);

kj::Own<CryptoKey::Impl> fromRsaKey(jsg::Lock& js, kj::Own<EVP_PKEY> key);
kj::Own<CryptoKey::Impl> fromEcKey(kj::Own<EVP_PKEY> key);
kj::Own<CryptoKey::Impl> fromEd25519Key(kj::Own<EVP_PKEY> key);

// If the input bytes are a valid ASN.1 sequence, return them minus the prefix.
kj::Maybe<kj::ArrayPtr<const kj::byte>> tryGetAsn1Sequence(kj::ArrayPtr<const kj::byte> data);

template <typename T = const kj::byte>
ncrypto::Buffer<T> ToNcryptoBuffer(kj::ArrayPtr<T> array) {
  return ncrypto::Buffer<T>(array.begin(), array.size());
}

kj::Maybe<kj::Array<kj::byte>> simdutfBase64UrlDecode(kj::StringPtr input);
kj::Maybe<jsg::JsUint8Array> simdutfBase64UrlDecode(jsg::Lock& js, kj::StringPtr input);
jsg::JsUint8Array simdutfBase64UrlDecodeChecked(
    jsg::Lock& js, kj::StringPtr input, kj::StringPtr error);

}  // namespace workerd::api

KJ_DECLARE_NON_POLYMORPHIC(DH);
KJ_DECLARE_NON_POLYMORPHIC(EC_KEY);
KJ_DECLARE_NON_POLYMORPHIC(EC_POINT);
KJ_DECLARE_NON_POLYMORPHIC(EC_GROUP);
KJ_DECLARE_NON_POLYMORPHIC(BN_CTX);
KJ_DECLARE_NON_POLYMORPHIC(EVP_PKEY);
KJ_DECLARE_NON_POLYMORPHIC(EVP_PKEY_CTX);
KJ_DECLARE_NON_POLYMORPHIC(RSA);
// Tell KJ that these OpenSSL types are non-polymorphic so that they can be wrapped in kj::Own.
