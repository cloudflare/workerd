#!/usr/bin/env bash

# Copyright (c) 2017-2026 Cloudflare, Inc.
# Licensed under the Apache 2.0 license found in the LICENSE file or at:
#     https://opensource.org/licenses/Apache-2.0

set -euo pipefail

readonly ROOT="${TEST_SRCDIR}/${TEST_WORKSPACE}"
readonly CLANG_TIDY="${ROOT}/tools/clang_tidy"
readonly PLUGIN="${ROOT}/tools/clang-tidy/libworkerd-lint.so"
readonly POSITIVE="${ROOT}/tools/clang-tidy/legacy-event-dispatch-positive-test.c++"
readonly NEGATIVE="${ROOT}/tools/clang-tidy/legacy-event-dispatch-negative-test.c++"
readonly CHECK="workerd-legacy-event-dispatch"
readonly CHECKS="-*,${CHECK}"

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

# Asserts that a diagnostic with the given message is reported on the given
# fixture line, identifying the case that produced it.
expect_diag_at() {
  local line="$1"
  local message="$2"
  local description="$3"
  if ! grep -qF "legacy-event-dispatch-positive-test.c++:${line}:" <<<"${positive_output}"; then
    printf 'Missing expected diagnostic (%s) on line %s\n' "${description}" "${line}" >&2
    printf '%s\n' "${positive_output}" >&2
    exit 1
  fi
  if ! grep -F "legacy-event-dispatch-positive-test.c++:${line}:" <<<"${positive_output}" |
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

call_message() {
  printf 'direct call of EventTarget::%s(); use JsEventTarget::%s()' "$1" "$2"
}

alloc_message() {
  printf 'direct allocation of %s; use a JsEvent factory' "$1"
}

expect_diag_at "$(line_of '  target.dispatchEventImpl(js, event);')" \
  "$(call_message dispatchEventImpl dispatch)" "P1: dispatchEventImpl() in a free function"
expect_diag_at "$(line_of '  return getHandlerCount("scheduled") != 0;')" \
  "$(call_message getHandlerCount getListenerCount)" "P2: implicit this in a subclass member"
expect_diag_at "$(line_of '  return target.getHandlerNames();')" \
  "$(call_message getHandlerNames getListenerTypes)" "P3: getHandlerNames()"
expect_diag_at "$(line_of '  target.removeAllHandlers();')" \
  "$(call_message removeAllHandlers removeAllListeners)" "P4: removeAllHandlers()"
expect_diag_at "$(line_of '  target.enableWarningOnSpecialEvents();')" \
  "$(call_message enableWarningOnSpecialEvents enableWarningOnSpecialEvents)" \
  "P5: enableWarningOnSpecialEvents()"
expect_diag_at "$(line_of 'auto fire = [&]() { target.dispatchEventImpl(js, event); };')" \
  "$(call_message dispatchEventImpl dispatch)" "P6: lambda outside the bridge"
expect_diag_at "$(line_of '  return js.alloc<MessageEvent>(1);')" \
  "$(alloc_message MessageEvent)" "P7: js.alloc<MessageEvent>"
expect_diag_at "$(line_of '  js.alloc<Event>(2);')" \
  "$(alloc_message Event)" "P8: js.alloc<Event> in a subclass that does not move"
expect_diag_at "$(line_of '  return jsg::alloc<CloseEvent>(1000);')" \
  "$(alloc_message CloseEvent)" "P9: free-function jsg::alloc<CloseEvent>"
expect_diag_at "$(line_of '  return js.alloc<CustomEvent>(3);')" \
  "$(alloc_message CustomEvent)" "P10: one moving event class allocating another"

# Exact-count lock: one diagnostic per positive case, no more, no fewer.
expected_count=10
actual_count=$(grep -c "\[${CHECK}" <<<"${positive_output}" || true)
if [[ "${actual_count}" -ne "${expected_count}" ]]; then
  printf 'Expected exactly %s %s diagnostics, got %s\n' \
    "${expected_count}" "${CHECK}" "${actual_count}" >&2
  printf '%s\n' "${positive_output}" >&2
  exit 1
fi

negative_output=$("${CLANG_TIDY}" "--load=${PLUGIN}" --checks="${CHECKS}" \
  --warnings-as-errors='*' "${NEGATIVE}" -- -std=c++23 2>&1)

if [[ "${negative_output}" == *"${CHECK}"* ]]; then
  printf '%s\n' "Expected the negative fixtures to be accepted." >&2
  printf '%s\n' "${negative_output}" >&2
  exit 1
fi
