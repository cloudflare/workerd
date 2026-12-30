#!/usr/bin/env bash

# Copyright (c) 2017-2026 Cloudflare, Inc.
# Licensed under the Apache 2.0 license found in the LICENSE file or at:
#     https://opensource.org/licenses/Apache-2.0

set -euo pipefail

readonly ROOT="${TEST_SRCDIR}/${TEST_WORKSPACE}"
readonly CLANG_TIDY="${CLANG_TIDY:-${ROOT}/tools/clang_tidy}"
readonly PLUGIN="${PLUGIN:-${ROOT}/tools/clang-tidy/libworkerd-lint.so}"
readonly POSITIVE="${POSITIVE:-${ROOT}/tools/clang-tidy/thread-bound-member-positive-test.c++}"
readonly NEGATIVE="${NEGATIVE:-${ROOT}/tools/clang-tidy/thread-bound-member-negative-test.c++}"
readonly CHECKS="-*,jsg-thread-bound-member"

if [[ -n "${CLANG_TIDY_LIBS:-}" ]]; then
  LD_LIBRARY_PATH=$(
    for LIBRARY in ${CLANG_TIDY_LIBS}; do dirname "${PWD}/${LIBRARY}"; done | sort -u | tr '\n' ':'
  )
  export LD_LIBRARY_PATH
fi

set +e
positive_output=$("${CLANG_TIDY}" "--load=${PLUGIN}" --checks="${CHECKS}" \
  --header-filter='.*thread-bound-member-mocks\.h' \
  --warnings-as-errors='*' "${POSITIVE}" -- -std=c++23 2>&1)
positive_status=$?
set -e

if [[ ${positive_status} -eq 0 ]]; then
  printf '%s\n' "Expected jsg-thread-bound-member to reject the positive fixtures." >&2
  printf '%s\n' "${positive_output}" >&2
  exit 1
fi

expect_diag() {
  local needle="$1"
  local description="$2"
  if [[ "${positive_output}" != *"${needle}"* ]]; then
    printf 'Missing expected diagnostic (%s): %s\n' "${description}" "${needle}" >&2
    printf '%s\n' "${positive_output}" >&2
    exit 1
  fi
}

expect_diag "'streamErrnos' holds non-atomic shared ownership ('kj::Rc<workerd::api::Errnos>')" \
  "P1: kj::Maybe<kj::Rc<T>>"
