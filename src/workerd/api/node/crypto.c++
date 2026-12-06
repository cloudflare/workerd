// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
#include "crypto.h"

#include <workerd/api/crypto/digest.h>
#include <workerd/api/crypto/impl.h>
#include <workerd/api/crypto/kdf.h>
#include <workerd/api/crypto/prime.h>
#include <workerd/api/crypto/spkac.h>
#include <workerd/jsg/jsg.h>

#include <ncrypto.h>

#include <string_view>

using namespace std::string_view_literals;

namespace workerd::api::node {
namespace {
// BoringSSL does not tolerate null pointers even when the length is zero.
// JsBufferSource::asArrayPtr() can return {nullptr, 0} for empty buffers,
// so we ensure a non-null pointer before passing to OpenSSL.
kj::ArrayPtr<kj::byte> nonNullBytes(kj::ArrayPtr<kj::byte> ptr) {
  static kj::byte DUMMY = 0;
  return ptr == nullptr ? kj::arrayPtr(&DUMMY, 0) : ptr;
}
}  // namespace

// ======================================================================================
#pragma region KDF

jsg::JsArrayBuffer CryptoImpl::getHkdf(jsg::Lock& js,
    kj::String hash,
    jsg::JsBufferSource key,
    jsg::JsBufferSource salt,
    jsg::JsBufferSource info,
    uint32_t length) {
  // The Node.js version of the HKDF is a bit different from the Web Crypto API
  // version. For one, the length here specifies the number of bytes, whereas
  // in Web Crypto the length is expressed in the number of bits. Second, the
  // Node.js implementation allows for a broader range of possible digest
  // algorithms whereas the Web Crypto API only allows for a few specific ones.
  // Third, the Node.js implementation enforces max size limits on the key,
  // salt, and info parameters. Fourth, the Web Crypto API relies on the key
  // being a CryptoKey object, whereas the Node.js implementation here takes a
  // raw byte array.
  auto digest = ncrypto::getDigestByName(hash.begin());

  JSG_REQUIRE_NONNULL(digest, TypeError, "Invalid Hkdf digest: ", hash);
  JSG_REQUIRE(info.size() <= INT32_MAX, RangeError, "Hkdf failed: info is too large");
  JSG_REQUIRE(salt.size() <= INT32_MAX, RangeError, "Hkdf failed: salt is too large");
  JSG_REQUIRE(key.size() <= INT32_MAX, RangeError, "Hkdf failed: key is too large");
  JSG_REQUIRE(ncrypto::checkHkdfLength(digest, length), RangeError, "Invalid Hkdf key length");

  return JSG_REQUIRE_NONNULL(api::hkdf(js, length, digest, nonNullBytes(key.asArrayPtr()),
                                 nonNullBytes(salt.asArrayPtr()), nonNullBytes(info.asArrayPtr())),
      Error, "Hkdf failed");
}

jsg::JsArrayBuffer CryptoImpl::getPbkdf(jsg::Lock& js,
    jsg::JsBufferSource password,
    jsg::JsBufferSource salt,
    uint32_t num_iterations,
    uint32_t keylen,
    kj::String name) {
  // The Node.js version of the PBKDF2 is a bit different from the Web Crypto API.
  // For one, the Node.js implementation allows for a broader range of possible
  // digest algorithms whereas the Web Crypto API only allows for a few specific ones.
  // Second, the Node.js implementation enforces max size limits on the password and
  // salt parameters.
  auto digest = ncrypto::getDigestByName(name.begin());

  JSG_REQUIRE_NONNULL(
      digest, TypeError, "Invalid Pbkdf2 digest: ", name, internalDescribeOpensslErrors());
  JSG_REQUIRE(password.size() <= INT32_MAX, RangeError, "Pbkdf2 failed: password is too large");
  JSG_REQUIRE(salt.size() <= INT32_MAX, RangeError, "Pbkdf2 failed: salt is too large");
  // Note: The user could DoS us by selecting a very high iteration count. As with the Web Crypto
  // API, intentionally limit the maximum iteration count.
  checkPbkdfLimits(js, num_iterations);
  JSG_REQUIRE(ncrypto::checkHkdfLength(digest, keylen), RangeError,
      "Pbkdf2 failed: derived key length exceeds maximum for this hash");

  return JSG_REQUIRE_NONNULL(
      api::pbkdf2(js, keylen, num_iterations, digest, nonNullBytes(password.asArrayPtr()),
          nonNullBytes(salt.asArrayPtr())),
      Error, "Pbkdf2 failed");
}

jsg::JsArrayBuffer CryptoImpl::getScrypt(jsg::Lock& js,
    jsg::JsBufferSource password,
    jsg::JsBufferSource salt,
    uint32_t N,
    uint32_t r,
    uint32_t p,
    uint32_t maxmem,
    uint32_t keylen) {
  JSG_REQUIRE(password.size() <= INT32_MAX, RangeError, "Scrypt failed: password is too large");
  JSG_REQUIRE(salt.size() <= INT32_MAX, RangeError, "Scrypt failed: salt is too large");
  checkScryptLimits(js, N, r, p);

  return JSG_REQUIRE_NONNULL(
      api::scrypt(js, keylen, N, r, p, maxmem, nonNullBytes(password.asArrayPtr()),
          nonNullBytes(salt.asArrayPtr())),
      Error, "Scrypt failed");
}
#pragma endregion  // KDF

// ======================================================================================
#pragma region SPKAC

bool CryptoImpl::verifySpkac(jsg::Lock& js, jsg::JsBufferSource input) {
  return workerd::api::verifySpkac(nonNullBytes(input.asArrayPtr()));
}

kj::Maybe<jsg::JsUint8Array> CryptoImpl::exportPublicKey(jsg::Lock& js, jsg::JsBufferSource input) {
  return workerd::api::exportPublicKey(js, nonNullBytes(input.asArrayPtr()));
}

kj::Maybe<jsg::JsUint8Array> CryptoImpl::exportChallenge(jsg::Lock& js, jsg::JsBufferSource input) {
  return workerd::api::exportChallenge(js, nonNullBytes(input.asArrayPtr()));
}
#pragma endregion  // SPKAC

// ======================================================================================
#pragma region Primes

jsg::JsArrayBuffer CryptoImpl::randomPrime(jsg::Lock& js,
    uint32_t size,
    bool safe,
    jsg::Optional<jsg::JsBufferSource> add_buf,
    jsg::Optional<jsg::JsBufferSource> rem_buf) {
  return workerd::api::randomPrime(js, size, safe,
      add_buf.map([&](jsg::JsBufferSource& buf) mutable { return nonNullBytes(buf.asArrayPtr()); }),
      rem_buf.map(
          [&](jsg::JsBufferSource& buf) mutable { return nonNullBytes(buf.asArrayPtr()); }));
}

bool CryptoImpl::checkPrimeSync(
    jsg::Lock& js, jsg::JsBufferSource bufferView, uint32_t num_checks) {
  return workerd::api::checkPrime(nonNullBytes(bufferView.asArrayPtr()), num_checks);
}
#pragma endregion  // Primes

// ======================================================================================
#pragma region Hmac
jsg::Ref<CryptoImpl::HmacHandle> CryptoImpl::HmacHandle::constructor(
    jsg::Lock& js, kj::String algorithm, KeyParam key) {
  KJ_SWITCH_ONEOF(key) {
    KJ_CASE_ONEOF(key_data, jsg::JsBufferSource) {
      return js.alloc<HmacHandle>(HmacContext(js, algorithm, nonNullBytes(key_data.asArrayPtr())));
    }
    KJ_CASE_ONEOF(key, jsg::Ref<CryptoKey>) {
      return js.alloc<HmacHandle>(HmacContext(js, algorithm, key->impl.get()));
    }
  }
  KJ_UNREACHABLE;
}

int CryptoImpl::HmacHandle::update(jsg::Lock& js, jsg::JsBufferSource data) {
  ctx.update(nonNullBytes(data.asArrayPtr()));
  return 1;  // This just always returns 1 no matter what.
}

jsg::JsUint8Array CryptoImpl::HmacHandle::digest(jsg::Lock& js) {
  return ctx.digest(js);
}

jsg::JsUint8Array CryptoImpl::HmacHandle::oneshot(jsg::Lock& js,
    kj::String algorithm,
    CryptoImpl::HmacHandle::KeyParam key,
    jsg::JsBufferSource data) {
  KJ_SWITCH_ONEOF(key) {
    KJ_CASE_ONEOF(key_data, jsg::JsBufferSource) {
      HmacContext ctx(js, algorithm, nonNullBytes(key_data.asArrayPtr()));
      ctx.update(nonNullBytes(data.asArrayPtr()));
      return ctx.digest(js);
    }
    KJ_CASE_ONEOF(key, jsg::Ref<CryptoKey>) {
      HmacContext ctx(js, algorithm, key->impl.get());
      ctx.update(nonNullBytes(data.asArrayPtr()));
      return ctx.digest(js);
    }
  }
  KJ_UNREACHABLE;
}

void CryptoImpl::HmacHandle::visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
  tracker.trackFieldWithSize("digest", ctx.size());
}
#pragma endregion  // Hmac

// ======================================================================================
#pragma region Hash
jsg::Ref<CryptoImpl::HashHandle> CryptoImpl::HashHandle::constructor(
    jsg::Lock& js, kj::String algorithm, kj::Maybe<uint32_t> xofLen) {
  return js.alloc<HashHandle>(HashContext(algorithm, xofLen));
}

int CryptoImpl::HashHandle::update(jsg::Lock& js, jsg::JsBufferSource data) {
  ctx.update(nonNullBytes(data.asArrayPtr()));
  return 1;
}

jsg::JsUint8Array CryptoImpl::HashHandle::digest(jsg::Lock& js) {
  return ctx.digest(js);
}

jsg::Ref<CryptoImpl::HashHandle> CryptoImpl::HashHandle::copy(
    jsg::Lock& js, kj::Maybe<uint32_t> xofLen) {
  return js.alloc<HashHandle>(ctx.clone(js, kj::mv(xofLen)));
}

