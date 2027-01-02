#! /bin/bash
# simple wrapper script to execute clang-tidy

set -euo pipefail

CLANG_TIDY_BIN=$1
shift

OUTPUT=$1
shift

# Path to the workerd-lint plugin shared library.
CLANG_TIDY_PLUGIN=$1
shift

CLANG_TIDY=("${CLANG_TIDY_BIN}" "--load=${CLANG_TIDY_PLUGIN}")

# A file whose checks are split over several actions (see check_splits.bzl) passes its groups of
# check name globs in CLANG_TIDY_CHECK_GROUPS, with commas between a group's globs and semicolons
# between groups, and the index of the group that this action runs in CLANG_TIDY_CHECK_GROUP. The
# index after the last group's stands for the checks that are in no group.
if [[ -n "${CLANG_TIDY_CHECK_GROUPS:-}" ]]; then
  # Each glob, after the index of its group and a colon.
  GLOBS=()
  IFS=';' read -ra CHECK_GROUPS <<< "$CLANG_TIDY_CHECK_GROUPS"
  for INDEX in "${!CHECK_GROUPS[@]}"; do
    IFS=',' read -ra GROUP_GLOBS <<< "${CHECK_GROUPS[INDEX]}"
    for GLOB in "${GROUP_GLOBS[@]}"; do
      GLOBS+=("$INDEX:$GLOB")
    done
  done

  # clang-tidy's own options are the arguments before the source file.
  OPTION_COUNT=0
  for ARG in "$@"; do
    [[ "$ARG" == -* ]] || break
    OPTION_COUNT=$((OPTION_COUNT + 1))
  done

  # Disable, by name, each enabled check that another action runs. The rest of the check filter
  # stays as it is, so that this action runs its checks as a single action would.
  LIST_STDERR=$(mktemp)
  if ! ENABLED_CHECKS=$("${CLANG_TIDY[@]}" "${@:1:OPTION_COUNT}" --list-checks -- 2> "$LIST_STDERR"); then
    cat "$LIST_STDERR" >&2
    rm -f "$LIST_STDERR"
    exit 1
  fi
  rm -f "$LIST_STDERR"
  OTHER_CHECKS=""
  while read -r CHECK; do
    GROUP=${#CHECK_GROUPS[@]}
    for GLOB in "${GLOBS[@]}"; do
      # The right-hand side is a pattern.
      # shellcheck disable=SC2053
      if [[ "$CHECK" == ${GLOB#*:} ]]; then
        GROUP=${GLOB%%:*}
        break
      fi
    done
    [[ "$GROUP" == "$CLANG_TIDY_CHECK_GROUP" ]] || OTHER_CHECKS+=",-$CHECK"
  done < <(sed -n 's/^    //p' <<< "$ENABLED_CHECKS")

  if [[ -n "$OTHER_CHECKS" ]]; then
    # Only the last --checks option counts, so extend that one, or add one.
    ARGS=("$@")
    LAST=-1
    for ((INDEX = 0; INDEX < OPTION_COUNT; INDEX++)); do
      [[ "${ARGS[INDEX]}" == --checks=* ]] && LAST=$INDEX
    done
    if ((LAST >= 0)); then
      ARGS[LAST]+=$OTHER_CHECKS
    else
      ARGS=("--checks=${OTHER_CHECKS#,}" "${ARGS[@]}")
      OPTION_COUNT=$((OPTION_COUNT + 1))
    fi
    set -- "${ARGS[@]}"

    # None of this action's checks is enabled for the file, so there is nothing to run.
    if ! REMAINING=$("${CLANG_TIDY[@]}" "${@:1:OPTION_COUNT}" --list-checks -- 2>&1) &&
      [[ "$REMAINING" == *"No checks enabled."* ]]; then
      touch "$OUTPUT"
      exit 0
    fi
  fi
fi

PWD=$(pwd)/
ESCAPED_PWD=$(sed 's/[\*\.&/]/\\&/g' <<< "$PWD")

# Interestingly clang-tidy prints real errors to stdout, but system message like
# `4 warnings generated` when they are filtered out, to stderr.
# Save stderr and print only on errors to reduce the clutter.
CLANG_TIDY_STDERR=$(mktemp)

set +e
"${CLANG_TIDY[@]}" "$@" 2>"$CLANG_TIDY_STDERR" | \
  # clang-tidy insists on printing absolute file paths, chop current dir off
  sed "s/$ESCAPED_PWD//g"
CLANG_TIDY_EXIT_CODE=$?
set -e

if [[ $CLANG_TIDY_EXIT_CODE -ne 0 ]]; then
  cat "$CLANG_TIDY_STDERR" >&2
  rm -f "$CLANG_TIDY_STDERR"
  exit $CLANG_TIDY_EXIT_CODE
fi

rm -f "$CLANG_TIDY_STDERR"

# bazel needs run action to produce some output, touch the file
touch "$OUTPUT"
