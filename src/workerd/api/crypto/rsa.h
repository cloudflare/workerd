#pragma once

#include "crypto.h"
#include "keys.h"

#include <workerd/jsg/jsvalue.h>

#include <openssl/base.h>
#include <openssl/evp.h>

#include <kj/common.h>

namespace workerd::api {

class Rsa final {
 public:
  static kj::Maybe<Rsa> tryGetRsa(const EVP_PKEY* key);
  Rsa(RSA* rsa);

  size_t getModulusBits() const;
  size_t getModulusSize() const;

  inline const BIGNUM* getN() const {
    return n;
  }
  inline const BIGNUM* getE() const {
    return e;
  }
  inline const BIGNUM* getD() const {
    return d;
  }

  jsg::JsUint8Array getPublicExponent(jsg::Lock& js) KJ_WARN_UNUSED_RESULT;

  CryptoKey::AsymmetricKeyDetails getAsymmetricKeyDetail(jsg::Lock& js) const KJ_WARN_UNUSED_RESULT;

  jsg::JsArrayBuffer sign(
      jsg::Lock& js, kj::ArrayPtr<const kj::byte> data) const KJ_WARN_UNUSED_RESULT;

  static kj::Maybe<AsymmetricKeyData> fromJwk(
      jsg::Lock& js, KeyType keyType, const SubtleCrypto::JsonWebKey& jwk) KJ_WARN_UNUSED_RESULT;

  SubtleCrypto::JsonWebKey toJwk(
      KeyType keytype, kj::Maybe<kj::String> maybeHashAlgorithm) const KJ_WARN_UNUSED_RESULT;

  struct CipherOptions {
    const EVP_CIPHER* cipher;
    kj::ArrayPtr<const kj::byte> passphrase;
  };

  kj::String toPem(jsg::Lock& js,
      KeyEncoding encoding,
      KeyType keyType,
      kj::Maybe<CipherOptions> options = kj::none) const KJ_WARN_UNUSED_RESULT;

  jsg::JsArrayBuffer toDer(jsg::Lock& js,
      KeyEncoding encoding,
      KeyType keyType,
      kj::Maybe<CipherOptions> options = kj::none) const KJ_WARN_UNUSED_RESULT;

  using EncryptDecryptFunction = decltype(EVP_PKEY_encrypt);
  jsg::JsArrayBuffer cipher(jsg::Lock& js,
      EVP_PKEY_CTX* ctx,
      SubtleCrypto::EncryptAlgorithm&& algorithm,
      kj::ArrayPtr<const kj::byte> data,
      EncryptDecryptFunction encryptDecrypt,
      const EVP_MD* cipher) const KJ_WARN_UNUSED_RESULT;

  // The W3C standard itself doesn't describe any parameter validation but the conformance tests
  // do test "bad" exponents, likely because everyone uses OpenSSL that suffers from poor behavior
  // with these bad exponents (e.g. if an exponent < 3 or 65535 generates an infinite loop, a
  // library might be expected to handle such cases on its own, no?).
  static void validateRsaParams(jsg::Lock& js,
      size_t modulusLength,
      kj::ArrayPtr<kj::byte> publicExponent,
      bool isImport = false);

  static bool isRSAPrivateKey(kj::ArrayPtr<const kj::byte> keyData) KJ_WARN_UNUSED_RESULT;

  // Returns a user-facing description of a problem in the private key parameters, or kj::none if
  // none is found. Leaves the OpenSSL error queue as it was.
  kj::Maybe<kj::StringPtr> findKeyProblem() const KJ_WARN_UNUSED_RESULT;

  // Returns the BoringSSL reason name, such as "D_E_NOT_CONGRUENT_TO_1", if RSA_check_key() rejects
  // the key because of the private exponent d. Such a key can still sign and decrypt, because
  // BoringSSL usually uses the CRT parameters instead of d. It may also fail to, since
  // RSA_check_key() stops at the first problem and so may not have checked the CRT parameters.
  // Leaves the OpenSSL error queue as it was.
  kj::Maybe<kj::StringPtr> findPrivateExponentProblem() const KJ_WARN_UNUSED_RESULT;

 private:
  RSA* rsa;
  const BIGNUM* n = nullptr;
  const BIGNUM* e = nullptr;
  const BIGNUM* d = nullptr;
};

}  // namespace workerd::api