void CryptoImpl::HashHandle::visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
  tracker.trackFieldWithSize("digest", ctx.size());
}

jsg::JsUint8Array CryptoImpl::HashHandle::oneshot(
    jsg::Lock& js, kj::String algorithm, jsg::JsBufferSource data, kj::Maybe<uint32_t> xofLen) {
  HashContext ctx(algorithm, xofLen);
  ctx.update(nonNullBytes(data.asArrayPtr()));
  return ctx.digest(js);
}
#pragma endregion Hash

// ======================================================================================
#pragma region DiffieHellman

jsg::Ref<CryptoImpl::DiffieHellmanHandle> CryptoImpl::DiffieHellmanGroupHandle(
    jsg::Lock& js, kj::String name) {
  return js.alloc<DiffieHellmanHandle>(DiffieHellman(name));
}

jsg::Ref<CryptoImpl::DiffieHellmanHandle> CryptoImpl::DiffieHellmanHandle::constructor(
    jsg::Lock& js,
    kj::OneOf<jsg::JsBufferSource, int> sizeOrKey,
    kj::OneOf<jsg::JsBufferSource, int> generator) {
  auto sizeOrKeyParam = [&]() -> kj::OneOf<kj::ArrayPtr<kj::byte>, int> {
    KJ_SWITCH_ONEOF(sizeOrKey) {
      KJ_CASE_ONEOF(size, int) {
        return size;
      }
      KJ_CASE_ONEOF(key, jsg::JsBufferSource) {
        return nonNullBytes(key.asArrayPtr());
      }
    }
    KJ_UNREACHABLE;
  }();
  auto generatorParam = [&]() -> kj::OneOf<kj::ArrayPtr<kj::byte>, int> {
    KJ_SWITCH_ONEOF(generator) {
      KJ_CASE_ONEOF(gen, int) {
        return gen;
      }
      KJ_CASE_ONEOF(gen, jsg::JsBufferSource) {
        return nonNullBytes(gen.asArrayPtr());
      }
    }
    KJ_UNREACHABLE;
  }();
  return js.alloc<DiffieHellmanHandle>(DiffieHellman(sizeOrKeyParam, generatorParam));
}

CryptoImpl::DiffieHellmanHandle::DiffieHellmanHandle(DiffieHellman dh): dh(kj::mv(dh)) {}

void CryptoImpl::DiffieHellmanHandle::setPrivateKey(jsg::Lock& js, jsg::JsBufferSource key) {
  dh.setPrivateKey(nonNullBytes(key.asArrayPtr()));
}

void CryptoImpl::DiffieHellmanHandle::setPublicKey(jsg::Lock& js, jsg::JsBufferSource key) {
  dh.setPublicKey(nonNullBytes(key.asArrayPtr()));
}

jsg::JsUint8Array CryptoImpl::DiffieHellmanHandle::getPublicKey(jsg::Lock& js) {
  return dh.getPublicKey(js);
}

jsg::JsUint8Array CryptoImpl::DiffieHellmanHandle::getPrivateKey(jsg::Lock& js) {
  return dh.getPrivateKey(js);
}

jsg::JsUint8Array CryptoImpl::DiffieHellmanHandle::getGenerator(jsg::Lock& js) {
  return dh.getGenerator(js);
}

jsg::JsUint8Array CryptoImpl::DiffieHellmanHandle::getPrime(jsg::Lock& js) {
  return dh.getPrime(js);
}

jsg::JsUint8Array CryptoImpl::DiffieHellmanHandle::computeSecret(
    jsg::Lock& js, jsg::JsBufferSource key) {
  return dh.computeSecret(js, nonNullBytes(key.asArrayPtr()));
}

jsg::JsUint8Array CryptoImpl::DiffieHellmanHandle::generateKeys(jsg::Lock& js) {
  return dh.generateKeys(js);
}

int CryptoImpl::DiffieHellmanHandle::getVerifyError() {
  KJ_IF_SOME(codes, verifyError) {
    return codes;
  }
  // The prime and generator never change after construction, and DH_check() reads nothing else.
  int codes = JSG_REQUIRE_NONNULL(dh.check(), Error, "DiffieHellman check failed");
  verifyError = codes;
  return codes;
}
#pragma endregion  // DiffieHellman

// ======================================================================================
#pragma region SignVerify

namespace {
jsg::JsUint8Array signFinal(jsg::Lock& js,
    ncrypto::EVPMDCtxPointer&& mdctx,
    const ncrypto::EVPKeyPointer& pkey,
    int padding,
    jsg::Optional<int> pss_salt_len) {

  // The version of BoringSSL we use does not support DSA keys with EVP
  // When signing/verification. This may change in the future.
  JSG_REQUIRE(pkey.id() != EVP_PKEY_DSA, Error, "Signing with DSA keys is not currently supported");

  auto data = mdctx.digestFinal(mdctx.getExpectedSize());
  JSG_REQUIRE(data, Error, "Failed to generate digest");

  auto sig = jsg::JsUint8Array::create(js, pkey.size());
  ncrypto::Buffer<kj::byte> sig_buf{
    .data = sig.asArrayPtr().begin(),
    .len = sig.size(),
  };

  ncrypto::EVPKeyCtxPointer pkctx = pkey.newCtx();
  JSG_REQUIRE(pkctx.initForSign(), Error, "Failed to initialize signing context");

  if (pkey.isRsaVariant()) {
    std::optional<int> maybeSaltLen = std::nullopt;
    KJ_IF_SOME(len, pss_salt_len) {
      maybeSaltLen = len;
    }
    JSG_REQUIRE(ncrypto::EVPKeyCtxPointer::setRsaPadding(pkctx.get(), padding, maybeSaltLen), Error,
        "Failed to set RSA parameters for signature");
  }

  JSG_REQUIRE(pkctx.setSignatureMd(mdctx), Error, "Failed to set signature digest");
  JSG_REQUIRE(pkctx.signInto(data, &sig_buf), Error, "Failed to generate signature");

  if (sig_buf.len < sig.size()) {
    return sig.slice(js, sig_buf.len);
  }

  return sig;
}

bool verifyFinal(jsg::Lock& js,
    ncrypto::EVPMDCtxPointer&& mdctx,
    const ncrypto::EVPKeyPointer& pkey,
    jsg::JsBufferSource& signature,
    int padding,
    jsg::Optional<int> pss_salt_len) {

  // The version of BoringSSL we use does not support DSA keys with EVP
  // When signing/verification. This may change in the future.
  JSG_REQUIRE(
      pkey.id() != EVP_PKEY_DSA, Error, "Verifying with DSA keys is not currently supported");

  auto data = mdctx.digestFinal(mdctx.getExpectedSize());
  JSG_REQUIRE(data, Error, "Failed to finalize signature verification");

  ncrypto::EVPKeyCtxPointer pkctx = pkey.newCtx();
  JSG_REQUIRE(pkctx, Error, "Failed to initialize key for verification");

  const int init_ret = pkctx.initForVerify();
  JSG_REQUIRE(init_ret != -2, Error, "Failed to initialize key for verification");

  if (pkey.isRsaVariant()) {
    std::optional<int> maybeSaltLen = std::nullopt;
    KJ_IF_SOME(len, pss_salt_len) {
      maybeSaltLen = len;
    }
    JSG_REQUIRE(ncrypto::EVPKeyCtxPointer::setRsaPadding(pkctx.get(), padding, maybeSaltLen), Error,
        "Failed to set RSA parameters for signature");
  }

  JSG_REQUIRE(pkctx.setSignatureMd(mdctx), Error,
      "Failed to set digest context for signature verification");

  ncrypto::Buffer<const kj::byte> sig{
    .data = signature.asArrayPtr().begin(),
    .len = signature.size(),
  };

  return pkctx.verify(sig, data);
}

jsg::JsUint8Array convertSignatureToP1363(
    jsg::Lock& js, const ncrypto::EVPKeyPointer& pkey, jsg::JsUint8Array&& signature) {
  auto maybeRs = pkey.getBytesOfRS();
  if (!maybeRs.has_value()) return kj::mv(signature);
  unsigned int n = maybeRs.value();

  auto ret = jsg::JsUint8Array::create(js, 2 * n);

  ncrypto::Buffer<const unsigned char> sig_buffer{
    .data = signature.asArrayPtr().begin(),
    .len = signature.size(),
  };

  if (!ncrypto::extractP1363(sig_buffer, ret.asArrayPtr().begin(), n)) {
    return kj::mv(signature);
  }

  return ret;
}

jsg::JsUint8Array convertSignatureToDER(
    jsg::Lock& js, const ncrypto::EVPKeyPointer& pkey, jsg::JsUint8Array&& signature) {
  auto maybeRs = pkey.getBytesOfRS();
  if (!maybeRs.has_value()) return kj::mv(signature);
  unsigned int n = maybeRs.value();

  if (signature.size() != 2 * n) {
    return jsg::JsUint8Array::create(js, 0);
  }

  const kj::byte* sig_data = signature.asArrayPtr().begin();

  auto asn1_sig = ncrypto::ECDSASigPointer::New();
  JSG_REQUIRE(asn1_sig, Error, "Internal error generating signature");
  ncrypto::BignumPointer r(sig_data, n);
  JSG_REQUIRE(r, Error, "Internal error generating signature");
  ncrypto::BignumPointer s(sig_data + n, n);
  JSG_REQUIRE(s, Error, "Internal error generating signature");
  JSG_REQUIRE(asn1_sig.setParams(kj::mv(r), kj::mv(s)), Error,
      "Internal error setting signature parameters");

  auto buf = asn1_sig.encode();
  if (buf.len <= 0) [[unlikely]] {
    return jsg::JsUint8Array::create(js, 0);
  }

  return jsg::JsUint8Array::create(js, kj::ArrayPtr<kj::byte>(buf.data, buf.len));
}

const EVP_MD* maybeGetDigest(jsg::Optional<kj::String>& maybeAlgorithm) {
  KJ_IF_SOME(alg, maybeAlgorithm) {
    auto md = ncrypto::getDigestByName(alg.cStr());
    JSG_REQUIRE(md != nullptr, Error, kj::str("Unknown digest: ", alg));
    return md;
  }
  return nullptr;
}
}  // namespace

