#!/usr/bin/env bash

# Copyright (c) 2017-2026 Cloudflare, Inc.
# Licensed under the Apache 2.0 license found in the LICENSE file or at:
#     https://opensource.org/licenses/Apache-2.0

set -euo pipefail

readonly ROOT="${TEST_SRCDIR}/${TEST_WORKSPACE}"
readonly CLANG_TIDY="${ROOT}/tools/clang_tidy"
readonly PLUGIN="${ROOT}/tools/clang-tidy/libworkerd-lint.so"
readonly POSITIVE="${ROOT}/tools/clang-tidy/js-reentry-positive-test.c++"
readonly NEGATIVE="${ROOT}/tools/clang-tidy/js-reentry-negative-test.c++"
readonly CHECKS="-*,jsg-js-reentry"
readonly CONFIG="{CheckOptions: {\
jsg-js-reentry.NoJsFunctions: '::allowlisted::listedCount;ListedBase::listedVirtual', \
jsg-js-reentry.SafeReferents: 'safe::IsolateTables'}}"

set +e
positive_output=$("${CLANG_TIDY}" "--load=${PLUGIN}" --checks="${CHECKS}" --config="${CONFIG}" \
  --warnings-as-errors='*' "${POSITIVE}" -- -std=c++23 2>&1)
positive_status=$?
set -e

if [[ ${positive_status} -eq 0 ]]; then
  printf '%s\n' "Expected jsg-js-reentry to reject the positive fixtures." >&2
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

readonly CALL_ON="borrows JSG-owned state, and this call on it can run JavaScript"
readonly USED_AFTER="borrows JSG-owned state and is used after a call that can run JavaScript"

expect_diag "'signal' ${CALL_ON}" "P1: AbortSignal::any follower aborted through a reference"
expect_diag "'attached' ${CALL_ON}" "P2: pull() called through a KJ_IF_SOME borrow"
expect_diag "this loop iterates JSG-owned state across a call that can run JavaScript" \
  "P3: callbacks run while iterating the subscriber list"
expect_diag "'req' ${USED_AFTER}" "P4: pending read request used after push()"
expect_diag "'entry' ${USED_AFTER}" "P5: module entry used after Evaluate()"
expect_diag "'line' ${USED_AFTER}" "P6: view into a buffer used after a JS call"
expect_diag "'first' ${USED_AFTER}" "P7: JS reached through a call cycle"
expect_diag "'reader' ${CALL_ON}" "P8: read() called through an unannotated virtual taking the lock"
expect_diag "'flag' ${USED_AFTER}" "P9: Has() can run a proxy trap"
expect_diag "'pending' ${USED_AFTER}" "P10: a loop's next pass uses the borrow after the call"
expect_diag "'unlistedTables' ${USED_AFTER}" "P11: a borrow into a type not in SafeReferents"
expect_diag "'ptr' ${USED_AFTER}" "P12: indeterminately sequenced call argument may read before rebind"
expect_diag "'beforePush' ${USED_AFTER}" "P13: JS runs in the second declarator"

# Exact-count lock: one diagnostic per expectation above, no more, no fewer.
expected_count=13
actual_count=$(grep -c "\[jsg-js-reentry" <<<"${positive_output}" || true)
if [[ "${actual_count}" -ne "${expected_count}" ]]; then
  printf 'Expected exactly %s jsg-js-reentry diagnostics, got %s\n' \
    "${expected_count}" "${actual_count}" >&2
  printf '%s\n' "${positive_output}" >&2
  exit 1
fi

# Without set +e, a negative run that reports a diagnostic would exit here without printing it.
set +e
negative_output=$("${CLANG_TIDY}" "--load=${PLUGIN}" --checks="${CHECKS}" --config="${CONFIG}" \
  --warnings-as-errors='*' "${NEGATIVE}" -- -std=c++23 2>&1)
negative_status=$?
set -e

if [[ "${negative_status}" -ne 0 || "${negative_output}" == *"jsg-js-reentry"* ]]; then
  printf '%s\n' "Expected the negative fixtures to be accepted." >&2
  printf '%s\n' "${negative_output}" >&2
  exit 1
fi
