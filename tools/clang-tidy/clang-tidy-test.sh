#!/usr/bin/env bash

# Copyright (c) 2017-2026 Cloudflare, Inc.
# Licensed under the Apache 2.0 license found in the LICENSE file or at:
#     https://opensource.org/licenses/Apache-2.0

# Runs one check of the workerd-lint plugin over fixtures that say in comments what it must report,
# as capnp-cpp's clang_tidy_test does:
#
#   onEvent([this]() { handle(); }),  // CHECK-MATCH: 'onEvent' captures 'this'
#
# A line that ends in `// CHECK-MATCH` must produce exactly one diagnostic, whose message contains
# the text after the colon, if there is any. No other line may produce one. The test also fails if
# the plugin doesn't have the check, if a fixture doesn't compile, or if no fixture has a marker.
#
# Usage: clang-tidy-test.sh CHECK CLANG_TIDY PLUGIN FLAGS FIXTURE...
# Bazel passes each file as an rlocationpath relative to TEST_SRCDIR.

set -euo pipefail

readonly CHECK="$1"
readonly CLANG_TIDY="${TEST_SRCDIR}/$2"
readonly PLUGIN="${TEST_SRCDIR}/$3"
readonly FLAGS="${TEST_SRCDIR}/$4"
shift 4

# Some distributions ship clang-tidy's shared libraries as separate runfiles.
for library in ${CLANG_TIDY_LIBS:-}; do
  export LD_LIBRARY_PATH="${TEST_SRCDIR}/${library%/*}${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}"
done

# The inline config keeps clang-tidy from reading a .clang-tidy file above the fixture.
readonly TIDY_ARGS=(
  "--load=${PLUGIN}"
  --quiet
  "--config={}"
  "--checks=-*,${CHECK}"
)
# The C++ toolchain's flags, for its standard library headers.
mapfile -t TOOLCHAIN_FLAGS < "${FLAGS}"
readonly TOOLCHAIN_FLAGS

fail() {
  printf 'FAIL: %s\n' "$*" >&2
  exit 1
}

checks=$("${CLANG_TIDY}" "${TIDY_ARGS[@]}" --list-checks)
grep -qxF "    ${CHECK}" <<<"${checks}" || fail "the plugin has no check called ${CHECK}"

markers=0
mismatches=0

mismatch() {
  printf '%s\n' "$*" >&2
  mismatches=$((mismatches + 1))
}

for fixture in "$@"; do
  output=$("${CLANG_TIDY}" "${TIDY_ARGS[@]}" "${TEST_SRCDIR}/${fixture}" -- \
    "${TOOLCHAIN_FLAGS[@]}" -std=c++23 2>&1) || fail "clang-tidy failed on ${fixture}:
${output}"

  # The messages of the check's diagnostics in the fixture, by line number, one per text line.
  actual=()
  while IFS= read -r text; do
    if [[ "${text}" =~ ^(.*):([0-9]+):[0-9]+:\ (warning|error):\ (.*)\ \[([^]]*)\]$ &&
      "${BASH_REMATCH[1]}" == *"/${fixture}" && "${BASH_REMATCH[5]}" == "${CHECK}" ]]; then
      line="${BASH_REMATCH[2]}"
      actual[line]="${actual[line]:+${actual[line]}$'\n'}${BASH_REMATCH[4]}"
    fi
  done <<<"${output}"

  line=0
  while IFS= read -r source; do
    line=$((line + 1))
    messages="${actual[line]:-}"
    if [[ "${source}" =~ //\ CHECK-MATCH(:\ (.*))?$ ]]; then
      markers=$((markers + 1))
      expected="${BASH_REMATCH[2]}"
      if [[ -z "${messages}" ]]; then
        mismatch "${fixture}:${line}: missing diagnostic: ${expected}"
      elif [[ "${messages}" == *$'\n'* ]]; then
        mismatch "${fixture}:${line}: more than one diagnostic:"$'\n'"${messages}"
      elif [[ "${messages}" != *"${expected}"* ]]; then
        mismatch "${fixture}:${line}: expected \"${expected}\" in: ${messages}"
      fi
    elif [[ -n "${messages}" ]]; then
      mismatch "${fixture}:${line}: unexpected diagnostic: ${messages}"
    fi
  done < "${TEST_SRCDIR}/${fixture}"
done

((markers > 0)) || fail "no fixture has a // CHECK-MATCH marker"
((mismatches == 0)) || fail "${CHECK} diagnostics don't match the fixtures' markers"