CryptoImpl::SignHandle::SignHandle(ncrypto::EVPMDCtxPointer ctx)
    : ctx(ncrypto::EVPMDCtxPointer(ctx.release())) {}

jsg::Ref<CryptoImpl::SignHandle> CryptoImpl::SignHandle::constructor(
    jsg::Lock& js, kj::String algorithm) {
  ncrypto::ClearErrorOnReturn clear_error_on_return;
  auto md = ncrypto::getDigestByName(algorithm.cStr());
  JSG_REQUIRE(md != nullptr, Error, kj::str("Unknown digest: ", algorithm));

  auto mdctx = ncrypto::EVPMDCtxPointer::New();
  JSG_REQUIRE(mdctx, Error, "Failed to create signing context");
  JSG_REQUIRE(mdctx.digestInit(md), Error, "Failed to initialize signing context");
  return js.alloc<SignHandle>(kj::mv(mdctx));
}

void CryptoImpl::SignHandle::update(jsg::Lock& js, jsg::JsBufferSource data) {
  ncrypto::ClearErrorOnReturn clear_error_on_return;
  JSG_REQUIRE(ctx, Error, "Signing context has already been finalized");
  auto ptr = data.asArrayPtr();
  ncrypto::Buffer<const void> buf{
    .data = ptr.begin(),
    .len = ptr.size(),
  };
  JSG_REQUIRE(ctx.digestUpdate(buf), Error, "Failed to update signing context");
}

jsg::JsUint8Array CryptoImpl::SignHandle::sign(jsg::Lock& js,
    jsg::Ref<CryptoKey> key,
    jsg::Optional<int> rsaPadding,
    jsg::Optional<int> pssSaltLength,
    jsg::Optional<int> dsaSigEnc) {
  ncrypto::ClearErrorOnReturn clear_error_on_return;
  JSG_REQUIRE(ctx, Error, "Signing context has already been finalized");

  auto pkey = JSG_REQUIRE_NONNULL(tryGetKey(key), Error, "Invalid key for sign operation");
  JSG_REQUIRE(pkey.validateDsaParameters(), Error, "Invalid DSA parameters");

  // There's a bug in ncrypto that doesn't clear the EVPMDCtxPointer when
  // moved with kj::mv so instead we release and wrap again.
  auto sig = signFinal(js, ncrypto::EVPMDCtxPointer(ctx.release()), pkey,
      rsaPadding.orDefault(pkey.getDefaultSignPadding()), pssSaltLength);

  KJ_IF_SOME(enc, dsaSigEnc) {
    static constexpr unsigned kP1363 = 1;
    JSG_REQUIRE(enc <= kP1363 && enc >= 0, Error, "Invalid DSA signature encoding");
    if (enc == kP1363) {
      sig = convertSignatureToP1363(js, pkey, kj::mv(sig));
    }
  }

  return sig;
}

CryptoImpl::VerifyHandle::VerifyHandle(ncrypto::EVPMDCtxPointer ctx)
    : ctx(ncrypto::EVPMDCtxPointer(ctx.release())) {}

jsg::Ref<CryptoImpl::VerifyHandle> CryptoImpl::VerifyHandle::constructor(
    jsg::Lock& js, kj::String algorithm) {
  ncrypto::ClearErrorOnReturn clear_error_on_return;
  auto md = ncrypto::getDigestByName(algorithm.cStr());
  JSG_REQUIRE(md != nullptr, Error, kj::str("Unknown digest: ", algorithm));

  auto mdctx = ncrypto::EVPMDCtxPointer::New();
  JSG_REQUIRE(mdctx, Error, "Failed to create verification context");
  JSG_REQUIRE(mdctx.digestInit(md), Error, "Failed to initialize verification context");

  return js.alloc<VerifyHandle>(kj::mv(mdctx));
}

void CryptoImpl::VerifyHandle::update(jsg::Lock& js, jsg::JsBufferSource data) {
  ncrypto::ClearErrorOnReturn clear_error_on_return;
  JSG_REQUIRE(ctx, Error, "Verification context has already been finalized");
  auto ptr = data.asArrayPtr();
  ncrypto::Buffer<const void> buf{
    .data = ptr.begin(),
    .len = ptr.size(),
  };
  JSG_REQUIRE(ctx.digestUpdate(buf), Error, "Failed to update verification context");
}

bool CryptoImpl::VerifyHandle::verify(jsg::Lock& js,
    jsg::Ref<CryptoKey> key,
    jsg::JsBufferSource signature,
    jsg::Optional<int> rsaPadding,
    jsg::Optional<int> maybeSaltLen,
    jsg::Optional<int> dsaSigEnc) {
  ncrypto::ClearErrorOnReturn clear_error_on_return;

  JSG_REQUIRE(ctx, Error, "Verification context has already been finalized");

  auto pkey = JSG_REQUIRE_NONNULL(tryGetKey(key), Error, "Invalid key for verify operation");

  JSG_REQUIRE(!pkey.isOneShotVariant(), Error, "Unsupported operation for this key");

  auto sigCopy = jsg::JsUint8Array::create(js, signature.asArrayPtr());

  KJ_IF_SOME(enc, dsaSigEnc) {
    static constexpr unsigned kP1363 = 1;
    JSG_REQUIRE(enc <= kP1363 && enc >= 0, Error, "Invalid DSA signature encoding");
    if (enc == kP1363) {
      sigCopy = convertSignatureToDER(js, pkey, kj::mv(sigCopy));
    }
  }

  auto sigSource = jsg::JsBufferSource(sigCopy);

  return verifyFinal(js, ncrypto::EVPMDCtxPointer(ctx.release()), pkey, sigSource,
      rsaPadding.orDefault(pkey.getDefaultSignPadding()), maybeSaltLen);
}

jsg::JsUint8Array CryptoImpl::signOneShot(jsg::Lock& js,
    jsg::Ref<CryptoKey> key,
    jsg::Optional<kj::String> algorithm,
    jsg::JsBufferSource data,
    jsg::Optional<int> rsaPadding,
    jsg::Optional<int> pssSaltLength,
    jsg::Optional<int> dsaSigEnc) {
  ncrypto::ClearErrorOnReturn clear_error_on_return;

  auto mdctx = ncrypto::EVPMDCtxPointer::New();
  JSG_REQUIRE(mdctx, Error, "Failed to create signing context");

  auto pkey = JSG_REQUIRE_NONNULL(tryGetKey(key), Error, "Invalid key for sign operation");

  // The version of BoringSSL we use does not support DSA keys with EVP
  // When signing/verification. This may change in the future.
  JSG_REQUIRE(pkey.id() != EVP_PKEY_DSA, Error, "Signing with DSA keys is not currently supported");
  // TODO(later): When DSA keys are supported, uncomment to validate DSA params.
  // JSG_REQUIRE(pkey.validateDsaParameters(), Error, "Invalid DSA parameters");

  auto md = maybeGetDigest(algorithm);

  auto pkctx = mdctx.signInit(pkey, md);
  JSG_REQUIRE(pkctx.has_value(), Error, "Failed to initialize signing context");

  if (pkey.isRsaVariant()) {
    int padding = rsaPadding.orDefault(pkey.getDefaultSignPadding());
    std::optional<int> maybeSaltLen = std::nullopt;
    KJ_IF_SOME(len, pssSaltLength) {
      maybeSaltLen = len;
    }
    JSG_REQUIRE(ncrypto::EVPKeyCtxPointer::setRsaPadding(*pkctx, padding, maybeSaltLen), Error,
        "Failed to set RSA parameters for signature");
  }

  ncrypto::Buffer<const kj::byte> buf{
    .data = data.asArrayPtr().begin(),
    .len = data.size(),
  };

  // For one-shot-only key types (e.g. Ed25519, Ed448), we must use
  // EVP_DigestSign via signOneShot(). For other key types (e.g. ECDSA),
  // we use sign() which calls EVP_DigestSignUpdate + EVP_DigestSignFinal
  // and correctly resizes the output buffer to the actual signature length.
  // This matters for ECDSA where DER-encoded signatures can be shorter
  // than the maximum estimated size.
  ncrypto::DataPointer sig = pkey.isOneShotVariant() ? mdctx.signOneShot(buf) : mdctx.sign(buf);
  JSG_REQUIRE(sig, Error, "Failed to generate signature");
  auto sigBuf =
      jsg::JsUint8Array::create(js, kj::ArrayPtr<const kj::byte>(sig.get<kj::byte>(), sig.size()));

  KJ_IF_SOME(enc, dsaSigEnc) {
    static constexpr unsigned kP1363 = 1;
    JSG_REQUIRE(enc <= kP1363 && enc >= 0, Error, "Invalid DSA signature encoding");
    if (enc == kP1363) {
      sigBuf = convertSignatureToP1363(js, pkey, kj::mv(sigBuf));
    }
  }

  return sigBuf;
}

