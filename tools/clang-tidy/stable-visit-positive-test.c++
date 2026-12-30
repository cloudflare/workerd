// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Positive fixtures for jsg-stable-visit: each case must produce exactly one diagnostic;
// stable-visit-test.sh asserts the exact total.

namespace kj {

template <typename T>
T&& mv(T& value) {
  return static_cast<T&&>(value);
}

template <typename T>
class Own {
 public:
  T& operator*() const {
    return *ptr;
  }
  T* operator->() const {
    return ptr;
  }
  T* get() const {
    return ptr;
  }

 private:
  T* ptr;
};

template <typename T>
class Rc {
 public:
  T& operator*() const {
    return *ptr;
  }
  T* operator->() const {
    return ptr;
  }

 private:
  T* ptr;
};

template <typename T>
class Maybe {
 public:
  T& orDefault(T& fallback);
};

template <typename T>
class Maybe<T&> {};

namespace _ {

template <typename T>
class NullableValue {
 public:
  explicit operator bool() const {
    return true;
  }
  T& operator*() {
    return *ptr;
  }

 private:
  T* ptr;
};

template <typename T>
NullableValue<T> readMaybe(Maybe<T>&& maybe);
template <typename T>
T* readMaybe(Maybe<T>& maybe);
template <typename T>
T* readMaybe(Maybe<T&>&& maybe);
template <typename T>
T* readMaybe(Maybe<T&>& maybe);

[[noreturn]] void fail();

}  // namespace _

template <typename T>
struct DecayImpl {
  using Type = T;
};
template <typename T>
struct DecayImpl<T&> {
  using Type = T;
};
template <typename T>
using Decay = typename DecayImpl<T>::Type;

template <typename... T>
class OneOf {
 public:
  OneOf* _switchSubject() {
    return this;
  }
  int which() const {
    return 0;
  }
  template <typename U>
  static constexpr int tagFor() {
    return 0;
  }
  template <typename U>
  U& get();
  template <typename U>
  Maybe<U&> tryGet();

 private:
  alignas(T...) char storage[16];
};

template <typename T>
class Vector {
 public:
  T* begin();
  T* end();
  Vector releaseAsArray();
};

template <typename K, typename V>
class HashMap {};

}  // namespace kj

// As KJ defines them for clang.
#define KJ_SWITCH_ONEOF(value)                                                                     \
  switch (auto _kj_switch_subject = (value)._switchSubject(); _kj_switch_subject->which())
#define KJ_CASE_ONEOF(name, ...)                                                                   \
  break;                                                                                           \
  case ::kj::Decay<decltype(*_kj_switch_subject)>::template tagFor<__VA_ARGS__>():                 \
    for (auto &name = _kj_switch_subject->template get<__VA_ARGS__>(), *_kj_switch_done = &name;   \
         _kj_switch_done; _kj_switch_done = nullptr)
#define KJ_IF_SOME(name, exp)                                                                      \
  if (auto _##name = ::kj::_::readMaybe(exp))                                                      \
    if (auto& name = *_##name; false) {                                                            \
    } else
#define KJ_REQUIRE_NONNULL(exp)                                                                    \
  (*({                                                                                             \
    auto _kj_result = ::kj::_::readMaybe(exp);                                                     \
    if (!_kj_result) ::kj::_::fail();                                                              \
    ::kj::mv(_kj_result);                                                                          \
  }))

namespace std {

template <typename T, typename U = T>
T exchange(T& obj, U&& newValue) {
  return static_cast<T&&>(obj);
}

template <typename T>
void swap(T& a, T& b) {}

template <typename K, typename V>
class unordered_map {
 public:
  void swap(unordered_map& other) {}
};

}  // namespace std

namespace workerd {

template <typename T, int N>
class RingBuffer {};

namespace util {

enum class AutogateKey { SOME_GATE };

class Autogate {
 public:
  static bool isEnabled(AutogateKey key);
};

}  // namespace util

namespace jsg {

class Data {};

template <typename T>
class V8Ref: private Data {};

template <typename T>
class Ref {};

template <typename T>
class JsRef {};

class Value: public V8Ref<int> {};

class GcVisitor {
 public:
  template <typename... Args>
  void visit(Args&... args) {}
  template <typename T>
  void visitAll(T& collection) {}
};

template <typename T>
class TracedOwn {
 public:
  TracedOwn(kj::Own<T> inner);
  T* operator->();
  void visitForGc(GcVisitor& visitor);
};

template <typename T>
class IsolateRc {
 public:
  T* operator->();
  T& operator*();
};

template <typename Func>
class VisitableLambda {
 public:
  VisitableLambda(Func&& func): func(kj::mv(func)) {}
  void visitForGc(GcVisitor& visitor) {
    func(visitor);
  }
  Func func;
};

}  // namespace jsg
}  // namespace workerd

namespace jsg = workerd::jsg;

struct Request {
  jsg::Value resolver;

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(resolver);
  }
};

// P1: a visit under a flag.
struct VisitsUnderFlag {
  bool open = true;
  kj::Vector<jsg::Value> pending;

  void visitForGc(jsg::GcVisitor& visitor) {
    if (open) visitor.visit(pending);  // P1
  }
};

// P2: an early return on a flag.
struct ReturnsEarly {
  bool closed = false;
  jsg::Value reader;

