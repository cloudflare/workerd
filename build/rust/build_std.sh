#!/usr/bin/env bash

# Copyright (c) 2026 Cloudflare, Inc.
# Licensed under the Apache 2.0 license found in the LICENSE file or at:
#     https://opensource.org/licenses/Apache-2.0

# Builds a sanitizer-instrumented Rust standard library for rules_rust.
#
# Arguments:
#   RUSTC_BIN            Path to the rustc binary.
#   CARGO_BIN            Path to the cargo binary.
#   RUST_STD_LIB_DIR     Directory containing the prebuilt host rust-std libraries.
#   RUST_LIBRARY         Root of Rust's library source tree.
#   TARGET_DIR           Cargo target directory.
#   OUTPUT_DIR           Directory for stable-named rlibs declared to Bazel.
#   WORK_DIR             Scratch directory for the generated Cargo package.
#   TARGET_TRIPLE        Rust target triple.
#   SANITIZER            rustc -Zsanitizer value.
#   EXTRA_RUSTFLAGS      Space-separated additional rustc flags (may be empty).
#   LINKER               Linker for the build scripts, run from the execution root.
#   CRATE...             Standard-library crates declared as Bazel outputs.

set -euo pipefail

if [[ $# -lt 12 ]]; then
  echo "usage: $0 RUSTC_BIN CARGO_BIN RUST_STD_LIB_DIR RUST_LIBRARY TARGET_DIR OUTPUT_DIR WORK_DIR TARGET_TRIPLE SANITIZER EXTRA_RUSTFLAGS LINKER CRATE..." >&2
  exit 2
fi

# Portable across GNU and BSD userlands (macOS ships bash 3.2 and lacks GNU realpath -m):
# existing directories resolve via pwd -P, not-yet-existing outputs via their (existing) parent.
abs_dir() { (cd "$1" && pwd -P); }
abs_path() { printf '%s/%s\n' "$(abs_dir "$(dirname "$1")")" "$(basename "$1")"; }

rustc_bin=$(abs_path "$1")
cargo_bin=$(abs_path "$2")
rust_std_lib_dir=$(abs_dir "$3")
rust_library=$(abs_dir "$4")
target_dir=$(abs_path "$5")
output_dir=$(abs_path "$6")
work=$(abs_path "$7")
target_triple=$8
sanitizer=$9
extra_rustflags=${10}
linker=$(abs_path "${11}")
shift 11
crates=("$@")

rust_root=$(dirname "$(dirname "$rustc_bin")")

rm -rf "$target_dir" "$output_dir" "$work"
mkdir -p "$work/src" "$work/cargo-home" "$work/sysroot/lib/rustlib/$target_triple/lib" "$output_dir"

# rules_rust splits rustc and rust-std into separate repositories, while Cargo's build scripts
# expect the prebuilt host standard library under rustc's sysroot. Compose a symlinked sysroot
# combining both so Cargo and rustc see a standard layout.
if [[ -d "$rust_root/lib/rustlib/$target_triple/bin" ]]; then
  ln -s "$rust_root/lib/rustlib/$target_triple/bin" "$work/sysroot/lib/rustlib/$target_triple/bin"
fi
if [[ -d "$rust_root/lib/rustlib/$target_triple/lib" ]]; then
  ln -s "$rust_root/lib/rustlib/$target_triple/lib"/* "$work/sysroot/lib/rustlib/$target_triple/lib/"
fi
ln -sf "$rust_std_lib_dir"/* "$work/sysroot/lib/rustlib/$target_triple/lib/"

cat > "$work/rustc" <<EOF
#!/usr/bin/env bash
exec "$rustc_bin" --sysroot "$work/sysroot" "\$@"
EOF
chmod +x "$work/rustc"

cat > "$work/Cargo.toml" <<'EOF'
[package]
name = "workerd-build-std"
version = "0.0.0"
edition = "2024"

[profile.release]
debug = true
EOF

touch "$work/src/lib.rs"

# rust-src includes the exact third-party sources selected by the standard
# library's lockfile. Offline mode keeps this action hermetic.
cat > "$work/cargo-home/config.toml" <<EOF
[source.crates-io]
replace-with = "vendored-sources"
[source.vendored-sources]
directory = "$rust_library/vendor"
EOF

export PATH="$rust_root/bin:$PATH"
export RUSTC="$work/rustc"
export CARGO_HOME="$work/cargo-home"
# Cargo also reads config.toml from every ancestor of the working directory, and Bazel's
# sandbox lives under the developer's home (~/Library/Caches/bazel on macOS, ~/.cache/bazel on
# Linux), so a developer's ~/.cargo/config.toml leaks into this action. Explicitly unset the
# settings that would redirect the compiler (an empty wrapper disables it); RUSTFLAGS and the
# linker are pinned below via the target-specific env var, which outranks config files.
export RUSTC_WRAPPER=
export RUSTC_WORKSPACE_WRAPPER=
export CARGO_NET_OFFLINE=true
export CARGO_TARGET_DIR="$target_dir"
# Cargo has no public override for rust-src's location. This test-only hook is
# what Cargo itself uses to exercise -Zbuild-std against a separate source tree.
export __CARGO_TESTS_ONLY_SRC_ROOT="$rust_library"

# Cargo applies target-specific flags to the generated package and every build-std dependency. The
# action only builds rlibs; sanitizer runtime selection is deferred to the final Bazel link, where
# Rust and C++ share Clang's runtime.
target_env="CARGO_TARGET_$(printf '%s' "$target_triple" | tr '[:lower:]-' '[:upper:]_')"
export "${target_env}_RUSTFLAGS=-Zsanitizer=$sanitizer${extra_rustflags:+ $extra_rustflags}"
# The build scripts run here, so the target is also the host, and Cargo links them with this.
export "${target_env}_LINKER=$linker"
BUILD_STD_EXECROOT=$(pwd -P)
export BUILD_STD_EXECROOT

"$cargo_bin" build \
  --manifest-path "$work/Cargo.toml" \
  --release \
  --target "$target_triple" \
  -Zbuild-std=std,panic_unwind,test \
  -Zbuild-std-features=backtrace,panic-unwind \
  --message-format=json-render-diagnostics > "$work/messages.json"

# Where Cargo puts intermediate artifacts is an implementation detail; Cargo 1.100 moved them from
# deps/ to a directory per build unit. Its JSON messages name each artifact it built. Only those
# under the target triple's directory are for the target; host ones are for build scripts.
target_artifacts=$(grep -o '"filenames":\[[^]]*\]' "$work/messages.json" \
  | grep -o '"[^"]*\.r[a-z]*"' | tr -d '"' | grep -F "/$target_triple/release/" || true)
copy_unique_artifact() {
  local crate=$1
  local extension=$2
  local destination=$3
  local sources=()
  while IFS= read -r source; do
    sources+=("$source")
  done < <(grep -E "/lib$crate-[^/]*\.$extension$" <<< "$target_artifacts")
  if [[ ${#sources[@]} -ne 1 ]]; then
    echo "Cargo produced ${#sources[@]} .$extension files for $crate; expected exactly one" >&2
    if [[ ${#sources[@]} -gt 0 ]]; then
      printf '  %s\n' "${sources[@]}" >&2
    fi
    exit 1
  fi
  cp "${sources[0]}" "$destination"
}

# Cargo builds these crates with -Zembed-metadata=no, so each rlib holds only a metadata stub.
# rustc finds a sysroot crate's full metadata in the .rmeta that shares the rlib's file name.
for crate in "${crates[@]}"; do
  for extension in rlib rmeta; do
    copy_unique_artifact "$crate" "$extension" "$output_dir/lib${crate}_${crate}.$extension"
  done
done