bool CryptoImpl::verifyOneShot(jsg::Lock& js,
    jsg::Ref<CryptoKey> key,
    jsg::Optional<kj::String> algorithm,
    jsg::JsBufferSource data,
    jsg::JsBufferSource signature,
    jsg::Optional<int> rsaPadding,
    jsg::Optional<int> pssSaltLength,
    jsg::Optional<int> dsaSigEnc) {
  ncrypto::ClearErrorOnReturn clear_error_on_return;

  auto mdctx = ncrypto::EVPMDCtxPointer::New();
  JSG_REQUIRE(mdctx, Error, "Failed to create verification context");

  auto pkey = JSG_REQUIRE_NONNULL(tryGetKey(key), Error, "Invalid key for verification operation");

  // The version of BoringSSL we use does not support DSA keys with EVP
  // When signing/verification. This may change in the future.
  JSG_REQUIRE(
      pkey.id() != EVP_PKEY_DSA, Error, "Verifying with DSA keys is not currently supported");
  // TODO(later): When DSA keys are supported, uncomment to validate DSA params.
  // JSG_REQUIRE(pkey.validateDsaParameters(), Error, "Invalid DSA parameters");

  auto md = maybeGetDigest(algorithm);

  auto pkctx = mdctx.verifyInit(pkey, md);
  JSG_REQUIRE(pkctx.has_value(), Error, "Failed to initialize verification context");

  if (pkey.isRsaVariant()) {
    int padding = rsaPadding.orDefault(pkey.getDefaultSignPadding());
    std::optional<int> maybeSaltLen = std::nullopt;
    KJ_IF_SOME(len, pssSaltLength) {
      maybeSaltLen = len;
    }
    JSG_REQUIRE(ncrypto::EVPKeyCtxPointer::setRsaPadding(*pkctx, padding, maybeSaltLen), Error,
        "Failed to set RSA parameters for signature");
  }

  auto sigCopy = jsg::JsUint8Array::create(js, signature.asArrayPtr());

  KJ_IF_SOME(enc, dsaSigEnc) {
    static constexpr unsigned kP1363 = 1;
    JSG_REQUIRE(enc <= kP1363 && enc >= 0, Error, "Invalid DSA signature encoding");
    if (enc == kP1363) {
      sigCopy = convertSignatureToDER(js, pkey, kj::mv(sigCopy));
    }
  }

  ncrypto::Buffer<const kj::byte> buf{
    .data = data.asArrayPtr().begin(),
    .len = data.size(),
  };

  ncrypto::Buffer<const kj::byte> sig{
    .data = sigCopy.asArrayPtr().begin(),
    .len = sigCopy.size(),
  };

  return mdctx.verify(buf, sig);
}

#pragma endregion  // SignVerify

// ======================================================================================
#pragma region Cipher/Decipher

namespace {
constexpr unsigned kNoAuthTagLength = static_cast<unsigned>(-1);

CryptoImpl::CipherHandle::AuthenticatedInfo initAuthenticated(ncrypto::CipherCtxPointer& ctx,
    bool encrypt,
    kj::StringPtr cipher_type,
    int iv_len,
    unsigned int auth_tag_len) {
  ncrypto::MarkPopErrorOnReturn mark_pop_error_on_return;

  JSG_REQUIRE(ctx.setIvLength(iv_len), Error, "Invalid initialization vector");

  CryptoImpl::CipherHandle::AuthenticatedInfo info;
  info.auth_tag_len = auth_tag_len;

  const int mode = ctx.getMode();
  if (mode == EVP_CIPH_GCM_MODE) {
    if (info.auth_tag_len != kNoAuthTagLength) {
      JSG_REQUIRE(ncrypto::Cipher::IsValidGCMTagLength(auth_tag_len), Error,
          "Invalid authentication tag length");
    }
  } else {
    if (auth_tag_len == kNoAuthTagLength) {
      // We treat ChaCha20-Poly1305 specially. Like GCM, the authentication tag
      // length defaults to 16 bytes when encrypting. Unlike GCM, the
      // authentication tag length also defaults to 16 bytes when decrypting,
      // whereas GCM would accept any valid authentication tag length.
      if (ctx.getNid() == NID_chacha20_poly1305) {
        info.auth_tag_len = 16;
      } else {
        JSG_FAIL_REQUIRE(
            Error, kj::str("The auth tag length is required for cipher ", cipher_type));
      }
    }

    if (mode == EVP_CIPH_CCM_MODE && !encrypt && FIPS_mode()) {
      JSG_FAIL_REQUIRE(Error, "CCM encryption not supported in FIPS mode");
    }

    JSG_REQUIRE(
        ctx.setAeadTagLength(info.auth_tag_len), Error, "Invalid authentication tag length");

    if (mode == EVP_CIPH_CCM_MODE) {
      // See https://nvlpubs.nist.gov/nistpubs/Legacy/SP/nistspecialpublication800-38c.pdf
      // A.1 Length Requirements

      JSG_REQUIRE(iv_len >= 7 && iv_len <= 13, Error, "Invalid authentication tag length");
      if (iv_len == 12) info.max_message_size = 16777215;
      if (iv_len == 13) info.max_message_size = 65535;
    }
  }

  return info;
}

bool isAuthenticatedMode(const ncrypto::CipherCtxPointer& ctx) {
  return ncrypto::Cipher::FromCtx(ctx).isSupportedAuthenticatedMode();
}

bool passAuthTagToOpenSSL(ncrypto::CipherCtxPointer& ctx, kj::ArrayPtr<const kj::byte> authTag) {
  ncrypto::Buffer<const char> buffer{
    .data = reinterpret_cast<const char*>(authTag.begin()),
    .len = authTag.size(),
  };
  return ctx.setAeadTag(buffer);
}
}  // namespace

CryptoImpl::CipherHandle::CipherHandle(CipherMode mode,
    ncrypto::CipherCtxPointer ctx,
    jsg::Ref<CryptoKey> key,
    kj::Array<kj::byte> iv,
    kj::Maybe<AuthenticatedInfo> maybeAuthInfo)
    : mode(mode),
      ctx(kj::mv(ctx)),
      key(kj::mv(key)),
      iv(kj::mv(iv)),
      maybeAuthInfo(kj::mv(maybeAuthInfo)) {}

jsg::Ref<CryptoImpl::CipherHandle> CryptoImpl::CipherHandle::construct(jsg::Lock& js,
    CipherMode mode,
    kj::StringPtr algorithm,
    ncrypto::Cipher cipher,
    jsg::Ref<CryptoKey> key,
    jsg::JsBufferSource iv,
    jsg::Optional<uint32_t> maybeAuthTagLength) {
  ncrypto::ClearErrorOnReturn clearErrorOnReturn;

  JSG_REQUIRE(key->getType() == "secret"_kj, TypeError, "Invalid key type for cipher");

  auto keyData =
      JSG_REQUIRE_NONNULL(tryGetSecretKeyData(key), Error, "Failed to get raw secret key data");

  int expectedIvLength = cipher.getIvLength();

  if ((expectedIvLength && !iv.size()) ||
      (!cipher.isSupportedAuthenticatedMode() && iv.size() &&
          static_cast<int>(iv.size()) != expectedIvLength)) {
    JSG_FAIL_REQUIRE(Error, "Invalid initialization vector");
  }

  if (cipher.getNid() == NID_chacha20_poly1305) {
    JSG_REQUIRE(iv.size(), Error, "ChaCha20-Poly1305 requires an initialization vector");
    JSG_REQUIRE(iv.size() <= 12, Error, "Invalid initialization vector");
  }

  auto ctx = ncrypto::CipherCtxPointer::New();
  JSG_REQUIRE(ctx, Error, "Failed to create cipher/decipher context");

  if (cipher.getMode() == EVP_CIPH_WRAP_MODE) {
    ctx.setAllowWrap();
  }

  bool encrypt = mode == CipherMode::CIPHER;

  JSG_REQUIRE(ctx.init(cipher, encrypt), Error, "Failed to initialize cipher/decipher context");

  kj::Maybe<CryptoImpl::CipherHandle::AuthenticatedInfo> maybeAuthInfo = kj::none;
  if (cipher.isSupportedAuthenticatedMode()) {
    maybeAuthInfo = initAuthenticated(
        ctx, encrypt, algorithm, iv.size(), maybeAuthTagLength.orDefault(kNoAuthTagLength));
  }

  JSG_REQUIRE(ctx.setKeyLength(keyData.size()), Error, "Invalid key length");

  JSG_REQUIRE(ctx.init(ncrypto::Cipher(), encrypt, keyData.begin(), iv.asArrayPtr().begin()), Error,
      "Failed to initialize cipher/cipher context");

  // Copy the IV into C++-owned memory so that later modifications to the JS buffer
  // cannot affect the cipher. This matches Node.js, which copies the IV into OpenSSL
  // at init time.
  return js.alloc<CipherHandle>(mode, kj::mv(ctx), kj::mv(key), iv.copy(), kj::mv(maybeAuthInfo));
}

jsg::JsUint8Array CryptoImpl::CipherHandle::update(jsg::Lock& js, jsg::JsBufferSource data) {

  JSG_REQUIRE(ctx, Error, "Cipher/decipher context has already been finalized");
  JSG_REQUIRE(data.size() <= INT_MAX, Error, "Data too large");

  ncrypto::ClearErrorOnReturn clearErrorOnReturn;

  const int ctxMode = ctx.getMode();

  if (ctxMode == EVP_CIPH_CCM_MODE) {
    auto max = KJ_ASSERT_NONNULL(maybeAuthInfo).max_message_size;
    JSG_REQUIRE(data.size() <= max, Error, "Invalid message length");
  }

  // CCM needs the auth tag before any data; other authenticated modes only need it before final().
  if (mode == CipherMode::DECIPHER && !authTagPassed && isAuthenticatedMode(ctx)) {
    KJ_IF_SOME(tag, maybeAuthTag) {
      authTagPassed = true;
      JSG_REQUIRE(passAuthTagToOpenSSL(ctx, tag.asPtr()), Error, "Failed to set auth tag");
    } else {
      JSG_REQUIRE(ctxMode != EVP_CIPH_CCM_MODE, Error, "No auth tag provided");
    }
  }

  const int block_size = ctx.getBlockSize();
  KJ_ASSERT(block_size > 0);
  JSG_REQUIRE(data.size() + block_size <= INT_MAX, Error, "Data too large");
  int buf_len = data.size() + block_size;

  ncrypto::Buffer<const unsigned char> buffer = {
    .data = data.asArrayPtr().begin(),
    .len = data.size(),
  };
  if (mode == CipherMode::CIPHER && ctxMode == EVP_CIPH_WRAP_MODE &&
      !ctx.update(buffer, nullptr, &buf_len)) {
    JSG_FAIL_REQUIRE(Error, "Failed to process data");
  }

  auto buf = jsg::JsUint8Array::create(js, buf_len);
  buffer.data = data.asArrayPtr().begin();
  buffer.len = data.size();
  bool r = ctx.update(buffer, buf.asArrayPtr().begin(), &buf_len);

  if (buf_len != buf.size()) {
    JSG_REQUIRE(buf_len < buf.size(), Error, "Invalid buffer length");
    auto newBuf = jsg::JsUint8Array::create(js, buf_len);
    if (buf_len > 0) {
      newBuf.asArrayPtr().copyFrom(buf.asArrayPtr().first(buf_len));
    }
    buf = kj::mv(newBuf);
  }

  // When in CCM mode, EVP_CipherUpdate will fail if the authentication tag is
  // invalid. In that case, remember the error and throw in final().
  if (!r && mode == CipherMode::DECIPHER && ctxMode == EVP_CIPH_CCM_MODE) {
    pendingAuthFailed = true;
  }

  return buf;
}

