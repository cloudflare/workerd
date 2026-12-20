// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Fixture for split-checks-test.sh: one finding for each of four checks, and one suppressed
// finding.

namespace std {

template <typename T>
T&& move(T& value) noexcept;

}  // namespace std

struct Movable {
  Movable();
  Movable(Movable&&);

  int value;
};

void consume(Movable movable);

int useAfterMove() {
  Movable movable;
  consume(std::move(movable));
  return movable.value;  // bugprone-use-after-move
}

int* zeroAsNullPointer() {
  return 0;  // modernize-use-nullptr
}

int* suppressedFinding() {
  return 0;  // NOLINT(modernize-use-nullptr)
}

template <typename T>
struct Alias {
  using Type = typename T::Type;  // readability-redundant-typename
};

struct HalfInitialized {
  HalfInitialized(): first(0) {}  // clang-analyzer-optin.cplusplus.UninitializedObject

  int first;
  int second;
};

int halfInitialized() {
  HalfInitialized half;
  return half.first;
}
