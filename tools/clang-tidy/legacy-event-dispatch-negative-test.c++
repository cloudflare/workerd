// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Negative fixtures for workerd-legacy-event-dispatch: none of these may
// produce a diagnostic.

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

}  // namespace workerd::jsg

namespace workerd::api {

namespace jsg = workerd::jsg;

class Event {
 public:
  explicit Event(int type) {}

  // An event class's JavaScript constructor allocates it.
  static jsg::Ref<Event> constructor(jsg::Lock& js) {
    return js.alloc<Event>(0);
  }
};

class MessageEvent: public Event {
 public:
  explicit MessageEvent(int type): Event(type) {}

  static jsg::Ref<MessageEvent> constructor(jsg::Lock& js);
};

// A subclass that does not move to the bootstrap.
class FetchEvent: public Event {
 public:
  explicit FetchEvent(int type): Event(type) {}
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
  void removeAllHandlers() {}

  // EventTarget's own members use its implementation.
  bool dispatchEvent(jsg::Lock& js, jsg::Ref<Event> event) {
    return dispatchEventImpl(js, event).result;
  }
};

class JsEvent {
 public:
  static jsg::Ref<Event> createTrusted(jsg::Lock& js);
  static jsg::Ref<MessageEvent> createMessageEvent(jsg::Lock& js);
};

class JsEventTarget {
 public:
  explicit JsEventTarget(EventTarget& target): target(target) {}

  EventTarget::DispatchResult dispatch(jsg::Lock& js, jsg::Ref<Event> event);
  unsigned long getListenerCount();
  void removeAllListeners();

 private:
  EventTarget& target;
};

// The bridge's members, out of line.
EventTarget::DispatchResult JsEventTarget::dispatch(jsg::Lock& js, jsg::Ref<Event> event) {
  return target.dispatchEventImpl(js, event);
}

unsigned long JsEventTarget::getListenerCount() {
  return target.getHandlerCount("queue");
}

void JsEventTarget::removeAllListeners() {
  // A lambda inside a bridge member.
  auto clear = [this]() { target.removeAllHandlers(); };
  clear();
}

jsg::Ref<Event> JsEvent::createTrusted(jsg::Lock& js) {
  return js.alloc<Event>(1);
}

jsg::Ref<MessageEvent> JsEvent::createMessageEvent(jsg::Lock& js) {
  return js.alloc<MessageEvent>(2);
}

jsg::Ref<MessageEvent> MessageEvent::constructor(jsg::Lock& js) {
  return js.alloc<MessageEvent>(3);
}

// A class that does not move, allocated anywhere.
jsg::Ref<FetchEvent> makeFetchEvent(jsg::Lock& js) {
  return js.alloc<FetchEvent>(4);
}

// A method of the same name on an unrelated class.
class Unrelated {
 public:
  void removeAllHandlers() {}
};

void unrelatedCall(Unrelated& other) {
  other.removeAllHandlers();
}

// A suppressed site.
void suppressed(jsg::Lock& js, EventTarget& target) {
  target.removeAllHandlers();  // NOLINT(workerd-legacy-event-dispatch)
  js.alloc<Event>(5);          // NOLINT(workerd-legacy-event-dispatch)
}

}  // namespace workerd::api
