// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Positive fixtures for workerd-legacy-event-dispatch: each case must produce
// exactly one diagnostic; legacy-event-dispatch-test.sh asserts the exact total.

namespace workerd::jsg {

template <typename T>
class Ref {
 public:
  explicit Ref(T* ptr): ptr(ptr) {}

 private:
  T* ptr;
};

class Lock {
 public:
  template <typename T, typename... Params>
  Ref<T> alloc(Params&&... params) {
    return Ref<T>(new T(static_cast<Params&&>(params)...));
  }
};

template <typename T, typename... Params>
Ref<T> alloc(Params&&... params) {
  return Ref<T>(new T(static_cast<Params&&>(params)...));
}

}  // namespace workerd::jsg

namespace workerd::api {

namespace jsg = workerd::jsg;

class Event {
 public:
  explicit Event(int type) {}
};

class ExtendableEvent: public Event {
 public:
  explicit ExtendableEvent(int type): Event(type) {}

  // A member of a subclass that does not move.
  void makeEvent(jsg::Lock& js);
};

class CustomEvent: public Event {
 public:
  explicit CustomEvent(int type): Event(type) {}
};

class MessageEvent: public Event {
 public:
  explicit MessageEvent(int type): Event(type) {}

  // A member of another moving event class.
  static jsg::Ref<CustomEvent> makeCustom(jsg::Lock& js);
};

class CloseEvent: public Event {
 public:
  explicit CloseEvent(int code): Event(0) {}
};

class EventTarget {
 public:
  struct DispatchResult {
    bool result;
  };
  DispatchResult dispatchEventImpl(jsg::Lock& js, jsg::Ref<Event> event) {
    return {true};
  }
  unsigned long getHandlerCount(const char* type) const {
    return 0;
  }
  int getHandlerNames() const {
    return 0;
  }
  void removeAllHandlers() {}
  void enableWarningOnSpecialEvents() {}
};

class GlobalScope: public EventTarget {
 public:
  bool hasScheduledListeners();
};

// Case P1: dispatchEventImpl() in a free function.
void positiveDispatch(jsg::Lock& js, EventTarget& target, jsg::Ref<Event> event) {
  target.dispatchEventImpl(js, event);
}

// Case P2: getHandlerCount() through the implicit `this` of a subclass member.
bool GlobalScope::hasScheduledListeners() {
  return getHandlerCount("scheduled") != 0;
}

// Case P3: getHandlerNames().
int positiveNames(EventTarget& target) {
  return target.getHandlerNames();
}

// Case P4: removeAllHandlers().
void positiveRemove(EventTarget& target) {
  target.removeAllHandlers();
}

// Case P5: enableWarningOnSpecialEvents().
void positiveWarning(EventTarget& target) {
  target.enableWarningOnSpecialEvents();
}

// Case P6: a lambda in a function that is not part of the bridge.
void positiveLambda(jsg::Lock& js, EventTarget& target, jsg::Ref<Event> event) {
  auto fire = [&]() { target.dispatchEventImpl(js, event); };
  fire();
}

// Case P7: js.alloc<MessageEvent>() in a free function.
jsg::Ref<MessageEvent> positiveMessage(jsg::Lock& js) {
  return js.alloc<MessageEvent>(1);
}

// Case P8: js.alloc<Event>() in a member of a subclass that does not move.
void ExtendableEvent::makeEvent(jsg::Lock& js) {
  js.alloc<Event>(2);
}

// Case P9: the free function jsg::alloc<CloseEvent>().
jsg::Ref<CloseEvent> positiveClose() {
  return jsg::alloc<CloseEvent>(1000);
}

// Case P10: one moving event class allocating another.
jsg::Ref<CustomEvent> MessageEvent::makeCustom(jsg::Lock& js) {
  return js.alloc<CustomEvent>(3);
}

}  // namespace workerd::api