jsg::JsUint8Array CryptoImpl::CipherHandle::final(jsg::Lock& js) {
  JSG_REQUIRE(ctx, Error, "Cipher/decipher context has already been finalized");

  ncrypto::ClearErrorOnReturn clearErrorOnReturn;

  int ctxMode = ctx.getMode();

  auto buf = jsg::JsUint8Array::create(js, ctx.getBlockSize());

  if (mode == CipherMode::DECIPHER && isAuthenticatedMode(ctx) && !authTagPassed) {
    authTagPassed = true;
    auto& tagRef = JSG_REQUIRE_NONNULL(maybeAuthTag, Error, "No auth tag provided");
    JSG_REQUIRE(passAuthTagToOpenSSL(ctx, tagRef.asPtr()), Error, "Failed to set auth tag");
  }

  if (ctx.getNid() == NID_chacha20_poly1305 && mode == CipherMode::DECIPHER) {
    JSG_REQUIRE(authTagPassed, Error, "An auth tag is required");
  }

  // In CCM mode, final() only checks whether authentication failed in update().
  // EVP_CipherFinal_ex must not be called and will fail.
  bool ok;
  if (mode == CipherMode::DECIPHER && ctxMode == EVP_CIPH_CCM_MODE) {
    ok = !pendingAuthFailed;
    buf = jsg::JsUint8Array::create(js, 0);
  } else {
    int out_len = buf.size();
    ok = ctx.update({}, buf.asArrayPtr().begin(), &out_len, true);

    if (out_len != buf.size()) {
      JSG_REQUIRE(out_len < buf.size(), Error, "Invalid buffer length");
      auto newBuf = jsg::JsUint8Array::create(js, out_len);
      if (out_len > 0) {
        newBuf.asArrayPtr().copyFrom(buf.asArrayPtr().first(out_len));
      }
      buf = kj::mv(newBuf);
    }

    if (ok && mode == CipherMode::CIPHER && isAuthenticatedMode(ctx)) {
      auto& info = JSG_REQUIRE_NONNULL(maybeAuthInfo, Error, "Missing required auth info");
      // In GCM mode, the authentication tag length can be specified in advance,
      // but defaults to 16 bytes when encrypting. In CCM and OCB mode, it must
      // always be given by the user.
      if (info.auth_tag_len == kNoAuthTagLength) {
        info.auth_tag_len = 16;
      }
      auto tag = kj::heapArray<kj::byte>(info.auth_tag_len);
      ok = ctx.getAeadTag(info.auth_tag_len, tag.begin());
      maybeAuthTag = kj::mv(tag);
    }
  }

  JSG_REQUIRE(ok, Error, "Authentication failed");

  ctx.reset();
  return buf;
}

void CryptoImpl::CipherHandle::setAAD(
    jsg::Lock& js, jsg::JsBufferSource aad, jsg::Optional<uint32_t> maybePlaintextLength) {

  JSG_REQUIRE(ctx, Error, "Cipher/decipher context has already been finalized");
  JSG_REQUIRE(isAuthenticatedMode(ctx), Error, "Cipher does not support authenticated mode");

  ncrypto::ClearErrorOnReturn clearErrorOnReturn;

  int outlen;
  const int ctxMode = ctx.getMode();

  // When in CCM mode, we need to set the authentication tag and the plaintext
  // length in advance.
  if (ctxMode == EVP_CIPH_CCM_MODE) {
    auto plaintextLength = JSG_REQUIRE_NONNULL(
        maybePlaintextLength, Error, "options.plaintextLength is required for CCM mode with AAD");

    auto& info = JSG_REQUIRE_NONNULL(maybeAuthInfo, Error, "Required auth info is not available");

    JSG_REQUIRE(plaintextLength <= info.max_message_size, Error, "Data too large");

    if (mode == CipherMode::DECIPHER && isAuthenticatedMode(ctx) && !authTagPassed) {
      authTagPassed = true;
      auto& tagRef = JSG_REQUIRE_NONNULL(maybeAuthTag, Error, "No auth tag provided");
      JSG_REQUIRE(passAuthTagToOpenSSL(ctx, tagRef.asPtr()), Error, "Failed to set auth tag");
    }

    ncrypto::Buffer<const unsigned char> buffer{
      .data = nullptr,
      .len = plaintextLength,
    };
    // Specify the plaintext length.
    JSG_REQUIRE(ctx.update(buffer, nullptr, &outlen), Error, "Failed to set plaintext length");
  }

  ncrypto::Buffer<const unsigned char> buffer{
    .data = aad.asArrayPtr().begin(),
    .len = aad.size(),
  };
  JSG_REQUIRE(ctx.update(buffer, nullptr, &outlen), Error, "Failed to set AAD");
}

void CryptoImpl::CipherHandle::setAutoPadding(jsg::Lock& js, bool autoPadding) {
  JSG_REQUIRE(ctx, Error, "Cipher/decipher context has already been finalized");
  ncrypto::ClearErrorOnReturn clearErrorOnReturn;
  JSG_REQUIRE(ctx.setPadding(autoPadding), Error, "Failed to set autopadding");
}

void CryptoImpl::CipherHandle::setAuthTag(jsg::Lock& js, jsg::JsBufferSource authTag) {
  ncrypto::ClearErrorOnReturn clearErrorOnReturn;
  JSG_REQUIRE(ctx, Error, "Cipher/decipher context has already been finalized");
  JSG_REQUIRE(isAuthenticatedMode(ctx), Error, "Cipher does not support authenticated mode");
  JSG_REQUIRE(
      mode == CipherMode::DECIPHER, Error, "Setting auth tag only support in decipher mode");
  JSG_REQUIRE(maybeAuthTag == kj::none, Error, "Auth tag is already set");
  JSG_REQUIRE(authTag.size() <= INT_MAX, Error, "Auth tag is too big");

  int ctxMode = ctx.getMode();
  bool is_valid = false;

  auto& info = JSG_REQUIRE_NONNULL(maybeAuthInfo, Error, "Required auth info is not available");

  if (ctxMode == EVP_CIPH_GCM_MODE) {
    // Restrict GCM tag lengths according to NIST 800-38d, page 9.
    is_valid = (info.auth_tag_len == kNoAuthTagLength || info.auth_tag_len == authTag.size()) &&
        ncrypto::Cipher::IsValidGCMTagLength(authTag.size());
  } else {
    is_valid = info.auth_tag_len == authTag.size();
  }

  JSG_REQUIRE(is_valid, Error, "Invalid authentication tag length");

  info.auth_tag_len = authTag.size();

  // Copy the auth tag so that later modifications to the JS buffer cannot affect the cipher.
  maybeAuthTag = kj::heapArray<kj::byte>(authTag.asArrayPtr());
}

jsg::JsUint8Array CryptoImpl::CipherHandle::getAuthTag(jsg::Lock& js) {
  JSG_REQUIRE(!ctx, Error, "Auth tag is only available once cipher context has been finalized");
  JSG_REQUIRE(mode == CipherMode::CIPHER, Error, "Getting the auth tag is only support for cipher");

  KJ_IF_SOME(ref, maybeAuthTag) {
    auto result = jsg::JsUint8Array::create(js, ref.asPtr());
    maybeAuthTag = kj::none;
    return result;
  }

  return jsg::JsUint8Array::create(js, 0);
}

namespace {
CryptoImpl::AeadHandle::AuthenticatedInfo initAuthenticated(ncrypto::Aead& aead,
    ncrypto::AeadCtxPointer& ctx,
    bool encrypt,
    kj::StringPtr cipher_type,
    int iv_len,
    unsigned int auth_tag_len) {
  ncrypto::MarkPopErrorOnReturn mark_pop_error_on_return;

  CryptoImpl::AeadHandle::AuthenticatedInfo info;
  info.auth_tag_len = auth_tag_len;

  const int mode = aead.getMode();
  if (mode == EVP_CIPH_GCM_MODE) {
    if (info.auth_tag_len != kNoAuthTagLength) {
      JSG_REQUIRE(ncrypto::Cipher::IsValidGCMTagLength(auth_tag_len), Error,
          "Invalid authentication tag length");
    }
  } else {
    if (auth_tag_len == kNoAuthTagLength) {
      // We treat ChaCha20-Poly1305 specially. Like GCM, the authentication tag
      // length defaults to 16 bytes when encrypting. Unlike GCM, the
      // authentication tag length also defaults to 16 bytes when decrypting,
      // whereas GCM would accept any valid authentication tag length.
      if (aead.getName() == "chacha20-poly1305"sv) {
        info.auth_tag_len = 16;
      } else {
        JSG_FAIL_REQUIRE(
            Error, kj::str("The auth tag length is required for cipher ", cipher_type));
      }
    }

    if (mode == EVP_CIPH_CCM_MODE && !encrypt && FIPS_mode()) {
      JSG_FAIL_REQUIRE(Error, "CCM encryption not supported in FIPS mode");
    }

    if (mode == EVP_CIPH_CCM_MODE) {
      // See https://nvlpubs.nist.gov/nistpubs/Legacy/SP/nistspecialpublication800-38c.pdf
      // A.1 Length Requirements
      JSG_REQUIRE(iv_len >= 7 && iv_len <= 13, Error, "Invalid authentication tag length");
      if (iv_len == 12) info.max_message_size = 16777215;
      if (iv_len == 13) info.max_message_size = 65535;
    }
  }

  return info;
}
}  // namespace

