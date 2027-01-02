#!/usr/bin/env bash
# workerd's lint, which CI's lint job runs (.github/workflows/test.yml): every
# target built with the caller's flags, such as --config=lint, then the I/O
# backend dependency graph check with the same flags.
set -euo pipefail
cd "$(dirname "$0")/../.."
# //tools/clang-tidy:released lints what the released binary is built from. It is not part of
# //..., so that other builds don't have to analyze it.
bazel build "$@" //... //tools/clang-tidy:released
bash build/rust_io_graph_check.sh "$@"