  void visitForGc(jsg::GcVisitor& visitor) {
    if (closed) return;
    visitor.visit(reader);  // P2
  }
};

// P3: a visit under KJ_IF_SOME on a different member.
struct VisitsUnderOtherMaybe {
  kj::Maybe<int> controller;
  jsg::Value value;

  void visitForGc(jsg::GcVisitor& visitor) {
    KJ_IF_SOME(c, controller) {
      visitor.visit(value);  // P3
    }
  }
};

// P4: a visit under a switch on a different member.
struct VisitsUnderSwitch {
  int mode = 0;
  jsg::Ref<Request> request;

  void visitForGc(jsg::GcVisitor& visitor) {
    switch (mode) {
      case 1:
        visitor.visit(request);  // P4
        break;
    }
  }
};

// P5: forwarding visitForGc under a method call that names no member.
struct ForwardsUnderMethod {
  Request request;
  bool isOpen();

  void visitForGc(jsg::GcVisitor& visitor) {
    if (isOpen()) request.visitForGc(visitor);  // P5
  }
};

// P6: the condition names another member than the one visited.
struct VisitsUnderOtherField {
  kj::Maybe<int> state;
  jsg::Value first;
  jsg::Value second;

  void visitForGc(jsg::GcVisitor& visitor) {
    KJ_IF_SOME(s, state) {
      visitor.visit(first);  // P6
    }
  }
};

// P7: a visit under a flag in a class template.
template <typename T>
struct TemplateVisitsUnderFlag {
  bool open = true;
  T value;

  void visitForGc(jsg::GcVisitor& visitor) {
    if (open) visitor.visit(value);  // P7
  }
};
template struct TemplateVisitsUnderFlag<jsg::Value>;

// P8: a condition on a helper with a body that reads no autogate.
struct VisitsUnderHelper {
  bool open = true;
  jsg::Value value;

  bool isOpen() {
    return open;
  }

  void visitForGc(jsg::GcVisitor& visitor) {
    if (isOpen()) visitor.visit(value);  // P8
  }
};

// P9: an early return written with KJ_IF_SOME on another member.
struct ReturnsEarlyKjIfSome {
  kj::Maybe<int> errored;
  jsg::Value reader;

  void visitForGc(jsg::GcVisitor& visitor) {
    KJ_IF_SOME(e, errored) {
      return;
    }
    visitor.visit(reader);  // P9
  }
};

// P10: an early return from a KJ_SWITCH_ONEOF case on another member.
struct ReturnsEarlyKjSwitch {
  struct Closed {};
  kj::OneOf<int, Closed> state;
  jsg::Value reader;

  void visitForGc(jsg::GcVisitor& visitor) {
    KJ_SWITCH_ONEOF(state) {
      KJ_CASE_ONEOF(closed, Closed) {
        return;
      }
    }
    visitor.visit(reader);  // P10
  }
};

// P11: an early return nested in two ifs.
struct ReturnsEarlyNested {
  bool closed = false;
  bool ready = false;
  jsg::Value reader;

  void visitForGc(jsg::GcVisitor& visitor) {
    if (closed) {
      if (ready) return;
    }
    visitor.visit(reader);  // P11
  }
};

// P12: an autogate combined with a flag.
struct VisitsUnderAutogateAndFlag {
  bool open = true;
  jsg::Value value;

  void visitForGc(jsg::GcVisitor& visitor) {
    if (workerd::util::Autogate::isEnabled(workerd::util::AutogateKey::SOME_GATE) && open) {
      visitor.visit(value);  // P12
    }
  }
};

// P13: a helper that reads an autogate and a flag.
struct VisitsUnderMixedHelper {
  bool open = true;
  jsg::Value value;

  bool isOpen() {
    return open && workerd::util::Autogate::isEnabled(workerd::util::AutogateKey::SOME_GATE);
  }

  void visitForGc(jsg::GcVisitor& visitor) {
    if (isOpen()) visitor.visit(value);  // P13
  }
};

// P14: a static helper that reads an autogate and a flag passed to it.
struct VisitsUnderGatedArgument {
  bool open = true;
  jsg::Value value;

  static bool gated(bool isOpen) {
    return isOpen && workerd::util::Autogate::isEnabled(workerd::util::AutogateKey::SOME_GATE);
  }

  void visitForGc(jsg::GcVisitor& visitor) {
    if (gated(open)) visitor.visit(value);  // P14
  }
};

// P15: an autogate read with a key held in a member.
struct VisitsUnderMemberKey {
  workerd::util::AutogateKey key = workerd::util::AutogateKey::SOME_GATE;
  jsg::Value value;

  void visitForGc(jsg::GcVisitor& visitor) {
    if (workerd::util::Autogate::isEnabled(key)) visitor.visit(value);  // P15
  }
};

// P16: a static helper that reads an autogate and a mutable static.
struct VisitsUnderStaticFlag {
  static inline bool open = true;
  jsg::Value value;

  static bool gated() {
    return open && workerd::util::Autogate::isEnabled(workerd::util::AutogateKey::SOME_GATE);
  }

  void visitForGc(jsg::GcVisitor& visitor) {
    if (gated()) visitor.visit(value);  // P16
  }
};