CryptoImpl::AeadHandle::AeadHandle(CipherMode mode,
    ncrypto::Aead aead,
    ncrypto::AeadCtxPointer ctx,
    jsg::Ref<CryptoKey> key,
    kj::Array<kj::byte> iv,
    kj::Maybe<AuthenticatedInfo> maybeAuthInfo)
    : mode(mode),
      aead(aead),
      ctx(kj::mv(ctx)),
      key(kj::mv(key)),
      iv(kj::mv(iv)),
      maybeAuthInfo(kj::mv(maybeAuthInfo)) {}

jsg::Ref<CryptoImpl::AeadHandle> CryptoImpl::AeadHandle::construct(jsg::Lock& js,
    CipherMode mode,
    kj::StringPtr algorithm,
    ncrypto::Aead aead,
    jsg::Ref<CryptoKey> key,
    jsg::JsBufferSource iv,
    jsg::Optional<uint32_t> maybeAuthTagLength) {
  ncrypto::ClearErrorOnReturn clearErrorOnReturn;

  JSG_REQUIRE(key->getType() == "secret"_kj, TypeError, "Invalid key type for cipher");

  auto keyData =
      JSG_REQUIRE_NONNULL(tryGetSecretKeyData(key), Error, "Failed to get raw secret key data");

  int expectedIvLength = aead.getNonceLength();
  JSG_REQUIRE(iv.size() == expectedIvLength, Error, "Invalid initialization vector");

  if (aead.getName() == "chacha20-poly1305"sv) {
    JSG_REQUIRE(iv.size(), Error, "ChaCha20-Poly1305 requires an initialization vector");
    JSG_REQUIRE(iv.size() <= 12, Error, "Invalid initialization vector");
  }

  bool encrypt = mode == CipherMode::CIPHER;

  // Note: kNoAuthTagLength is -1, and is used within the implementation of the node:crypto API,
  // while EVP_AEAD_DEFAULT_TAG_LENGTH is 0 and is used when communicating with BoringSSL

  auto ctx = ncrypto::AeadCtxPointer::New(aead, encrypt, keyData.begin(), keyData.size(),
      maybeAuthTagLength.orDefault(EVP_AEAD_DEFAULT_TAG_LENGTH));
  JSG_REQUIRE(ctx, Error, "Failed to initialize AEAD cipher/decipher context");

  kj::Maybe<CryptoImpl::AeadHandle::AuthenticatedInfo> maybeAuthInfo = kj::none;
  maybeAuthInfo = initAuthenticated(
      aead, ctx, encrypt, algorithm, iv.size(), maybeAuthTagLength.orDefault(kNoAuthTagLength));

  // Copy the IV into C++-owned memory so that later modifications to the JS buffer
  // cannot affect the cipher. The EVP_AEAD API requires the IV at encrypt/decrypt time
  // (not init time), so we store it. This matches Node.js behavior where the IV is
  // consumed at creation time.
  auto ivCopy = kj::heapArray<kj::byte>(iv.asArrayPtr());
  return js.alloc<AeadHandle>(
      mode, aead, kj::mv(ctx), kj::mv(key), kj::mv(ivCopy), kj::mv(maybeAuthInfo));
}

jsg::JsUint8Array CryptoImpl::AeadHandle::update(jsg::Lock& js, jsg::JsBufferSource data) {
  JSG_REQUIRE(!updated, Error, "update() can only be invoked once on an AEAD");
  JSG_REQUIRE(ctx, Error, "Cipher/decipher context has already been finalized");
  JSG_REQUIRE(data.size() <= INT_MAX, Error, "Data too large");

  ncrypto::ClearErrorOnReturn clearErrorOnReturn;

  const int aeadMode = aead.getMode();

  if (aeadMode == EVP_CIPH_CCM_MODE) {
    auto max = KJ_ASSERT_NONNULL(maybeAuthInfo).max_message_size;
    JSG_REQUIRE(data.size() <= max, Error, "Invalid message length");
  }

  const int block_size = aead.getBlockSize();
  KJ_ASSERT(block_size > 0);
  JSG_REQUIRE(data.size() + block_size <= INT_MAX, Error, "Data too large");

  ncrypto::Buffer<const unsigned char> buffer = {
    .data = data.asArrayPtr().begin(),
    .len = data.size(),
  };

  auto buf = jsg::JsUint8Array::create(js, data.size());

  ncrypto::Buffer<unsigned char> outBuf = {.data = buf.asArrayPtr().begin(), .len = data.size()};
  ncrypto::Buffer<const unsigned char> ivBuf = {.data = iv.begin(), .len = iv.size()};
  ncrypto::Buffer<const unsigned char> aadBuf;

  KJ_IF_SOME(aadRef, maybeAad) {
    aadBuf = {.data = aadRef.begin(), .len = aadRef.size()};
  }

  if (mode == CipherMode::CIPHER) {
    auto& info = JSG_REQUIRE_NONNULL(maybeAuthInfo, Error, "Missing required auth info");
    // In GCM mode, the authentication tag length can be specified in advance,
    // but defaults to 16 bytes when encrypting. In CCM and OCB mode, it must
    // always be given by the user.

    if (info.auth_tag_len == kNoAuthTagLength) {
      info.auth_tag_len = 16;
    }

    auto tag = kj::heapArray<kj::byte>(info.auth_tag_len);

    ncrypto::Buffer<unsigned char> tagBuf = {.data = tag.begin(), .len = info.auth_tag_len};

    OSSLCALL(ctx.encrypt(buffer, outBuf, tagBuf, ivBuf, aadBuf));
    maybeAuthTag = kj::mv(tag);
  } else {
    auto& tag = JSG_REQUIRE_NONNULL(maybeAuthTag, Error, "No auth tag provided");

    ncrypto::Buffer<const unsigned char> tagBuf = {.data = tag.begin(), .len = tag.size()};

    OSSLCALL(ctx.decrypt(buffer, outBuf, tagBuf, ivBuf, aadBuf));
  }

  // EVP_AEAD operations always return an output of the same size as the input
  KJ_REQUIRE(outBuf.len == buf.size(), "Invalid output length for AEAD operation");
  updated = true;
  return buf;
}

jsg::JsUint8Array CryptoImpl::AeadHandle::final(jsg::Lock& js) {
  // There is no finalization operation in the EVP_AEAD API.
  // Just return an empty value and clean up.
  JSG_REQUIRE(ctx, Error, "Cipher/decipher context has already been finalized");

  ncrypto::ClearErrorOnReturn clearErrorOnReturn;
  ctx.reset();
  return jsg::JsUint8Array::create(js, 0);
}

void CryptoImpl::AeadHandle::setAAD(
    jsg::Lock& js, jsg::JsBufferSource aad, jsg::Optional<uint32_t> maybePlaintextLength) {
  // In EVP_AEAD, the AAD is handled at the same time as the update.
  // Just save the value until update() is called.

  JSG_REQUIRE(ctx, Error, "Cipher/decipher context has already been finalized");

  ncrypto::ClearErrorOnReturn clearErrorOnReturn;

  const int aeadMode = aead.getMode();

  // When in CCM mode, we need to set the authentication tag and the plaintext
  // length in advance.
  if (aeadMode == EVP_CIPH_CCM_MODE) {
    auto plaintextLength = JSG_REQUIRE_NONNULL(
        maybePlaintextLength, Error, "options.plaintextLength is required for CCM mode with AAD");

    auto& info = JSG_REQUIRE_NONNULL(maybeAuthInfo, Error, "Required auth info is not available");

    JSG_REQUIRE(plaintextLength <= info.max_message_size, Error, "Data too large");

    if (mode == CipherMode::DECIPHER) {
      JSG_REQUIRE_NONNULL(maybeAuthTag, Error, "No auth tag provided");
    }
  }

  // Copy the AAD data so that later modifications to the JS buffer cannot affect the cipher.
  maybeAad = kj::heapArray<kj::byte>(aad.asArrayPtr());
}

void CryptoImpl::AeadHandle::setAutoPadding(jsg::Lock&, bool) {
  JSG_REQUIRE(ctx, Error, "Cipher/decipher context has already been finalized");
  JSG_FAIL_REQUIRE(Error, "Setting autopadding is not supported on AEADs");
}

void CryptoImpl::AeadHandle::setAuthTag(jsg::Lock& js, jsg::JsBufferSource authTag) {
  ncrypto::ClearErrorOnReturn clearErrorOnReturn;
  JSG_REQUIRE(ctx, Error, "Cipher/decipher context has already been finalized");
  JSG_REQUIRE(
      mode == CipherMode::DECIPHER, Error, "Setting auth tag only support in decipher mode");
  JSG_REQUIRE(maybeAuthTag == kj::none, Error, "Auth tag is already set");
  JSG_REQUIRE(authTag.size() <= INT_MAX, Error, "Auth tag is too big");

  int aeadMode = aead.getMode();
  bool is_valid = false;

  auto& info = JSG_REQUIRE_NONNULL(maybeAuthInfo, Error, "Required auth info is not available");

  if (aeadMode == EVP_CIPH_GCM_MODE) {
    // Restrict GCM tag lengths according to NIST 800-38d, page 9.
    is_valid = (info.auth_tag_len == kNoAuthTagLength || info.auth_tag_len == authTag.size()) &&
        ncrypto::Cipher::IsValidGCMTagLength(authTag.size());
  } else {
    is_valid = info.auth_tag_len == authTag.size();
  }

  JSG_REQUIRE(is_valid, Error, "Invalid authentication tag length");

  info.auth_tag_len = authTag.size();

  // Copy the auth tag so that later modifications to the JS buffer cannot affect the cipher.
  maybeAuthTag = kj::heapArray<kj::byte>(authTag.asArrayPtr());
}

