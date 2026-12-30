#!/usr/bin/env bash

# Copyright (c) 2017-2026 Cloudflare, Inc.
# Licensed under the Apache 2.0 license found in the LICENSE file or at:
#     https://opensource.org/licenses/Apache-2.0

set -euo pipefail

readonly ROOT="${TEST_SRCDIR}/${TEST_WORKSPACE}"
readonly CLANG_TIDY="${ROOT}/tools/clang_tidy"
readonly PLUGIN="${ROOT}/tools/clang-tidy/libworkerd-lint.so"
readonly POSITIVE="${ROOT}/tools/clang-tidy/stable-visit-positive-test.c++"
readonly NEGATIVE="${ROOT}/tools/clang-tidy/stable-visit-negative-test.c++"
readonly CHECK="jsg-stable-visit"
readonly CHECKS="-*,${CHECK}"

readonly MESSAGE="under a condition that does not depend on it"

set +e
positive_output=$("${CLANG_TIDY}" "--load=${PLUGIN}" --checks="${CHECKS}" \
  --warnings-as-errors='*' "${POSITIVE}" -- -std=c++23 2>&1)
positive_status=$?
set -e

if [[ ${positive_status} -eq 0 ]]; then
  printf '%s\n' "Expected ${CHECK} to reject the positive fixtures." >&2
  printf '%s\n' "${positive_output}" >&2
  exit 1
fi

# Asserts that a diagnostic with the given message is reported on the line of
# the given fixture snippet.
expect_diag() {
  local needle="$1"
  local message="$2"
  local description="$3"
  local line
  line=$(grep -nF -- "${needle}" "${POSITIVE}" | head -n1 | cut -d: -f1)
  if [[ -z "${line}" ]]; then
    printf 'Fixture snippet not found: %s\n' "${needle}" >&2
    exit 1
  fi
  if ! grep -F "stable-visit-positive-test.c++:${line}:" <<<"${positive_output}" |
    grep -qF "${message}"; then
    printf 'Missing expected diagnostic (%s) on line %s: %s\n' "${description}" "${line}" \
      "${message}" >&2
    printf '%s\n' "${positive_output}" >&2
    exit 1
  fi
}

expect_diag ";  // P1" "${MESSAGE}" "P1: visit under a flag"
expect_diag ";  // P2" "${MESSAGE}" "P2: early return on a flag"
expect_diag ";  // P3" "${MESSAGE}" "P3: KJ_IF_SOME on another member"
expect_diag ";  // P4" "${MESSAGE}" "P4: switch on another member"
expect_diag ";  // P5" "${MESSAGE}" "P5: visitForGc under a method call"
expect_diag ";  // P6" "${MESSAGE}" "P6: condition names another member"
expect_diag ";  // P7" "${MESSAGE}" "P7: visit under a flag in a class template"
expect_diag ";  // P8" "${MESSAGE}" "P8: helper condition that reads no autogate"
expect_diag ";  // P9" "${MESSAGE}" "P9: KJ_IF_SOME early return on another member"
expect_diag ";  // P10" "${MESSAGE}" "P10: KJ_SWITCH_ONEOF case return on another member"
expect_diag ";  // P11" "${MESSAGE}" "P11: early return nested in two ifs"
expect_diag ";  // P12" "${MESSAGE}" "P12: autogate combined with a flag"
expect_diag ";  // P13" "${MESSAGE}" "P13: helper reading an autogate and a flag"
expect_diag ";  // P14" "${MESSAGE}" "P14: static helper given a flag"
expect_diag ";  // P15" "${MESSAGE}" "P15: autogate read with a member key"
expect_diag ";  // P16" "${MESSAGE}" "P16: static helper reading a mutable static"

# Exact-count lock: one diagnostic per positive case, no more, no fewer.
expected_count=16
actual_count=$(grep -c "\[${CHECK}" <<<"${positive_output}" || true)
if [[ "${actual_count}" -ne "${expected_count}" ]]; then
  printf 'Expected exactly %s %s diagnostics, got %s\n' "${expected_count}" "${CHECK}" \
    "${actual_count}" >&2
  printf '%s\n' "${positive_output}" >&2
  exit 1
fi

set +e
negative_output=$("${CLANG_TIDY}" "--load=${PLUGIN}" --checks="${CHECKS}" \
  --warnings-as-errors='*' "${NEGATIVE}" -- -std=c++23 2>&1)
negative_status=$?
set -e

if [[ ${negative_status} -ne 0 || "${negative_output}" == *"${CHECK}"* ]]; then
  printf '%s\n' "Expected the negative fixtures to be accepted." >&2
  printf '%s\n' "${negative_output}" >&2
  exit 1
fi
