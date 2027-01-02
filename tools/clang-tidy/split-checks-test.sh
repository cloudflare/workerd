#!/usr/bin/env bash

# Copyright (c) 2017-2026 Cloudflare, Inc.
# Licensed under the Apache 2.0 license found in the LICENSE file or at:
#     https://opensource.org/licenses/Apache-2.0

# Tests that build/tools/clang_tidy/clang_tidy_wrapper.sh, given a file's groups of checks (see
# build/tools/clang_tidy/check_splits.bzl), runs each enabled check in exactly one of the file's
# actions.

set -euo pipefail

readonly ROOT="${TEST_SRCDIR}/${TEST_WORKSPACE}"
readonly WRAPPER="${ROOT}/build/tools/clang_tidy/clang_tidy_wrapper.sh"
readonly CLANG_TIDY="${ROOT}/tools/clang_tidy"
readonly PLUGIN="${ROOT}/tools/clang-tidy/libworkerd-lint.so"
readonly FIXTURE="${ROOT}/tools/clang-tidy/split-checks-test.c++"
readonly OUTPUT="${TEST_TMPDIR}/output"

# The checks that the fixture has a finding for, in the order that `sort` puts them in.
readonly MOVE="bugprone-use-after-move"
readonly UNINITIALIZED="clang-analyzer-optin.cplusplus.UninitializedObject"
readonly NULLPTR="modernize-use-nullptr"
readonly TYPENAME="readability-redundant-typename"

# Prints the check behind each finding of one of the fixture's actions, sorted, on one line. The
# arguments are the fixture's groups and the index of the action's group; without them the
# fixture has a single action.
findings() {
  rm -f "${OUTPUT}"
  local report
  if ! report=$(CLANG_TIDY_CHECK_GROUPS="${1:-}" CLANG_TIDY_CHECK_GROUP="${2:-}" "${WRAPPER}" \
    "${CLANG_TIDY}" "${OUTPUT}" "${PLUGIN}" --quiet "--config={}" \
    "--checks=-*,${MOVE},${UNINITIALIZED},${NULLPTR},${TYPENAME}" \
    "${FIXTURE}" -- -xc++ -std=c++23 2>&1); then
    printf 'The wrapper failed:\n%s\n' "${report}" >&2
    exit 1
  fi
  if [[ ! -e "${OUTPUT}" ]]; then
    printf '%s\n' "The wrapper didn't write its output file." >&2
    exit 1
  fi
  sed -n 's/.*: warning: .* \[\(.*\)\]$/\1/p' <<< "${report}" | sort | tr '\n' ' '
}

# Fails unless the action reports findings of exactly the expected checks.
expect() {
  local expected="$1"
  shift
  local actual
  actual=$(findings "$@")
  if [[ "${actual}" != "${expected}" ]]; then
    printf 'Groups "%s", action "%s": expected findings of "%s", got "%s".\n' \
      "${1:-}" "${2:-}" "${expected}" "${actual}" >&2
    exit 1
  fi
}

readonly ALL="${MOVE} ${UNINITIALIZED} ${NULLPTR} ${TYPENAME} "

# A single action runs every check. The fixture's NOLINT line stays silent, here and below.
expect "${ALL}"

# Each group's action runs the group's checks, and the last action the checks in no group.
readonly SPLIT="${NULLPTR};bugprone-*,clang-analyzer-*"
expect "${NULLPTR} " "${SPLIT}" 0
expect "${MOVE} ${UNINITIALIZED} " "${SPLIT}" 1
expect "${TYPENAME} " "${SPLIT}" 2

# A check runs in the first group that matches it. An action with none of its checks enabled,
# or with all of them in earlier groups, reports nothing and succeeds.
readonly FIRST_MATCH="cert-*;*;${NULLPTR}"
expect "" "${FIRST_MATCH}" 0
expect "${ALL}" "${FIRST_MATCH}" 1
expect "" "${FIRST_MATCH}" 2
expect "" "${FIRST_MATCH}" 3