jsg::JsUint8Array CryptoImpl::AeadHandle::getAuthTag(jsg::Lock& js) {
  JSG_REQUIRE(!ctx, Error, "Auth tag is only available once cipher context has been finalized");
  JSG_REQUIRE(mode == CipherMode::CIPHER, Error, "Getting the auth tag is only support for cipher");

  KJ_IF_SOME(ref, maybeAuthTag) {
    auto result = jsg::JsUint8Array::create(js, ref.asPtr());
    maybeAuthTag = kj::none;
    return result;
  }

  return jsg::JsUint8Array::create(js, 0);
}

kj::OneOf<jsg::Ref<CryptoImpl::CipherHandle>, jsg::Ref<CryptoImpl::AeadHandle>> CryptoImpl::
    newHandle(jsg::Lock& js,
        kj::uint mode,
        kj::String algorithm,
        jsg::Ref<CryptoKey> key,
        jsg::JsBufferSource iv,
        jsg::Optional<uint32_t> maybeAuthTagLength) {
  CipherMode cipherMode = static_cast<CipherMode>(mode);

  if (auto cipher = ncrypto::Cipher::FromName(algorithm.cStr())) {
    return CipherHandle::construct(
        js, cipherMode, algorithm, cipher, kj::mv(key), kj::mv(iv), kj::mv(maybeAuthTagLength));
  } else if (auto aead =
                 ncrypto::Aead::FromName(std::string_view(algorithm.begin(), algorithm.size()))) {
    return AeadHandle::construct(
        js, cipherMode, algorithm, aead, kj::mv(key), kj::mv(iv), kj::mv(maybeAuthTagLength));
  }

  JSG_FAIL_REQUIRE(Error, kj::str("Unknown or unsupported cipher: ", algorithm));
}

namespace {

// TODO(soon): For some reason the ncrypto implementation of these is not
// working for us but they do work in Node.js. Will need to figure out why.
// For now, it's easy enough to implement ourselves here.
using EVP_PKEY_cipher_t = int(
    EVP_PKEY_CTX* ctx, unsigned char* out, size_t* outlen, const unsigned char* in, size_t inlen);

template <EVP_PKEY_cipher_t cipher>
jsg::JsUint8Array Cipher(jsg::Lock& js,
    ncrypto::EVPKeyCtxPointer&& ctx,
    jsg::JsBufferSource& buffer,
    const CryptoImpl::PublicPrivateCipherOptions& options) {

  ncrypto::ClearErrorOnReturn clearErrorOnReturn;

  const EVP_MD* digest = nullptr;
  if (options.oaepHash.size() > 0) {
    digest = ncrypto::getDigestByName(options.oaepHash.cStr());
    JSG_REQUIRE(digest != nullptr, Error, "Unsupported hash digest");
  }

  JSG_REQUIRE(
      EVP_PKEY_CTX_set_rsa_padding(ctx.get(), options.padding), Error, "Failed to set the padding");

  if (digest != nullptr && options.padding == RSA_PKCS1_OAEP_PADDING) {
    JSG_REQUIRE(
        EVP_PKEY_CTX_set_rsa_oaep_md(ctx.get(), digest) == 1, Error, "Failed to set the digest");
    JSG_REQUIRE(EVP_PKEY_CTX_set_rsa_mgf1_md(ctx.get(), digest) == 1, Error,
        "Failed to set the mgf1 digest");
  }

  KJ_IF_SOME(labelRef, options.oaepLabel) {
    auto label = labelRef.getHandle(js);
    // EVP_PKEY_CTX_set0_rsa_oaep_label takes ownership of the buffer only on
    // success (return 1). Keep RAII ownership until the call succeeds so the
    // DataPointer destructor frees the buffer on the error path (e.g. when
    // padding is not RSA_PKCS1_OAEP_PADDING).
    auto data = ncrypto::DataPointer::Alloc(label.size());
    kj::ArrayPtr<kj::byte> dataPtr(data.get<kj::byte>(), data.size());
    dataPtr.copyFrom(label.asArrayPtr());
    JSG_REQUIRE(EVP_PKEY_CTX_set0_rsa_oaep_label(ctx.get(), data.get<uint8_t>(), data.size()) == 1,
        Error, "Failed to set the OAEP label");
    // Ownership has been transferred to ctx; prevent double-free.
    data.release();
  }

  size_t len;
  JSG_REQUIRE(cipher(ctx.get(), nullptr, &len, buffer.asArrayPtr().begin(), buffer.size()) == 1,
      Error, "Failed to determine output size");

  if (len == 0) {
    return jsg::JsUint8Array::create(js, 0);
  }

  auto buf = jsg::JsUint8Array::create(js, len);
  JSG_REQUIRE(cipher(ctx.get(), buf.asArrayPtr().begin(), &len, buffer.asArrayPtr().begin(),
                  buffer.size()) == 1,
      Error, "Failed to cipher/decipher");

  if (len < buf.size()) {
    auto newBuf = jsg::JsUint8Array::create(js, len);
    newBuf.asArrayPtr().copyFrom(buf.asArrayPtr().first(len));
    buf = kj::mv(newBuf);
  }

  return buf;
}
}  // namespace

jsg::JsUint8Array CryptoImpl::publicEncrypt(jsg::Lock& js,
    jsg::Ref<CryptoKey> key,
    jsg::JsBufferSource buffer,
    CryptoImpl::PublicPrivateCipherOptions options) {
  auto pkey = JSG_REQUIRE_NONNULL(tryGetKey(key), Error, "No key provided");
  JSG_REQUIRE(pkey.isRsaVariant(), Error, "publicEncrypt() currently only supports RSA keys");
  auto ctx = pkey.newCtx();
  JSG_REQUIRE(ctx.initForEncrypt(), Error, "Failed to init for encryption");
  return Cipher<EVP_PKEY_encrypt>(js, kj::mv(ctx), buffer, options);
}

jsg::JsUint8Array CryptoImpl::privateDecrypt(jsg::Lock& js,
    jsg::Ref<CryptoKey> key,
    jsg::JsBufferSource buffer,
    CryptoImpl::PublicPrivateCipherOptions options) {
  auto pkey = JSG_REQUIRE_NONNULL(tryGetKey(key), Error, "No key provided");
  JSG_REQUIRE(pkey.isRsaVariant(), Error, "publicEncrypt() currently only supports RSA keys");
  auto ctx = pkey.newCtx();
  JSG_REQUIRE(ctx.initForDecrypt(), Error, "Failed to init for decryption");
  return Cipher<EVP_PKEY_decrypt>(js, kj::mv(ctx), buffer, options);
}

jsg::JsUint8Array CryptoImpl::publicDecrypt(jsg::Lock& js,
    jsg::Ref<CryptoKey> key,
    jsg::JsBufferSource buffer,
    CryptoImpl::PublicPrivateCipherOptions options) {
  auto pkey = JSG_REQUIRE_NONNULL(tryGetKey(key), Error, "No key provided");
  JSG_REQUIRE(pkey.isRsaVariant(), Error, "publicEncrypt() currently only supports RSA keys");
  auto ctx = pkey.newCtx();
  JSG_REQUIRE(EVP_PKEY_verify_recover_init(ctx.get()) == 1, Error, "Failed to init for decryption");
  return Cipher<EVP_PKEY_verify_recover>(js, kj::mv(ctx), buffer,
      {
        .padding = options.padding,
        .oaepHash = kj::String(),
      });
}
jsg::JsUint8Array CryptoImpl::privateEncrypt(jsg::Lock& js,
    jsg::Ref<CryptoKey> key,
    jsg::JsBufferSource buffer,
    CryptoImpl::PublicPrivateCipherOptions options) {
  auto pkey = JSG_REQUIRE_NONNULL(tryGetKey(key), Error, "No key provided");
  JSG_REQUIRE(pkey.isRsaVariant(), Error, "publicEncrypt() currently only supports RSA keys");
  auto ctx = pkey.newCtx();
  JSG_REQUIRE(EVP_PKEY_sign_init(ctx.get()) == 1, Error, "Failed to init for encryption");
  return Cipher<EVP_PKEY_sign>(js, kj::mv(ctx), buffer,
      {
        .padding = options.padding,
        .oaepHash = kj::String(),
      });
}

namespace {
ncrypto::Cipher getCipher(kj::OneOf<kj::String, int>& nameOrNid) {
  KJ_SWITCH_ONEOF(nameOrNid) {
    KJ_CASE_ONEOF(nid, int) {
      return ncrypto::Cipher::FromNid(nid);
    }
    KJ_CASE_ONEOF(name, kj::String) {
      return ncrypto::Cipher::FromName(name.cStr());
    }
  }
  return {};
}
}  // namespace

