// Copyright (c) 2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "impl.h"
#include "rsa.h"

#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/rsa.h>

#include <kj/test.h>

namespace workerd::api {
namespace {

KJ_TEST("Raw key equality returns false when an implementation does not support it") {
  class SecretKey final: public CryptoKey::Impl {
   public:
    SecretKey(): Impl(true, CryptoKeyUsageSet::encrypt()) {}
    using Impl::equals;

    kj::StringPtr getAlgorithmName() const override {
      return "test-secret";
    }
    CryptoKey::AlgorithmVariant getAlgorithm(jsg::Lock&) const override {
      return CryptoKey::KeyAlgorithm{"test-secret"};
    }
    bool equals(const Impl& other) const override {
      return this == &other;
    }
  };

  SecretKey key;
  const CryptoKey::Impl& impl = key;
  auto bytes = kj::heapArray<kj::byte>(32);
  KJ_EXPECT(impl.getType() == "secret");
  KJ_EXPECT(!impl.equals(bytes));
}

KJ_TEST("Crypto error conversion") {
  ClearErrorOnReturn clearErrorOnReturn;

  // Intentionally provide an error type not handled in throwOpensslError()
  // (RSA_R_CANNOT_RECOVER_MULTI_PRIME_KEY) that overlaps with an EC error that we do handle
  // (EC_R_INVALID_ENCODING). This test will fail if we do not check the library code of the error.
  // This test needs to be updated (e.g. with a different error code) if
  // RSA_R_CANNOT_RECOVER_MULTI_PRIME_KEY is added to the error types provided to users in
  // throwOpensslError().

  OPENSSL_PUT_ERROR(RSA, RSA_R_CANNOT_RECOVER_MULTI_PRIME_KEY);
  // Throw an exception based on BoringSSL error queue, expecting to get an internal error instead
  // of a DOMException
  KJ_EXPECT_THROW_MESSAGE("OpenSSL call failed", OSSLCALL(0));

  // EC_R_INVALID_ENCODING is one of the errors converted to user errors, test that it is converted
  // to a DOMException.
  OPENSSL_PUT_ERROR(EC, EC_R_INVALID_ENCODING);
  KJ_EXPECT_THROW_MESSAGE("jsg.DOMException(OperationError): Invalid point encoding.", OSSLCALL(0));
}

KJ_TEST("OSSLCALL_ON_FAILURE() runs its handler only if the call fails") {
  ClearErrorOnReturn clearErrorOnReturn;

  bool ran = false;
  OSSLCALL_ON_FAILURE(ran = true, 1);
  KJ_EXPECT(!ran);

  bool errorQueued = false;
  OPENSSL_PUT_ERROR(EC, EC_R_INVALID_ENCODING);
  KJ_EXPECT_THROW_MESSAGE("jsg.DOMException(OperationError): Invalid point encoding.",
      OSSLCALL_ON_FAILURE(errorQueued = ERR_peek_error() != 0, 0));
  KJ_EXPECT(errorQueued);
}

KJ_TEST("Multiple OpenSSL errors are all described") {
  ClearErrorOnReturn clearErrorOnReturn;

  OPENSSL_PUT_ERROR(EC, EC_R_INVALID_ENCODING);
  OPENSSL_PUT_ERROR(EC, EC_R_POINT_IS_NOT_ON_CURVE);
  KJ_EXPECT(tryDescribeOpensslErrors() == ": Invalid point encoding. Point is not on curve.."_kj);
}

kj::Own<RSA> generateRsaKey() {
  auto key = OSSL_NEW(RSA);
  auto exponent = OSSL_NEW(BIGNUM);
  KJ_ASSERT(BN_set_word(exponent.get(), RSA_F4));
  KJ_ASSERT(RSA_generate_key_ex(key.get(), 2048, exponent.get(), nullptr));
  return key;
}

// Returns a copy of `key` with the given private exponent and CRT exponents.
kj::Own<RSA> withPrivateExponents(
    const RSA& key, const BIGNUM* d, const BIGNUM* dp, const BIGNUM* dq) {
  auto copy = OSSL_NEW(RSA);
  KJ_ASSERT(
      RSA_set0_key(copy.get(), BN_dup(RSA_get0_n(&key)), BN_dup(RSA_get0_e(&key)), BN_dup(d)));
  KJ_ASSERT(RSA_set0_factors(copy.get(), BN_dup(RSA_get0_p(&key)), BN_dup(RSA_get0_q(&key))));
  KJ_ASSERT(RSA_set0_crt_params(copy.get(), BN_dup(dp), BN_dup(dq), BN_dup(RSA_get0_iqmp(&key))));
  return copy;
}

KJ_TEST("Rsa::findKeyProblem() leaves the OpenSSL error queue as it was") {
  ClearErrorOnReturn clearErrorOnReturn;

  auto valid = generateRsaKey();
  const BIGNUM* d = RSA_get0_d(valid.get());
  // A key whose CRT exponents are d, which fails RSA_check_key().
  auto rsa = withPrivateExponents(*valid, d, d, d);

  OPENSSL_PUT_ERROR(EC, EC_R_INVALID_ENCODING);
  auto queued = ERR_peek_last_error();

  KJ_EXPECT(Rsa(rsa.get()).findKeyProblem() ==
      "the CRT exponents or coefficient (\"dp\", \"dq\", \"qi\") are incorrect."_kj);

  KJ_EXPECT(ERR_get_error() == queued);
  KJ_EXPECT(ERR_get_error() == 0);
}

KJ_TEST("Rsa::findPrivateExponentProblem() reports only problems with d") {
  ClearErrorOnReturn clearErrorOnReturn;

  auto valid = generateRsaKey();
  const BIGNUM* d = RSA_get0_d(valid.get());
  const BIGNUM* dp = RSA_get0_dmp1(valid.get());
  const BIGNUM* dq = RSA_get0_dmq1(valid.get());

  KJ_EXPECT(Rsa(valid.get()).findPrivateExponentProblem() == kj::none);

  auto wrongD = withPrivateExponents(*valid, dp, dp, dq);
  KJ_EXPECT(Rsa(wrongD.get()).findPrivateExponentProblem() == "D_E_NOT_CONGRUENT_TO_1"_kj);

  auto dEqualsN = withPrivateExponents(*valid, RSA_get0_n(valid.get()), dp, dq);
  KJ_EXPECT(Rsa(dEqualsN.get()).findPrivateExponentProblem() == "D_OUT_OF_RANGE"_kj);

  // Rejected because of the CRT exponents, and can't sign: they're d, which is wider than p and q.
  auto wrongCrt = withPrivateExponents(*valid, d, d, d);
  KJ_EXPECT(Rsa(wrongCrt.get()).findPrivateExponentProblem() == kj::none);

  // Rejected because n isn't the product of p and q, and can't sign.
  auto otherPrimes = generateRsaKey();
  auto mismatchedPrimes = OSSL_NEW(RSA);
  KJ_ASSERT(RSA_set0_key(mismatchedPrimes.get(), BN_dup(RSA_get0_n(valid.get())),
      BN_dup(RSA_get0_e(valid.get())), BN_dup(d)));
  KJ_ASSERT(RSA_set0_factors(mismatchedPrimes.get(), BN_dup(RSA_get0_p(otherPrimes.get())),
      BN_dup(RSA_get0_q(otherPrimes.get()))));
  KJ_ASSERT(RSA_set0_crt_params(mismatchedPrimes.get(), BN_dup(RSA_get0_dmp1(otherPrimes.get())),
      BN_dup(RSA_get0_dmq1(otherPrimes.get())), BN_dup(RSA_get0_iqmp(otherPrimes.get()))));
  KJ_EXPECT(Rsa(mismatchedPrimes.get()).findPrivateExponentProblem() == kj::none);

  ERR_clear_error();
  OPENSSL_PUT_ERROR(EC, EC_R_INVALID_ENCODING);
  auto queued = ERR_peek_last_error();
  KJ_EXPECT(Rsa(wrongD.get()).findPrivateExponentProblem() != kj::none);
  KJ_EXPECT(ERR_get_error() == queued);
  KJ_EXPECT(ERR_get_error() == 0);
}

KJ_TEST("RSA_R_KEY_SIZE_TOO_SMALL is a user-facing error") {
  ClearErrorOnReturn clearErrorOnReturn;

  // RSA_R_KEY_SIZE_TOO_SMALL should be converted to a DOMException(OperationError) rather than
  // an internal error (which would generate Sentry noise).
  OPENSSL_PUT_ERROR(RSA, RSA_R_KEY_SIZE_TOO_SMALL);
  KJ_EXPECT_THROW_MESSAGE(
      "jsg.DOMException(OperationError): RSA key size is too small.", OSSLCALL(0));
}

KJ_TEST("RSA_R_INTERNAL_ERROR is a user-facing error") {
  ClearErrorOnReturn clearErrorOnReturn;

  // RSA_R_INTERNAL_ERROR should be converted to a DOMException(OperationError) rather than
  // an internal error. This error occurs during RSA signing when the private key computation
  // or post-sign verification fails (e.g. due to corrupted key material).
  OPENSSL_PUT_ERROR(RSA, RSA_R_INTERNAL_ERROR);
  KJ_EXPECT_THROW_MESSAGE("jsg.DOMException(OperationError): RSA operation failed.", OSSLCALL(0));
}

}  // namespace
}  // namespace workerd::api