expect_diag "'shared' holds non-atomic shared ownership" "P2: kj::Own of a kj::Refcounted"
expect_diag "'task' holds a KJ async or I/O object" "P3: kj::Promise"
expect_diag "'canceler' holds a KJ async or I/O object" "P4: kj::Canceler by value"
expect_diag "'stream' holds a KJ async or I/O object" "P5: kj::Own<kj::AsyncIoStream>"
expect_diag "'state' holds non-atomic shared ownership" "P6: in a struct held by value"
expect_diag "'sameState' holds non-atomic shared ownership" "P6: the same struct in another resource"
expect_diag "note: through 'nestedRc'" "P6: note at the member inside the struct"
expect_diag "'impl' holds a KJ async or I/O object" "P7: in a struct held through kj::Own"
expect_diag "note: through 'pending'" "P7: note at the member inside the struct"
expect_diag "'either' holds non-atomic shared ownership" "P8: kj::OneOf alternative"
expect_diag "'byId' holds non-atomic shared ownership" "P9: kj::HashMap value"
expect_diag "'mixinRc' holds non-atomic shared ownership" "P10: in a base that is not a resource"
expect_diag "'templatedRc' holds non-atomic shared ownership" "P11: in a template instantiation"
expect_diag "'boxedTask' holds a KJ async or I/O object" "P12: kj::Own of a library type"
expect_diag "'deepRc' holds non-atomic shared ownership" "P13: in an indirect base"
expect_diag "'arcOfAsync' holds a KJ async or I/O object" "P14: in a kj::Arc's pointee"
expect_diag "note: through 'atomicCanceler'" "P14: note at the async member"
expect_diag "'ownOfAtomicAsync' holds a KJ async or I/O object" "P15: atomic kj::Own's pointee"
expect_diag "'lockState' holds non-atomic shared ownership" "P16: in an IsolateRc's pointee"
expect_diag "'rcOfResource' holds non-atomic shared ownership" "P17: kj::Rc of a resource"
expect_diag "'ownOfResource' holds non-atomic shared ownership" "P18: kj::Own of a resource"
expect_diag "'fulfiller' holds a KJ async or I/O object" "P19: kj::Own<kj::PromiseFulfiller>"
expect_diag "'arcOfStream' holds a KJ async or I/O object" "P20: kj::Arc of an async object"
expect_diag "'isolateRcOfStream' holds a KJ async or I/O object" "P21: IsolateRc of an async object"
expect_diag "'weakRc' holds non-atomic shared ownership" "P22: kj::WeakRc"
expect_diag "'ringOfRc' holds non-atomic shared ownership" "P23: workerd::RingBuffer element"
expect_diag "'tracedState' holds a KJ async or I/O object" "P24: in a jsg::TracedOwn's object"
expect_diag "note: through 'tracedTask'" "P24: note at the member"
expect_diag "'memoizedTask' holds a KJ async or I/O object" "P25: jsg::MemoizedIdentity value"
expect_diag "'rpcResponse' holds a KJ async or I/O object" "P26a: capnp::Response on resource"
expect_diag "'rpcPipeline' holds a KJ async or I/O object" "P26b: capnp::AnyPointer::Pipeline on resource"
expect_diag "jsg::wrapOpaque() stores a KJ async or I/O object" "P27: wrapOpaque with stream"
expect_diag "jsg::Promise continuation stores non-atomic shared ownership" "P28: then capturing kj::Rc"
expect_diag "jsg::Promise continuation stores a KJ async or I/O object" "P29: then capturing struct with stream"
expect_diag "note: through 'stdoutInput'" "P29: note at nested stream field"
expect_diag "jsg::Promise result stores a KJ async or I/O object" "P30: then returning capnp client"
expect_diag "IoContext::awaitIo() result stores a KJ async or I/O object" "P31: 2-arg awaitIo returning capnp::Response"
expect_diag "jsg::Promise::Resolver::resolve() stores a KJ async or I/O object" "P32: resolve with capnp::Response"
expect_diag "jsg::Lock::resolvedPromise() stores non-atomic shared ownership" "P33: resolvedPromise with kj::Rc"
expect_diag "jsg::Promise continuation stores non-atomic shared ownership ('kj::Rc<workerd::api::Shared>')" "P34: VisitableLambda capturing kj::Rc"
expect_diag "jsg::Lock::opaque() stores a KJ async or I/O object" "P35: Lock::opaque with stream"
expect_diag "jsg::Lock::evalNow() stores non-atomic shared ownership" "P36: Lock::evalNow returning kj::Rc"
expect_diag "IoContext::awaitIo() result stores a KJ async or I/O object" "P37/P38: awaitIoLegacy / awaitDeferredProxy"
expect_diag "IoContext::awaitJs() visitable continuation stores non-atomic shared ownership" "P39: awaitJs visitable lambda capturing kj::Rc"

if [[ "${positive_output}" == *"atomicStateRc"* ]]; then
  printf '%s\n' "P14: a kj::Rc inside a kj::Arc's pointee must not be reported." >&2
  printf '%s\n' "${positive_output}" >&2
  exit 1
fi

if [[ "${positive_output}" == *"thread-bound-member-mocks.h:"*"error:"* ]]; then
  printf '%s\n' "Internal jsg bridge functions in header must not emit diagnostics." >&2
  printf '%s\n' "${positive_output}" >&2
  exit 1
fi

# Exact-count lock: one diagnostic per positive case (two for P6 and P26), no more, no fewer.
expected_count=41
actual_count=$(grep -c "\[jsg-thread-bound-member" <<<"${positive_output}" || true)
if [[ "${actual_count}" -ne "${expected_count}" ]]; then
  printf 'Expected exactly %s jsg-thread-bound-member diagnostics, got %s\n' \
    "${expected_count}" "${actual_count}" >&2
  printf '%s\n' "${positive_output}" >&2
  exit 1
fi

set +e
negative_output=$("${CLANG_TIDY}" "--load=${PLUGIN}" --checks="${CHECKS}" \
  --warnings-as-errors='*' "${NEGATIVE}" -- -std=c++23 2>&1)
negative_status=$?
set -e

if [[ ${negative_status} -ne 0 || "${negative_output}" == *"jsg-thread-bound-member"* ]]; then
  printf '%s\n' "Expected the negative fixtures to be accepted." >&2
  printf '%s\n' "${negative_output}" >&2
  exit 1
fi
