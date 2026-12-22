#!/usr/bin/env bash

# Copyright (c) 2017-2026 Cloudflare, Inc.
# Licensed under the Apache 2.0 license found in the LICENSE file or at:
#     https://opensource.org/licenses/Apache-2.0

set -euo pipefail

readonly ROOT="${TEST_SRCDIR}/${TEST_WORKSPACE}"
readonly CLANG_TIDY="${ROOT}/tools/clang_tidy"
readonly PLUGIN="${ROOT}/tools/clang-tidy/libworkerd-lint.so"
readonly POSITIVE="${ROOT}/tools/clang-tidy/legacy-abort-signal-positive-test.c++"
readonly NEGATIVE="${ROOT}/tools/clang-tidy/legacy-abort-signal-negative-test.c++"
# Stand-ins for basics.h and js-abort-signal.h, at paths the check exempts.
readonly STUBS="${ROOT}/tools/clang-tidy/tests/legacy-abort-signal"
readonly CHECK="workerd-legacy-abort-signal"
readonly CHECKS="-*,${CHECK}"

# Runs the check on a file. Reports diagnostics in headers too, so that a
# diagnostic in an exempt header is not hidden.
run_check() {
  "${CLANG_TIDY}" "--load=${PLUGIN}" --checks="${CHECKS}" --header-filter='.*' \
    --warnings-as-errors='*' "$1" -- -std=c++23 "-I${STUBS}" 2>&1
}

set +e
positive_output=$(run_check "${POSITIVE}")
positive_status=$?
set -e

if [[ ${positive_status} -eq 0 ]]; then
  printf '%s\n' "Expected ${CHECK} to reject the positive fixtures." >&2
  printf '%s\n' "${positive_output}" >&2
  exit 1
fi

# Asserts that a diagnostic with the given message is reported on the given
# fixture line, identifying the case that produced it.
expect_diag_at() {
  local line="$1"
  local message="$2"
  local description="$3"
  if ! grep -qF "legacy-abort-signal-positive-test.c++:${line}:" <<<"${positive_output}"; then
    printf 'Missing expected diagnostic (%s) on line %s\n' "${description}" "${line}" >&2
    printf '%s\n' "${positive_output}" >&2
    exit 1
  fi
  if ! grep -F "legacy-abort-signal-positive-test.c++:${line}:" <<<"${positive_output}" |
    grep -qF "${message}"; then
    printf 'Diagnostic on line %s (%s) has the wrong message; expected: %s\n' \
      "${line}" "${description}" "${message}" >&2
    printf '%s\n' "${positive_output}" >&2
    exit 1
  fi
}

# Resolves the line of a fixture case from a unique snippet of its source, so
# the assertions below do not depend on hard-coded line numbers.
line_of() {
  local needle="$1"
  local line
  line=$(grep -nF -- "${needle}" "${POSITIVE}" | head -n1 | cut -d: -f1)
  if [[ -z "${line}" ]]; then
    printf 'Fixture snippet not found: %s\n' "${needle}" >&2
    exit 1
  fi
  printf '%s' "${line}"
}

message() {
  printf 'use of the C++ %s outside the JsAbortSignal bridge; use JsAbortSignal' "$1"
}

expect_diag_at "$(line_of '  jsg::Ref<AbortSignal> signal;')" \
  "$(message AbortSignal)" "P1: a member"
expect_diag_at "$(line_of 'void takeMaybe(Maybe<jsg::Ref<::workerd::api::AbortSignal>> signal) {}')" \
  "$(message AbortSignal)" "P2: a qualified, nested parameter type"
expect_diag_at "$(line_of '  auto signal = js.alloc<AbortSignal>();')" \
  "$(message AbortSignal)" "P3: js.alloc<AbortSignal>"
expect_diag_at "$(line_of '  auto controller = jsg::alloc<AbortController>(js);')" \
  "$(message AbortController)" "P4: free-function jsg::alloc<AbortController>"
expect_diag_at "$(line_of '  return AbortSignal::maybeCancelWrap(js, holder.signal);')" \
  "$(message AbortSignal)" "P5: a static call"
expect_diag_at "$(line_of '  jsg::WeakRef<AbortController> controller;')" \
  "$(message AbortController)" "P6: a weak reference"
expect_diag_at "$(line_of '  return AbortSignal::Flag::NEVER_ABORTS;')" \
  "$(message AbortSignal)" "P7: a nested type"
expect_diag_at "$(line_of 'constexpr unsigned long SIGNAL_SIZE = sizeof(AbortSignal);')" \
  "$(message AbortSignal)" "P8: sizeof"
expect_diag_at "$(line_of '  REGISTER_TYPE(AbortController);')" \
  "$(message AbortController)" "P9: a macro argument"
expect_diag_at "$(line_of 'auto make = [&]() { auto signal = js.alloc<AbortSignal>(); };')" \
  "$(message AbortSignal)" "P10: a lambda"
expect_diag_at "$(line_of 'auto signal = js.alloc<AbortSignal>(/* in a template */);')" \
  "$(message AbortSignal)" "P11: a template instantiated twice"
expect_diag_at "$(line_of 'using LegacySignal = AbortSignal;')" \
  "$(message AbortSignal)" "P12: an alias"
expect_diag_at "$(line_of 'class DerivedSignal: public AbortSignal {};')" \
  "$(message AbortSignal)" "P13: a base class"

# Exact-count lock: one diagnostic per positive case, no more, no fewer.
expected_count=13
actual_count=$(grep -c "\[${CHECK}" <<<"${positive_output}" || true)
if [[ "${actual_count}" -ne "${expected_count}" ]]; then
  printf 'Expected exactly %s %s diagnostics, got %s\n' \
    "${expected_count}" "${CHECK}" "${actual_count}" >&2
  printf '%s\n' "${positive_output}" >&2
  exit 1
fi

set +e
negative_output=$(run_check "${NEGATIVE}")
negative_status=$?
set -e

if [[ ${negative_status} -ne 0 || "${negative_output}" == *"${CHECK}"* ]]; then
  printf '%s\n' "Expected the negative fixtures to be accepted." >&2
  printf '%s\n' "${negative_output}" >&2
  exit 1
fi

# The positive fixtures are accepted in the files that may name the C++
# classes, and still rejected in a file whose name only ends the same way.
for name in basics.c++ basics-test.c++ js-abort-signal.c++ not-basics.c++; do
  dir="${TEST_TMPDIR}/${name}/workerd/api"
  mkdir -p "${dir}"
  cp "${POSITIVE}" "${dir}/${name}"
  set +e
  output=$(run_check "${dir}/${name}")
  set -e
  if [[ "${name}" == not-* ]]; then
    if [[ "${output}" != *"${CHECK}"* ]]; then
      printf 'Expected the positive fixtures to be rejected in %s.\n' "${name}" >&2
      printf '%s\n' "${output}" >&2
      exit 1
    fi
  elif [[ "${output}" == *"${CHECK}"* ]]; then
    printf 'Expected the positive fixtures to be accepted in %s.\n' "${name}" >&2
    printf '%s\n' "${output}" >&2
    exit 1
  fi
done
