// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Negative fixtures for jsg-stable-visit: none may produce a diagnostic.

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
  bool isSet();

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(resolver);
  }
};

// N1: an unconditional visit.
struct VisitsAlways {
  jsg::Value value;

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(value);
  }
};

// N2: KJ_IF_SOME on the member that holds the handle.
struct VisitsMaybe {
  kj::Maybe<jsg::Value> maybeValue;

  void visitForGc(jsg::GcVisitor& visitor) {
    KJ_IF_SOME(v, maybeValue) {
      visitor.visit(v);
    }
  }
};

// N3: KJ_SWITCH_ONEOF on the member that holds the handle.
struct VisitsOneOf {
  struct Open {
    jsg::Value value;
  };
  kj::OneOf<int, Open> state;

  void visitForGc(jsg::GcVisitor& visitor) {
    KJ_SWITCH_ONEOF(state) {
      KJ_CASE_ONEOF(open, Open) {
        visitor.visit(open.value);
      }
    }
  }
};

// N4: a condition on the visited member's own state.
struct VisitsUnderOwnState {
  Request request;

  void visitForGc(jsg::GcVisitor& visitor) {
    if (request.isSet()) visitor.visit(request);
  }
};

// N5: a range-for over the member.
struct VisitsElements {
  kj::Vector<jsg::Value> values;

  void visitForGc(jsg::GcVisitor& visitor) {
    for (auto& v: values) {
      visitor.visit(v);
    }
  }
};

// N6: a constant condition.
struct VisitsUnderConstant {
  jsg::Value value;

  void visitForGc(jsg::GcVisitor& visitor) {
    if constexpr (true) {
      visitor.visit(value);
    }
    if (true) visitor.visit(value);
  }
};

// N7: a suppressed site.
struct Suppressed {
  bool open = true;
  jsg::Value value;

  void visitForGc(jsg::GcVisitor& visitor) {
    // The holder makes `value` strong before it clears `open`.
    if (open) visitor.visit(value);  // NOLINT(jsg-stable-visit)
  }
};

// N8: a conditional visit of a parameter, not a member.
void visitsParameter(jsg::GcVisitor& visitor, jsg::Value& value, bool flag) {
  if (flag) visitor.visit(value);
}

// N9: a condition that names the member among others. The check takes naming the member as
// depending on it, so `open` going false here is not caught.
struct VisitsUnderCombined {
  bool open = true;
  kj::Maybe<int> limit;
  Request request;

  void visitForGc(jsg::GcVisitor& visitor) {
    if (request.isSet() && open) {
      visitor.visit(request);
    }
  }
};

// N10: a condition on an autogate, which does not change while the process runs.
struct VisitsUnderAutogate {
  jsg::Value value;

  void visitForGc(jsg::GcVisitor& visitor) {
    if (workerd::util::Autogate::isEnabled(workerd::util::AutogateKey::SOME_GATE)) {
      visitor.visit(value);
    }
  }
};

// N11: a condition on a helper that reads an autogate.
struct VisitsUnderAutogateHelper {
  jsg::Value value;

  static bool visitsValue() {
    return workerd::util::Autogate::isEnabled(workerd::util::AutogateKey::SOME_GATE);
  }

  void visitForGc(jsg::GcVisitor& visitor) {
    if (!visitsValue()) return;
    visitor.visit(value);
  }
};

// N12: a helper in a class template that reads an autogate in only some instantiations.
template <typename T>
struct TemplateVisitsUnderAutogateHelper {
  jsg::Value value;

  static bool visitsValue() {
    if constexpr (sizeof(T) == 1) {
      return workerd::util::Autogate::isEnabled(workerd::util::AutogateKey::SOME_GATE);
    } else {
      return false;
    }
  }

  void visitForGc(jsg::GcVisitor& visitor) {
    if (visitsValue()) visitor.visit(value);
  }
};
template struct TemplateVisitsUnderAutogateHelper<char>;
template struct TemplateVisitsUnderAutogateHelper<int>;

// N13: an early return in a lambda, and a break that only leaves an inner loop.
struct ExitsThatDoNotGuard {
  bool closed = false;
  kj::Vector<int> items;
  jsg::Value value;

  void visitForGc(jsg::GcVisitor& visitor) {
    auto check = [&]() {
      if (closed) return;
    };
    for (auto& item: items) {
      if (closed) break;
    }
    visitor.visit(value);
  }
};

// N14: an early return on the visited member's own state.
struct ReturnsEarlyOnOwnState {
  kj::Maybe<jsg::Value> maybeValue;

  void visitForGc(jsg::GcVisitor& visitor) {
    KJ_IF_SOME(v, maybeValue) {
      visitor.visit(v);
      return;
    }
    visitor.visit(maybeValue);
  }
};

// N15: a negated autogate combined with another autogate.
struct VisitsUnderAutogates {
  jsg::Value value;

  void visitForGc(jsg::GcVisitor& visitor) {
    if (!workerd::util::Autogate::isEnabled(workerd::util::AutogateKey::SOME_GATE) ||
        workerd::util::Autogate::isEnabled(workerd::util::AutogateKey::SOME_GATE)) {
      visitor.visit(value);
    }
  }
};

// N16: a static helper that reads an autogate named by a constant argument.
struct VisitsUnderGateArgument {
  jsg::Value value;

  static bool gated(workerd::util::AutogateKey key) {
    return workerd::util::Autogate::isEnabled(key);
  }

  void visitForGc(jsg::GcVisitor& visitor) {
    if (gated(workerd::util::AutogateKey::SOME_GATE)) visitor.visit(value);
  }
};
