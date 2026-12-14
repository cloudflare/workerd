#!/usr/bin/env bash
set -euo pipefail
export LC_ALL=C

# Inspect what the loader resolves, including dependencies of other shared libraries.
os=$(uname -s)
case "$os" in
  Linux|FreeBSD)
    libraries=$(ldd "$1")
    # Bazel may encode the repository and target in the SONAME, e.g.
    # libexternal_Sboringssl+_Slibcrypto_Uinternal.so.
    invalid='=> not found|(^|[/[:space:]])lib((crypto|ssl)|[^/[:space:]]*(boringssl|openssl)[^/[:space:]]*)\.so([.[:space:]]|$)'
    ;;
  Darwin)
    trace=$(DYLD_PRINT_LIBRARIES=1 "$1" --version 2>&1)
    # dyld prints each mapped image as "dyld[pid]: <UUID> /path", including workerd itself.
    images=$(sed -nE 's/^dyld\[[0-9]+\]: <[[:xdigit:]-]+> (\/.*)$/\1/p' <<< "$trace")
    if ! grep -Fxq '/usr/lib/libSystem.B.dylib' <<< "$images"; then
      echo "dyld did not list the libraries loaded by $1" >&2
      exit 1
    fi
    invalid='(^|[/[:space:]_])lib((crypto|ssl)(\.[[:digit:]]+)*|[^/[:space:]]*(boringssl|openssl)[^/[:space:]]*)\.dylib([[:space:]]|$)'

    # Only these SSL install names in Apple's system directory may occur transitively.
    libraries=$(sed -E '/^\/usr\/lib\/lib(boringssl|(crypto|ssl)(\.[0-9]+)+)\.dylib$/d' <<< "$images")
    ;;
  MSYS*|MINGW*|CYGWIN*)
    # MSYS2 ldd uses the Windows loader to enumerate the DLLs mapped at startup.
    libraries=$(ldd "$1")
    if ! grep -Fqi 'ntdll.dll' <<< "$libraries"; then
      echo "ldd did not list the DLLs loaded by $1" >&2
      exit 1
    fi
    invalid='not found|(^|[\\/[:space:]_])((lib|cyg|msys-)?(crypto|ssl|boringssl)([-.][[:alnum:]_-]+)*|libeay32|ssleay32)\.dll([[:space:]]|$)'
    ;;
  *) echo "Unsupported runtime loader: $os" >&2; exit 1 ;;
esac

if [[ -z "$libraries" ]]; then
  echo "No loader output for $1" >&2
  exit 1
fi
if matches=$(grep -Ei "$invalid" <<< "$libraries"); then
  echo "Incomplete dependency tree or shared SSL library in $1:" >&2
  echo "$matches" >&2
  if [[ $os == Darwin ]]; then
    # dyld prints the chain from the executable to the named library.
    while IFS= read -r match; do
      DYLD_PRINT_LINKS_WITH="${match##*/}" "$1" --version >&2
    done <<< "$matches"
  fi
  exit 1
fi

if [[ $os == Darwin ]]; then
  # The Apple frameworks used by workerd load Apple's own SSL libraries. Inspect the
  # executable and every non-system image so a direct link to those same paths also fails.
  check_macos_links() {
    local deps matches
    deps=$(otool -L "$1")
    if matches=$(grep -Ei "$invalid" <<< "$deps"); then
      echo "$1 links an SSL dylib directly:" >&2
      echo "$matches" >&2
      exit 1
    fi
  }
  check_macos_links "$1"
  while IFS= read -r image; do
    case "$image" in /usr/lib/*|/System/Library/*) continue ;; esac
    if [[ ! "$image" -ef "$1" ]]; then
      check_macos_links "$image"
    fi
  done <<< "$images"
fi