jsg::Optional<CryptoImpl::CipherInfo> CryptoImpl::getCipherInfo(
    kj::OneOf<kj::String, int> nameOrNid, CryptoImpl::GetCipherInfoOptions options) {

  if (auto cipher = getCipher(nameOrNid)) {

    int keyLength = cipher.getKeyLength();
    int ivLength = cipher.getIvLength();

    if (options.ivLength != kj::none || options.keyLength != kj::none) {
      auto ctx = ncrypto::CipherCtxPointer::New();
      if (!ctx.init(cipher, true)) return kj::none;
      KJ_IF_SOME(len, options.keyLength) {
        if (!ctx.setKeyLength(len)) return kj::none;
        keyLength = len;
      }
      KJ_IF_SOME(len, options.ivLength) {
        // For CCM modes, the IV may be between 7 and 13 bytes.
        // For GCM and OCB modes, we'll check by attempting to
        // set the value. For everything else, just check that
        // check_len == iv_length.
        switch (cipher.getMode()) {
          case EVP_CIPH_CCM_MODE: {
            if (len < 7 || len > 13) return kj::none;
            break;
          }
          case EVP_CIPH_GCM_MODE: {
            if (!ctx.setIvLength(len)) return kj::none;
            break;
          }
          case EVP_CIPH_OCB_MODE: {
            if (!ctx.setIvLength(len)) return kj::none;
            break;
          }
          default:
            if (len != ivLength) return kj::none;
            break;
        }
        ivLength = len;
      }
    }

    auto nameCstr = cipher.getName();
    auto modeView = cipher.getModeLabel();
    kj::String name = kj::heapString(nameCstr);
    kj::String mode = kj::str(kj::heapArray<char>(modeView.data(), modeView.size()));

    return CipherInfo{
      .name = kj::mv(name),
      .nid = cipher.getNid(),
      .blockSize = cipher.getBlockSize(),
      .ivLength = ivLength,
      .keyLength = keyLength,
      .mode = kj::mv(mode),
    };
  }

  // If the cipher can't be found it might be an AEAD, which is handled using a different BoringSSL
  // interface
  KJ_SWITCH_ONEOF(nameOrNid) {
    KJ_CASE_ONEOF(nid, int) {
      // Can't safely find an AEAD by nid in boringssl
      return kj::none;
    }

    KJ_CASE_ONEOF(name, kj::String) {
      if (auto aead = ncrypto::Aead::FromName(std::string_view(name.begin(), name.size()))) {
        auto modeView = aead.getModeLabel();
        // The copy is strictly necessary
        kj::String mode = kj::str(kj::heapArray<char>(modeView.data(), modeView.size()));

        return CipherInfo{.name = kj::mv(name),
          .nid = aead.getNid(),
          .blockSize = aead.getBlockSize(),
          .ivLength = aead.getNonceLength(),
          .keyLength = aead.getKeyLength(),
          .mode = kj::mv(mode)};
      }
    }
  }

  return kj::none;
}

kj::ArrayPtr<kj::StringPtr> CryptoImpl::getCiphers() {
  // Cipher names are stored as string literals either within boringssl or ncrypto, so we can
  // safely return pointers to them.
  static kj::Array<kj::StringPtr> allCiphers = []() {
    kj::Vector<kj::StringPtr> allCiphers;
    ncrypto::Cipher::ForEach([&](const auto& name) { allCiphers.add(kj::StringPtr(name)); });

    ncrypto::Aead::ForEach(
        [&](const auto& name) { allCiphers.add(kj::StringPtr(name.data(), name.size())); });
    return allCiphers.releaseAsArray();
  }();

  return allCiphers;
}

#pragma endregion  // Cipher/Decipher

// =============================================================================
#pragma region ECDH

namespace {
ncrypto::ECPointPointer bufferToPoint(const EC_GROUP* group, jsg::JsBufferSource& buf) {
  JSG_REQUIRE(buf.size() <= INT32_MAX, Error, "buffer is too big");

  auto pub = ncrypto::ECPointPointer::New(group);
  JSG_REQUIRE(pub, Error, "Failed to allocate EC_POINT for a public key");

  ncrypto::Buffer<const unsigned char> buffer{
    .data = buf.asArrayPtr().begin(),
    .len = buf.size(),
  };

  JSG_REQUIRE(pub.setFromBuffer(buffer, group), Error, "Failed to set point");
  return pub;
}

point_conversion_form_t getFormat(kj::StringPtr format) {
  if (format == "compressed"_kj) return POINT_CONVERSION_COMPRESSED;
  if (format == "uncompressed"_kj) return POINT_CONVERSION_UNCOMPRESSED;
  if (format == "hybrid"_kj) return POINT_CONVERSION_HYBRID;
  JSG_FAIL_REQUIRE(Error, "Invalid ECDH public key format");
}

jsg::JsUint8Array ecPointToBuffer(
    jsg::Lock& js, const EC_GROUP* group, const EC_POINT* point, point_conversion_form_t form) {
  size_t len = EC_POINT_point2oct(group, point, form, nullptr, 0, nullptr);
  JSG_REQUIRE(len != 0, Error, "Failed to get public key length");

  auto buf = jsg::JsUint8Array::create(js, len);

  len = EC_POINT_point2oct(group, point, form, buf.asArrayPtr().begin(), buf.size(), nullptr);
  JSG_REQUIRE(len != 0, Error, "Failed to get public key");

  return buf;
}

bool isKeyValidForCurve(const EC_GROUP* group, const ncrypto::BignumPointer& private_key) {
  // Private keys must be in the range [1, n-1].
  // Ref: Section 3.2.1 - http://www.secg.org/sec1-v2.pdf
  if (private_key < ncrypto::BignumPointer::One()) {
    return false;
  }
  auto order = ncrypto::BignumPointer::New();
  JSG_REQUIRE(order, Error, "Internal failure when checking ECDH key");
  return EC_GROUP_get_order(group, order.get(), nullptr) && private_key < order;
}
}  // namespace

CryptoImpl::ECDHHandle::ECDHHandle(ncrypto::ECKeyPointer key)
    : key_(kj::mv(key)),
      group_(key_.getGroup()) {}

jsg::Ref<CryptoImpl::ECDHHandle> CryptoImpl::ECDHHandle::constructor(
    jsg::Lock& js, kj::String curveName) {

  int nid = OBJ_sn2nid(curveName.begin());
  JSG_REQUIRE(nid != NID_undef, Error, "Invalid curve");

  auto key = ncrypto::ECKeyPointer::NewByCurveName(nid);
  JSG_REQUIRE(key, Error, "Failed to create key using named curve");

  return js.alloc<CryptoImpl::ECDHHandle>(kj::mv(key));
}

jsg::JsUint8Array CryptoImpl::ECDHHandle::computeSecret(
    jsg::Lock& js, jsg::JsBufferSource otherPublicKey) {

  ncrypto::ClearErrorOnReturn clear_error_on_return;

  JSG_REQUIRE(key_.checkKey(), Error, "Invalid keypair");

  auto pub = bufferToPoint(group_, otherPublicKey);
  JSG_REQUIRE(pub, Error, "Invalid to set ECDH public key");

  int field_size = EC_GROUP_get_degree(group_);
  size_t out_len = (field_size + 7) / 8;

  auto buf = jsg::JsUint8Array::create(js, out_len);

  JSG_REQUIRE(ECDH_compute_key(buf.asArrayPtr().begin(), out_len, pub, key_.get(), nullptr), Error,
      "Failed to compute ECDH key");

  return buf;
}

void CryptoImpl::ECDHHandle::generateKeys() {
  ncrypto::ClearErrorOnReturn clear_error_on_return;
  JSG_REQUIRE(key_.generate(), Error, "Failed to generate keys");
}

jsg::JsUint8Array CryptoImpl::ECDHHandle::getPrivateKey(jsg::Lock& js) {
  auto b = key_.getPrivateKey();
  JSG_REQUIRE(b != nullptr, Error, "Failed to get ECDH private key");
  auto buf = jsg::JsUint8Array::create(js, ncrypto::BignumPointer::GetByteCount(b));
  JSG_REQUIRE(buf.size() ==
          ncrypto::BignumPointer::EncodePaddedInto(b, buf.asArrayPtr().begin(), buf.size()),
      Error, "Failed to encode the private key");
  return buf;
}

jsg::JsUint8Array CryptoImpl::ECDHHandle::getPublicKey(jsg::Lock& js, kj::String format) {
  const auto group = key_.getGroup();
  const auto pub = key_.getPublicKey();
  JSG_REQUIRE(pub != nullptr, Error, "Failed to get ECDH public key");
  point_conversion_form_t form = getFormat(format);
  return ecPointToBuffer(js, group, pub, form);
}

void CryptoImpl::ECDHHandle::setPrivateKey(jsg::Lock& js, jsg::JsBufferSource key) {

  JSG_REQUIRE(key.size() <= INT32_MAX, Error, "key is too big");

  ncrypto::BignumPointer priv(key.asArrayPtr().begin(), key.size());
  JSG_REQUIRE(priv, Error, "Failed to convert buffer to BN");

  JSG_REQUIRE(
      isKeyValidForCurve(group_, priv), Error, "Private key is not valid for specified curve.");

  auto new_key = key_.clone();
  JSG_REQUIRE(new_key, Error, "Internal error when setting private key");

  bool result = new_key.setPrivateKey(priv);
  priv.reset();

  JSG_REQUIRE(result, Error, "Failed to convert BN to a private key");

  ncrypto::ClearErrorOnReturn clear_error_on_return;

  auto priv_key = new_key.getPrivateKey();
  JSG_REQUIRE(priv_key, Error, "Failed to get ECDH private key");

  auto pub = ncrypto::ECPointPointer::New(group_);
  JSG_REQUIRE(pub, Error, "Internal error when initializing new EC point");

  JSG_REQUIRE(pub.mul(group_, priv_key), Error, "Failed to generate ECDH public key");

  JSG_REQUIRE(new_key.setPublicKey(pub), Error, "Failed to set generated public key");

  key_ = std::move(new_key);
  group_ = key_.getGroup();
}

jsg::JsUint8Array CryptoImpl::ECDHHandle::convertKey(
    jsg::Lock& js, jsg::JsBufferSource key, kj::String curveName, kj::String format) {
  ncrypto::ClearErrorOnReturn clear_error_on_return;

  JSG_REQUIRE(key.size() <= INT32_MAX, Error, "key is too big");
  if (key.size() == 0) {
    return jsg::JsUint8Array::create(js, 0);
  }

  int nid = OBJ_sn2nid(curveName.begin());
  JSG_REQUIRE(nid != NID_undef, Error, "Invalid curve");

  auto group = ncrypto::ECGroupPointer::NewByCurveName(nid);

  auto pub = bufferToPoint(group, key);
  JSG_REQUIRE(pub, Error, "Failed to convert buffer to EC_POINT");

  point_conversion_form_t form = getFormat(format);

  return ecPointToBuffer(js, group, pub, form);
}

#pragma endregion  // ECDH

}  // namespace workerd::api::node
