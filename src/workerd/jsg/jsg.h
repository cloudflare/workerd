// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once
// Main public interface to JSG library.
//
// Any files declaring an API to export to JavaScript will need to include this header.

#include "util.h"
#include "wrappable.h"

#include <workerd/jsg/exception.h>
#include <workerd/jsg/macro-meta.h>
#include <workerd/jsg/memory.h>
#include <workerd/util/sentry.h>
#include <workerd/util/strong-bool.h>
#include <workerd/util/thread-scopes.h>

#include <v8-external-memory-accounter.h>
#include <v8-forward.h>
#include <v8-locker.h>
#include <v8-profiler.h>
#include <v8-regexp.h>

#include <capnp/schema-loader.h>
#include <kj/debug.h>
#include <kj/exception.h>
#include <kj/function.h>
#include <kj/one-of.h>
#include <kj/string.h>
#include <kj/time.h>

#include <span>
#include <typeinfo>
#include <utility>

using kj::byte;
using kj::uint;

#if _MSC_VER
using ssize_t = long long;
#endif

namespace workerd::jsg {
// Describes `value` for a log, as kj::str() of a handle does: as V8's ToDetailString() does. Runs
// no JavaScript, and takes no jsg::Lock, for native code that holds none, such as Rust JSG's shims.
// Requires an entered context. Fails, as ToDetailString() does, only if execution is terminating.
v8::MaybeLocal<v8::String> toDetailString(v8::Isolate* isolate, v8::Local<v8::Value> value);

kj::String stringifyHandle(v8::Local<v8::Value> value);
}  // namespace workerd::jsg

namespace v8 {
// Allows v8 handles to be passed to kj::str() as well as KJ_LOG and related macros.
template <workerd::jsg::V8Value T>
kj::String KJ_STRINGIFY(v8::Local<T> value) {
  return workerd::jsg::stringifyHandle(value);
}
}  // namespace v8

namespace workerd::jsg {

// =======================================================================================
// Macros for declaring type glue.

#define JSG_RESOURCE_TYPE(Type, ...)                                                               \
  static constexpr ::workerd::jsg::JsgKind JSG_KIND KJ_UNUSED = ::workerd::jsg::JsgKind::RESOURCE; \
  using jsgSuper = typename Type::jsgThis;                                                         \
  using jsgThis = Type;                                                                            \
  inline kj::StringPtr jsgGetMemoryName() const override {                                         \
    return #Type##_kjc;                                                                            \
  }                                                                                                \
  inline size_t jsgGetMemorySelfSize() const override {                                            \
    return sizeof(Type);                                                                           \
  }                                                                                                \
  inline void jsgGetMemoryInfo(jsg::MemoryTracker& tracker) const override {                       \
    const Type* self = static_cast<const Type*>(this);                                             \
    jsgSuper::jsgGetMemoryInfo(tracker);                                                           \
    ::workerd::jsg::visitSubclassForMemoryInfo<Type>(self, tracker);                               \
  }                                                                                                \
  template <typename>                                                                              \
  friend consteval bool ::workerd::jsg::resourceNeedsGcTracing();                                  \
  template <typename T>                                                                            \
  friend void ::workerd::jsg::visitSubclassForGc(T* obj, ::workerd::jsg::GcVisitor& visitor);      \
  inline void jsgVisitForGc(::workerd::jsg::GcVisitor& visitor) override {                         \
    jsgSuper::jsgVisitForGc(visitor);                                                              \
    ::workerd::jsg::visitSubclassForGc<Type>(this, visitor);                                       \
  }                                                                                                \
  /* Declared only so that JSG can read its parameter type in unevaluated contexts; it is never */ \
  /* defined or called. */                                                                         \
  [[maybe_unused]] static void jsgConfiguration(__VA_ARGS__);                                      \
  /* This declaration is part of JSG's registration protocol but is not instantiated for every */  \
  /* resource type, so retaining it and allowing it to be unused is intentional. */                \
  template <typename Registry, typename Self>                                                      \
  [[maybe_unused]] static void registerMembers(Registry& registry, ##__VA_ARGS__)
// Begins a block nested inside a C++ class to declare how that class should be accessible in
// JavaScript. JSG_RESOURCE_TYPE declares that the class is a "resource type" in KJ parlance.
//
// https://github.com/sandstorm-io/capnproto/blob/master/style-guide.md#value-types-vs-resource-types
//
// In short, this means that the type is normally passed by reference, and that when JavaScript
// code accesses members of the type, it calls back into C++. This differs from value types, which
// are normally deep-copied into JavaScript objects such that C++ is no longer involved.
//
// Example usage:
//
//     class MyApiType: public jsg::Object {
//       // Some type we want to expose to JavaScript.
//     public:
//       static jsg::Ref<MyType> constructor(bool b, kj::String s);
//       // Called when JavaScript invokes `new MyType()`. The name `constructor` is special.
//       // If you do not declare a constructor, then attempts to construct the type from
//       // JavaScript will throw an exception, but you'll still be able to construct it in C++
//       // using the regular C++ constructor(s).
//
//       void foo(int i, kj::String str);
//       double bar();
//       // Methods that can be called from JavaScript.
//
//       kj::StringPtr getBaz();
//       void setBaz(kj::String value);
//       // Methods implementing a property.
//
//       JSG_RESOURCE_TYPE(MyApiType) {
//         JSG_METHOD(foo);
//         JSG_METHOD(bar);
//         JSG_INSTANCE_PROPERTY(baz, getBaz, setBaz);
//       }
//
//     private:
//       void visitForGc(jsg::GcVisitor visitor);
//       // If this type contains any Ref or Value objects, it must implement visitForGc(), and when
//       // this is called, it must call `visitor.visit()` on all handles that it knows about. If
//       // the object doesn't hold any JS handles then it need not implement this. See the
//       // definition of GcVisitor, below, for more information.
//
//       jsg::Value someValue;
//       jsg::Ref<MyOtherApiType> someOtherResourceObject;
//       jsg::V8Ref<v8::Map> someState;
//       // Objects of resource type may be destroyed outside of the isolate lock. Therefore, if you
//       // need to hold a reference to a V8 object in a resource type, you should use one of these
//       // classes / class templates. In particular, holding a raw v8::Global<T> may result in
//       // undefined behavior upon destruction.
//     };
//
// Notice that method parameters and return types are automatically converted between C++ and
// JavaScript. You specify the full set of types that your JavaScript execution environment will
// support when you declare your Isolate (usually in high-level code).
//
// Additionally, the following types are always supported:
// - C++ double, int <-> JS Number
// - C++ kj::Date <-> JS Date in return position, JS Date or millisecond unix epoch as argument
// - C++ kj::String, kj::StringPtr <-> JS String
// - C++ kj::Maybe<T> <-> JS null or T
// - C++ jsg::Optional<T> <-> JS undefined or T
// - C++ jsg::LenientOptional<T> <-> JS undefined or T (treats type errors as JS undefined)
// - C++ kj::OneOf<T, U, ...> <-> JS T or U or ...
// - C++ kj::Array<T> <-> JS Array of T
// - C++ kj::Array<byte> <-> JS ArrayBuffer
// - C++ jsg::Dict<T> <-> JS Object used as a map of strings to values of type T
// - C++ jsg::Function<T(U, V, ...)> <-> JS Function
// - C++ jsg::Promise<T> <-> JS Promise
// - C++ jsg::Ref<T> <-> JavaScript resource type
// - C++ v8::Local<T> <-> JavaScript value
//
// There is also some magic. If the first parameter to a method has type
// `const v8::FunctionCallbackInfo<v8::Value>&`, then it will receive the FunctionCallbackInfo
// as passed from V8. (For property accessors, this should be PropertyCallbackInfo instead.) This
// gives you an escape hatch by which you can directly access the V8 context when needed. In this
// case the second parameter to your method will correspond to the first parameter passed from
// JavaScript.
//
// As another piece of magic, you can add some special types to the end of your parameter list in
// order to receive functionality from the JavaScript environment itself. These parameters will not
// actually correspond to JavaScript parameters, and should always be placed at the end of the
// argument list. They are:
//
// - const jsg::TypeHandler<T>&: Provides callback which can be used to convert between V8 handles
//     and a C++ object of type T, and (for resource types) to allocate objects of type T on the V8
//     heap. The reference is valid only until your method returns.
// - `v8::Isolate*`: Receives the V8 isolate pointer.
//
// In yet more magic, you can add a single configuration parameter to the JSG_RESOURCE_TYPE macro:
//
//     class MyApiType: ... {
//     public:
//       JSG_RESOURCE_TYPE(MyApiType, uint apiVersion) {
//         if (apiVersion > 42) {
//           using namespace newapi;
//           JSG_NESTED_TYPE(Widget);
//         } else {
//           using namespace oldapi;
//           JSG_NESTED_TYPE(Widget);
//         }
//       }
//     };
//
// Populate the configuration parameter by passing it to the JSG isolate's constructor (the type
// declared by JSG_DECLARE_ISOLATE_TYPE in setup.h).
//
// Different resource types may have different configuration types. However, all the configuration
// types must be constructable from a single "meta" configuration type, which is the type of the
// configuration passed to the JSG isolate's constructor.

// Use inside a JSG_RESOURCE_TYPE to declare that the resource type itself can be invoked as
// a function.
#define JSG_CALLABLE(name)                                                                         \
  do {                                                                                             \
    registry.template registerCallable<decltype(&Self::name), &Self::name>();                      \
  } while (false)

// Use inside a JSG_RESOURCE_TYPE block to declare that the given method should be callable from
// JavaScript on instances of the resource type.
#define JSG_METHOD(name)                                                                           \
  do {                                                                                             \
    static const char NAME[] = #name;                                                              \
    registry.template registerMethod<NAME, &Self::name>();                                         \
  } while (false)

// Like JSG_METHOD but allows you to specify a different name to use in JavaScript. This is
// particularly useful when a JavaScript API wants to use a name that is a keyword in C++. For
// example:
//
//     JSG_METHOD_NAMED(delete, delete_);
#define JSG_METHOD_NAMED(name, method)                                                             \
  do {                                                                                             \
    static const char NAME[] = #name;                                                              \
    registry.template registerMethod<NAME, &Self::method>();                                       \
  } while (false)

// Use inside a JSG_RESOURCE_TYPE block to declare that the given method should be callable from
// JavaScript on the resource type's constructor.
#define JSG_STATIC_METHOD(name)                                                                    \
  do {                                                                                             \
    static const char NAME[] = #name;                                                              \
    registry.template registerStaticMethod<NAME, decltype(Self::name), &Self::name>();             \
  } while (false)

// Like JSG_METHOD_NAMED, but for static methods.
#define JSG_STATIC_METHOD_NAMED(name, method)                                                      \
  do {                                                                                             \
    static const char NAME[] = #name;                                                              \
    registry.template registerStaticMethod<NAME, decltype(Self::method), &Self::method>();         \
  } while (false)

// Use inside a JSG_RESOURCE_TYPE block to make objects of this type iterable. Pass in the name of
// a method returning an object satisfying the requirements of a JavaScript iterator. Note that this
// will NOT automatically register the method for you -- you still need to use JSG_METHOD{,_NAMED}
// if you plan to expose the method to JavaScript. For example:
//
//     struct Iterable {
//       static Iterable constructor();
//       Iterator entries();
//       JSG_RESOURCE_TYPE {
//         JSG_ITERABLE(entries);
//       }
//     };
//
// will allow a resource type to be iterated over, but not its entries() function to be called.
//
//     for (let x of new Iterable()) { /* ... */ }            // GOOD
//     for (let x of new Iterable().entries()) { /* ... */ }  // BAD!
//
// To enable the latter case, you would need to use JSG_METHOD(entries), and make Iterator itself
// iterable.
#define JSG_ITERABLE(method)                                                                       \
  do {                                                                                             \
    static const char NAME[] = #method;                                                            \
    registry.template registerIterable<NAME, decltype(&Self::method), &Self::method>();            \
  } while (false)

// Use inside a JSG_RESOURCE_TYPE block to make objects of this type async iterable. Pass in the
// name of a method returning a kj::Promise for an object satisfying the requirements of a
// JavaScript iterator.
#define JSG_ASYNC_ITERABLE(method)                                                                 \
  do {                                                                                             \
    static const char NAME[] = #method;                                                            \
    registry.template registerAsyncIterable<NAME, decltype(&Self::method), &Self::method>();       \
  } while (false)

// JSG_DISPOSE and JSG_ASYNC_DISPOSE are used to make an object compatible with the
// JavaScript using and await using keywords (respectively). These allow variables to
// be defined in such a way that they will have their disposer functions automatically
// called when the variable goes out of scope, for instance:
//
// class Foo { [Symbol.dispose]() { console.log('...'); }}
// { using foo = new Foo(); }
//
// When the containing block exits, the [Symbol.dispose] function will be called on
// the object, allowing cleanup actions to be performed.
//
// There are a number of guidelines that should be followed when implementing
// disposer methods:
//
// 1. Always prefer Symbol.dispose over Symbol.asyncDispose, avoid defining both.
// 2. Always assume that if the resource needs to be disposed, it's being disposed
//    in an exception case. Clean disposal should always be explicit.
// 3. At least for the time being, the exception will not be available to the
//    disposer, so it will not be able to propagate the error
// 4. Always implement disposal as an idempotent operation and remember that
//    users can call the disposer methods directly as many times as they want.
// 5. Remember that errors thrown from within the disposer will mask the original
//    error using a SupressedError.
#define JSG_DISPOSE(method)                                                                        \
  do {                                                                                             \
    static const char NAME[] = #method;                                                            \
    registry.template registerDispose<NAME, decltype(&Self::method), &Self::method>();             \
  } while (false)
#define JSG_ASYNC_DISPOSE(method)                                                                  \
  do {                                                                                             \
    static const char NAME[] = #method;                                                            \
    registry.template registerAsyncDispose<NAME, decltype(&Self::method), &Self::method>();        \
  } while (false)

// Use inside a JSG_RESOURCE_TYPE block to declare a property on this object that should be
// accessible to JavaScript. `name` is the JavaScript member name, while `getter` and `setter` are
// the names of C++ methods that get and set this property.
//
// WARNING: This is usually not what you want. Usually you want JSG_PROTOTYPE_PROPERTY instead.
// Note that V8 implements instance properties by modifying the instance immediately after
// construction, which is inefficient and can break some optimizations. For example, once a lazy
// instance property has been read, or the object has been modified some other way, it can't be
// collected during minor GCs, only major GCs.
// Prototype properties are on the prototype, so have no runtime overhead until they are used.
#define JSG_INSTANCE_PROPERTY(name, getter, setter)                                                \
  do {                                                                                             \
    static const char NAME[] = #name;                                                              \
    registry.template registerInstanceProperty<NAME, decltype(&Self::getter), &Self::getter,       \
        decltype(&Self::setter), &Self::setter>();                                                 \
  } while (false)

// Use inside a JSG_RESOURCE_TYPE block to declare a property on this object's prototype that
// should be accessible to JavaScript. `name` is the JavaScript member name, while `getter` and
// `setter` are the names of C++ methods that get and set this property.
//
// The key difference between JSG_INSTANCE_PROPERTY and JSG_PROTOTYPE_PROPERTY is in exactly how
// the getters and setters are attached to created JavaScript object. Specifically,
// JSG_INSTANCE_PROPERTY is similar to:
//
//   class Foo1 {
//     constructor() {
//       Object.defineProperty(this, 'bar', {
//         get() { /* ... */ },
//         set(v) { /* ... */ },
//       });
//     }
//   }
//
// Whereas JSG_PROTOTYPE_PROPERTY is equivalent to:
//
//   class Foo2 {
//     get bar() { /* ... */ }
//     set bar(v) { /* ... */ }
//   }
//
// The difference here is important because, in the former case, the properties are
// defined directly on *instances* of Foo1 as own properties, while in latter case,
// the properties are defined on the prototype of all Foo2 instances. In the former
// case, using JSG_INSTANCE_PROPERTY, the properties are directly enumerable on all instances
// of Foo1 such that calling Object.keys(new Foo1()) returns ['bar']. However, calling
// Object.keys(new Foo2()) will return an empty array [] as prototype properties are
// not directly enumerable.
//
// However, that's not the only critical difference. Because instance properties take
// precedence over prototype properties, Foo1 is not properly subclassable. If I did:
//
//   class MyFoo1 extends Foo1 {
//     get bar() { /** .. **/ }
//   }
//
//   const myFoo1 = new MyFoo1();
//   console.log(myFoo1.bar);
//
// The getter specified in the constructor of Foo1 would be called rather than the
// getter defined in the MyFoo1 class, which is not what a user would expect!
// This means that any resource type that uses JSG_INSTANCE_PROPERTY to attach properties
// will not be properly subclassable. To allow subclasses to work correctly, use
// JSG_PROTOTYPE_PROPERTY instead.
#define JSG_PROTOTYPE_PROPERTY(name, getter, setter)                                               \
  do {                                                                                             \
    static const char NAME[] = #name;                                                              \
    registry.template registerPrototypeProperty<NAME, decltype(&Self::getter), &Self::getter,      \
        decltype(&Self::setter), &Self::setter>();                                                 \
  } while (false)

// Like JSG_INSTANCE_PROPERTY but creates a property that will throw an exception if
// JavaScript tries to assign to it.
#define JSG_READONLY_INSTANCE_PROPERTY(name, getter)                                               \
  do {                                                                                             \
    static const char NAME[] = #name;                                                              \
    registry.template registerReadonlyInstanceProperty<NAME, decltype(&Self::getter),              \
        &Self::getter>();                                                                          \
  } while (false)

// Like JSG_PROTOTYPE_PROPERTY but creates a property that will throw an exception if JavaScript
// tries to assign to it.
#define JSG_READONLY_PROTOTYPE_PROPERTY(name, getter)                                              \
  do {                                                                                             \
    static const char NAME[] = #name;                                                              \
    registry.template registerReadonlyPrototypeProperty<NAME, decltype(&Self::getter),             \
        &Self::getter>();                                                                          \
  } while (false)

// A lazy property will call the getter the first time the property is access but will then
// replace the property definition with a normal instance property using the returned value.
// Keep in mind that, as an instance property, these lazily set properties cannot be overridden
// by subclasses. They are set directly on the instance object itself when it is created.
#define JSG_LAZY_INSTANCE_PROPERTY(name, getter)                                                   \
  do {                                                                                             \
    static const char NAME[] = #name;                                                              \
    registry.template registerLazyInstanceProperty<NAME, decltype(&Self::getter), &Self::getter,   \
        false>();                                                                                  \
  } while (false)

#define JSG_LAZY_READONLY_INSTANCE_PROPERTY(name, getter)                                          \
  do {                                                                                             \
    static const char NAME[] = #name;                                                              \
    registry.template registerLazyInstanceProperty<NAME, decltype(&Self::getter), &Self::getter,   \
        true>();                                                                                   \
  } while (false)

// Use inside a JSG_RESOURCE_TYPE block to declare a property that should be shown when calling
// `node:util`'s `inspect()` function on values of this type. These properties will be shown when
// `console.log()`ing too, and should be used to expose internal state useful for debugging.
// `name` is the name of the property (displayed in square brackets), while `getter` is the name of
// the C++ method that gets this property's value.
#define JSG_INSPECT_PROPERTY(name, getter)                                                         \
  do {                                                                                             \
    static const char NAME[] = #name;                                                              \
    registry.template registerInspectProperty<NAME, decltype(&Self::getter), &Self::getter>();     \
  } while (false)

// Use inside a JSG_RESOURCE_TYPE to expose a static property on the JavaScript constructor.
// The property will be read-only and will call the specified static function when accessed.
// The function should take no parameters or take jsg::Lock& as the first parameter.
// Example:
//   static int getVersion() { return 42; }
//   JSG_RESOURCE_TYPE(MyClass) {
//     JSG_STATIC_READONLY_PROPERTY(getVersion);  // Exposes as MyClass.getVersion
//   }
#define JSG_STATIC_READONLY_PROPERTY(name)                                                         \
  do {                                                                                             \
    static const char NAME[] = #name;                                                              \
    registry.template registerStaticProperty<NAME, decltype(Self::name), &Self::name>();           \
  } while (false)

// Use inside a JSG_RESOURCE_TYPE to expose a static property with a different name than the
// underlying C++ function. The property will be read-only and will call the specified static
// getter function when accessed. The getter can optionally take jsg::Lock& as the first parameter.
// Example:
//   static kj::Array<kj::String> getSupportedTypes() { ... }
//   JSG_RESOURCE_TYPE(MyClass) {
//     JSG_STATIC_READONLY_PROPERTY_NAMED(supportedTypes, getSupportedTypes);  // MyClass.supportedTypes
//   }
#define JSG_STATIC_READONLY_PROPERTY_NAMED(name, getter)                                           \
  do {                                                                                             \
    static const char NAME[] = #name;                                                              \
    registry.template registerStaticProperty<NAME, decltype(Self::getter), &Self::getter>();       \
  } while (false)

// Use inside a JSG_RESOURCE_TYPE to create a static constant member on the constructor and
// prototype of this object. Only primitive data types (booleans, strings, numbers) are allowed.
// Unlike the JSG_INSTANCE_PROPERTY and JSG_READONLY_PROPERTY macros, this does not use a getter
// -- it expects a static constexpr member of a primitive type available in the class by the same
// name. For example:
//
//     struct Interface {
//       static Interface constructor()
//       static constexpr int FOO_BAR = 123;
//       JSG_RESOURCE_TYPE {
//         JSG_STATIC_CONSTANT(FOO_BAR);
//       }
//     };
//
// will allow all of the following JS expressions to hold true:
//
//     Interface.FOO_BAR                              === 123
//     Interface.prototype.FOO_BAR                    === 123
//     new Interface().FOO_BAR                        === 123
//     Object.getPrototypeOf(new Interface()).FOO_BAR === 123
//
// This is useful to implement constant interface members as specified in Web IDL:
//   https://heycam.github.io/webidl/#idl-constants
//
// TODO(someday): This should probably also support the null JS value.
#define JSG_STATIC_CONSTANT(name)                                                                  \
  do {                                                                                             \
    static const char NAME[] = #name;                                                              \
    registry.template registerStaticConstant<NAME, decltype(Self::name)>(Self::name);              \
  } while (false)

// This works the same as JSG_STATIC_CONSTANT but allows us to provide an alias to an arbitrary c++
// constant instead. For example:
//     struct Interface {
//       static Interface constructor()
//       JSG_RESOURCE_TYPE {
//         JSG_STATIC_CONSTANT_NAMED(FOO_BAR, SOME_SYSTEM_CONSTANT);
//       }
//     };
#define JSG_STATIC_CONSTANT_NAMED(name, constant)                                                  \
  do {                                                                                             \
    static const char NAME[] = #name;                                                              \
    registry.template registerStaticConstant<NAME, decltype(constant)>(constant);                  \
  } while (false)

// Use inside a JSG_RESOURCE_TYPE block to attach a V8-private marker to every instance.
// The key is v8::Private::ForApi with the stringified `name`, and its value is true.
// The marker is not inherited or visible to JavaScript property reflection:
//
//     class Foo: public jsg::Object {
//      public:
//       JSG_RESOURCE_TYPE(Foo) {
//         JSG_PRIVATE_SYMBOL(kUniqueSymbol);
//       }
//     };
//
// C++ reads it with JsObject::getPrivate(js, "kUniqueSymbol"); bootstrap code reads
// object[nativeOps('util').getPrivateSymbol("kUniqueSymbol")]. Both resolve the same
// isolate-local key.
// Ordinary JavaScript symbols, including API-registry symbols, do not address this slot.
#define JSG_PRIVATE_SYMBOL(name)                                                                   \
  do {                                                                                             \
    static const char NAME[] = #name;                                                              \
    registry.template registerPrivateSymbol<NAME>();                                               \
  } while (false)

// Whether `Registry`, which a JSG_RESOURCE_TYPE block registers its members with, builds the type's
// RTTI (jsg/rtti.h) rather than its V8 templates. A block whose members depend on process state,
// such as an autogate, can test it to keep the RTTI, and so the TypeScript types generated from it,
// the same either way.
template <typename Registry>
concept RttiRegistry = Registry::IS_RTTI_REGISTRY;

// Use inside a JSG_RESOURCE_TYPE block to declare that this type inherits from another type,
// which must also have a JSG_RESOURCE_TYPE block. This type must singly, non-virtually inherit
// from the specified type. (Multiple inheritance and virtual inheritance will not work since we
// rely on the pointer to the superclass and the subclass having the same numeric value.)
#define JSG_INHERIT(Type)                                                                          \
  static_assert(kj::canConvert<Self&, Type&>(), #Type " is not a superclass of this");             \
  registry.template registerInherit<Type>()

// Use inside a JSG_RESOURCE_TYPE block to declare that this type inherits from an intrinsic
// prototype. This is primarily useful to inherit from v8::kErrorPrototype, like DOMException, and
// v8::kIteratorPrototype.
#define JSG_INHERIT_INTRINSIC(intrinsic)                                                           \
  do {                                                                                             \
    static const char NAME[] = #intrinsic;                                                         \
    registry.template registerInheritIntrinsic<NAME>(intrinsic);                                   \
  } while (false)

// An isDetected() operation which detects if the expression t.getTemplate(isolate, &u) is available
// for instances `t`, `u` of types T and U.
template <typename T, typename U>
using HasGetTemplateOverload = decltype(kj::instance<T&>().getTemplate(
    static_cast<v8::Isolate*>(nullptr), static_cast<U*>(nullptr)));

// Use inside a JSG_RESOURCE_TYPE block to declare that the given type should be visible as a
// static member of this type. Typically, your "global" type would use several of these
// declarations to make other types appear in the global scope. It is not necessary for the types
// to be nested in C++.
#define JSG_NESTED_TYPE(Type)                                                                      \
  do {                                                                                             \
    /* Note that `Type` may be incomplete here, we should be OK with that. */                      \
    static const char NAME[] = #Type;                                                              \
    registry.template registerNestedType<Type, NAME>();                                            \
  } while (false)

#define JSG_NESTED_TYPE_NAMED(Type, Name)                                                          \
  do {                                                                                             \
    /* Note that `Type` may be incomplete here, we should be OK with that. */                      \
    static const char NAME[] = #Name;                                                              \
    registry.template registerNestedType<Type, NAME>();                                            \
  } while (false)

// Adds reflection to a resource type. See PropertyReflection<T> for usage.
#define JSG_REFLECTION(...)                                                                        \
  static constexpr bool jsgHasReflection = true;                                                   \
  template <typename TypeWrapper>                                                                  \
  void jsgInitReflection(TypeWrapper& wrapper) {                                                   \
    jsgSuper::jsgInitReflection(wrapper);                                                          \
    wrapper.initReflection(this, __VA_ARGS__);                                                     \
  }

// Declares the type serializable. See jsg::Serializer for usage.
#define JSG_SERIALIZABLE(TAG, ...)                                                                 \
  static constexpr auto jsgSerializeLevel = jsgSuper::jsgSerializeLevel + 1;                       \
  static constexpr auto jsgSerializeTag = TAG;                                                     \
  static constexpr decltype(jsgSerializeTag) jsgSerializeOldTags[] = {__VA_ARGS__};                \
  static constexpr auto jsgSerializeOneway = false

// Like JSG_SERIALIZABLE(), but the type has only a serialize() method and no deserialize(). It
// is expected that the specified tag actually belongs to some other type, so a serialization
// round trip will have the effect of replacing this type with that other type.
//
// Used e.g. for JsRpcTarget, which becomes JsRpcStub after serialization.
#define JSG_ONEWAY_SERIALIZABLE(TAG)                                                               \
  static constexpr auto jsgSerializeLevel = jsgSuper::jsgSerializeLevel + 1;                       \
  static constexpr auto jsgSerializeTag = TAG;                                                     \
  static constexpr decltype(jsgSerializeTag) jsgSerializeOldTags[] = {};                           \
  static constexpr auto jsgSerializeOneway = true

// Declares a wildcard property getter. If a property is requested that isn't already present on
// the object or its prototypes, the wildcard property getter will be given a chance to return the
// property.
//
// WARNING: Be very careful about the property named "then". If it exists and is a function, V8
//   will treat your type as a custom thenable, i.e. as a kind of Promise, which means among other
//   things that any time a Promise would resolve to it, it will try to chain with it. You should
//   probably return kj::none when "then" is requested.
//
// Example:
//
//   struct MyType {
//     // Get the value of the named dynamic property. Returns none if the property doesn't exist.
//     // `SomeType` can be any type that JSG is able to convert to JavaScript.
//     kj::Maybe<SomeType> getWildcard(jsg::Lock& js, kj::StringPtr name);
//
//     JSG_RESOURCE_TYPE(MyType) {
//       JSG_WILDCARD_PROPERTY(getWildcard);
//     }
//   };
#define JSG_WILDCARD_PROPERTY(method)                                                              \
  do {                                                                                             \
    registry.template registerWildcardProperty<Self, decltype(&Self::method), &Self::method>();    \
  } while (false)

// Use inside a JSG_RESOURCE_TYPE block to declare that this type should be considered a "root" for
// the purposes of automatically generating TypeScript definitions. All "root" types and their
// recursively referenced types (e.g. method parameter/return types, property types, inherits, etc)
// will be included in the generated TypeScript. See the `## TypeScript` section of the JSG README.md
// for more details.
#define JSG_TS_ROOT() registry.registerTypeScriptRoot()

// Use inside a JSG_RESOURCE_TYPE block to customise the generated TypeScript definition for this type.
// This macro accepts a single override parameter containing a partial TypeScript statement definition.
// Varargs are accepted so that overrides can contain `,` outside of balanced brackets. See the
// `## TypeScript` section of the JSG README.md for many more details and examples.
//
// The varargs are stringified directly with `#__VA_ARGS__` to capture the user's source verbatim;
// see the comment on `JSG_STRING_LITERAL` in macro-meta.h for why a forwarding helper would be
// wrong here. The other `JSG_*_TS_OVERRIDE` and `JSG_*_TS_DEFINE` macros below follow the same
// pattern for the same reason.
#define JSG_TS_OVERRIDE(...)                                                                       \
  do {                                                                                             \
    static const char OVERRIDE[] = #__VA_ARGS__;                                                   \
    registry.template registerTypeScriptOverride<OVERRIDE>();                                      \
  } while (false)

// Use inside a JSG_RESOURCE_TYPE block to insert additional TypeScript definitions next to the generated
// TypeScript definition for this type. This macro accepts a single define parameter containing one or
// more TypeScript definitions (e.g. interfaces, classes, type aliases, consts, ...). Varargs are accepted
// so that defines can contain `,` outside of balanced brackets. See the `## TypeScript`section of the JSG
// README.md for more details.
#define JSG_TS_DEFINE(...)                                                                         \
  do {                                                                                             \
    static const char DEFINE[] = #__VA_ARGS__;                                                     \
    registry.template registerTypeScriptDefine<DEFINE>();                                          \
  } while (false)

// Like JSG_TS_DEFINE, but accepts a string literal (e.g. a raw string R"(...)") instead of bare tokens.
// This avoids the preprocessor parsing the TypeScript content as C++ tokens, which is necessary when the
// TypeScript definition contains C++20 keywords like `module` that Clang rejects inside macro arguments.
#define JSG_TS_DEFINE_LITERAL(jsg_string_literal)                                                  \
  do {                                                                                             \
    static const char DEFINE[] = jsg_string_literal;                                               \
    registry.template registerTypeScriptDefine<DEFINE>();                                          \
  } while (false)

// Like JSG_TS_ROOT but for use with JSG_STRUCT. Should be placed adjacent to the JSG_STRUCT declaration,
// inside the same `struct` definition. See the `## TypeScript` section of the JSG README.md for more
// details.
#define JSG_STRUCT_TS_ROOT() static constexpr bool _JSG_STRUCT_TS_ROOT_DO_NOT_USE_DIRECTLY = true

// Like JSG_TS_OVERRIDE but for use with JSG_STRUCT. Should be placed adjacent to the JSG_STRUCT
// declaration, inside the same `struct` definition. See the `## TypeScript` section of the JSG README.md
// for many more details and examples.
#define JSG_STRUCT_TS_OVERRIDE(...)                                                                \
  static constexpr char _JSG_STRUCT_TS_OVERRIDE_DO_NOT_USE_DIRECTLY[] = #__VA_ARGS__

// Like JSG_STRUCT_TS_OVERRIDE, however it enables dynamic selection of TS_OVERRIDE.
// Should be placed adjacent to the JSG_STRUCT declaration, inside the same struct definition.
#define JSG_STRUCT_TS_OVERRIDE_DYNAMIC(...)                                                        \
  /* Declared only for its parameter type; see JSG_RESOURCE_TYPE. */                               \
  [[maybe_unused]] static void jsgConfiguration(__VA_ARGS__);                                      \
  template <typename Registry>                                                                     \
  static void registerTypeScriptDynamicOverride(Registry& registry, ##__VA_ARGS__)

// Like JSG_TS_DEFINE but for use with JSG_STRUCT. Should be placed adjacent to the JSG_STRUCT
// declaration, inside the same `struct` definition. See the `## TypeScript`section of the JSG README.md
// for more details.
#define JSG_STRUCT_TS_DEFINE(...)                                                                  \
  static constexpr char _JSG_STRUCT_TS_DEFINE_DO_NOT_USE_DIRECTLY[] = #__VA_ARGS__

// true when T has _JSG_STRUCT_TS_ROOT_DO_NOT_USE_DIRECTLY field generated by JSG_STRUCT_TS_ROOT
template <typename T>
concept HasStructTypeScriptRoot = requires { T::_JSG_STRUCT_TS_ROOT_DO_NOT_USE_DIRECTLY; };

// true when T has _JSG_STRUCT_TS_OVERRIDE_DO_NOT_USE_DIRECTLY field generated by JSG_STRUCT_TS_OVERRIDE
template <typename T>
concept HasStructTypeScriptOverride = requires { T::_JSG_STRUCT_TS_OVERRIDE_DO_NOT_USE_DIRECTLY; };

// true when T has _JSG_STRUCT_TS_DEFINE_DO_NOT_USE_DIRECTLY field generated by JSG_STRUCT_TS_DEFINE
template <typename T>
concept HasStructTypeScriptDefine = requires { T::_JSG_STRUCT_TS_DEFINE_DO_NOT_USE_DIRECTLY; };

// Nest this inside a simple struct declaration in order to support translating it to/from a
// JavaScript object / Web IDL dictionary.
//
//   struct MyStruct {
//     double foo;
//     kj::String bar;
//     kj::String $public;
//
//     JSG_STRUCT(foo, bar, $public);
//   };
//
// All of the types which are supported as method parameter / return types are also supported as
// struct field types.
//
// Note that if you use `jsg::Optional<T>` as a field type, then the field will not be present at
// all in JavaScript when the optional is null in C++ (as opposed to the field being present but
// assigned the value `undefined`).
//
// Note that if a `validate` function is provided, then it will be called after the struct is
// unwrapped from v8. This would be an appropriate time to throw an error.
// Signature: void validate(jsg::Lock& js);
// Example:
// struct ValidatingFoo {
//  kj::String abc;
//  void validate(jsg::Lock& js) {
//    JSG_REQUIRE(abc.size() != 0, TypeError, "Field 'abc' had no length in 'ValidatingFoo'.");
//  }
//  JSG_STRUCT(abc);
// };
//
// In this example the validate method would throw a `TypeError` if the size of the `abc` field was zero.
//
// Fields with a starting '$' will have that dollar sign prefix stripped in the JS binding. A
// motivating example to enact that change was WebCrypto which has a field in a dictionary called
// "public". '$' was chosen as a token we can use because it's a character for a C++ identifier. If
// the Javascript field needs to contain '$' for some reason (which they probably shouldn't since
// identifiers starting with $ are rare in JS land, especially for things the runtime would be
// exporting), then you should be able to use '$$' as the identifier prefix in C++ since only the
// first '$' gets stripped.
#define JSG_STRUCT(...)                                                                            \
  static constexpr ::workerd::jsg::JsgKind JSG_KIND KJ_UNUSED = ::workerd::jsg::JsgKind::STRUCT;   \
  static constexpr char JSG_FOR_EACH(JSG_STRUCT_FIELD_NAME, , __VA_ARGS__);                        \
  static constexpr ::kj::StringPtr _JSG_STRUCT_FIELD_NAMES_DO_NOT_USE_DIRECTLY[] KJ_UNUSED = {     \
    JSG_FOR_EACH(JSG_STRUCT_FIELD_EXPORTED_NAME, , __VA_ARGS__)};                                  \
  template <typename Self>                                                                         \
  using _JSG_STRUCT_FIELDS_DO_NOT_USE_DIRECTLY =                                                   \
      ::workerd::jsg::StructFields<JSG_FOR_EACH(JSG_STRUCT_FIELD, , __VA_ARGS__)>;                 \
  /* These functions form JSG's registration protocol but are not instantiated for every */        \
  /* struct/configuration combination, so retaining them and allowing them to be unused is */      \
  /* intentional. */                                                                               \
  template <typename Registry, typename Self, typename Config>                                     \
  [[maybe_unused]] static void registerMembersInternal(Registry& registry, Config arg) {           \
    JSG_FOR_EACH(JSG_STRUCT_REGISTER_MEMBER, , __VA_ARGS__);                                       \
    if constexpr (::workerd::jsg::HasStructTypeScriptRoot<Self>) {                                 \
      registry.registerTypeScriptRoot();                                                           \
    }                                                                                              \
    if constexpr (requires(jsg::GetConfiguration<Self> arg) {                                      \
                    registerTypeScriptDynamicOverride<Registry>(registry, arg);                    \
                  }) {                                                                             \
      registerTypeScriptDynamicOverride<Registry>(registry, arg);                                  \
    } else if constexpr (::workerd::jsg::HasStructTypeScriptOverride<Self>) {                      \
      registry.template registerTypeScriptOverride<                                                \
          Self::_JSG_STRUCT_TS_OVERRIDE_DO_NOT_USE_DIRECTLY>();                                    \
    }                                                                                              \
    if constexpr (::workerd::jsg::HasStructTypeScriptDefine<Self>) {                               \
      registry                                                                                     \
          .template registerTypeScriptDefine<Self::_JSG_STRUCT_TS_DEFINE_DO_NOT_USE_DIRECTLY>();   \
    }                                                                                              \
  }                                                                                                \
  template <typename Registry, typename Self>                                                      \
  [[maybe_unused]] static void registerMembers(Registry& registry)                                 \
    requires(!jsg::HasConfiguration<Self>)                                                         \
  {                                                                                                \
    registerMembersInternal<Registry, Self, void*>(registry, nullptr);                             \
  }                                                                                                \
  template <typename Registry, typename Self>                                                      \
  [[maybe_unused]] static void registerMembers(                                                    \
      Registry& registry, jsg::GetConfiguration<Self> arg)                                         \
    requires jsg::HasConfiguration<Self>                                                           \
  {                                                                                                \
    registerMembersInternal<Registry, Self, jsg::GetConfiguration<Self>>(registry, arg);           \
  }

template <size_t N>
inline consteval size_t prefixLengthToStrip(const char (&s)[N]) {
  return s[0] == '$' ? 1 : 0;
}

// The name a JSG_STRUCT field is exported to JavaScript under: its C++ name minus the `$` prefix
// that lets a field be named after a JavaScript keyword.
template <size_t N>
inline consteval kj::StringPtr exportedFieldName(const char (&s)[N]) {
  return kj::StringPtr(s + prefixLengthToStrip(s), N - 1 - prefixLengthToStrip(s));
}

// This string may not be what's actually exported to v8. For example, if it starts with a `$`, then
// this value will still contain the `$` even though `_JSG_STRUCT_FIELD_NAMES_DO_NOT_USE_DIRECTLY`
// will have it stripped.
#define JSG_STRUCT_FIELD_NAME(_, name) name##_JSG_NAME_DO_NOT_USE_DIRECTLY[] = #name

// (Internal implementation details for JSG_STRUCT.)
#define JSG_STRUCT_FIELD_EXPORTED_NAME(_, name)                                                    \
  ::workerd::jsg::exportedFieldName(name##_JSG_NAME_DO_NOT_USE_DIRECTLY)

// (Internal implementation details for JSG_STRUCT.)
#define JSG_STRUCT_FIELD(_, name) &Self::name
// (Internal implementation details for JSG_STRUCT.)
#define JSG_STRUCT_REGISTER_MEMBER(_, name)                                                        \
  registry.template registerStructProperty<decltype(::kj::instance<Self>().name), &Self::name>(    \
      name##_JSG_NAME_DO_NOT_USE_DIRECTLY)

// Indexes for adding API data to V8's Isolate object.
enum SetDataIndex {
  // The jsg::IsolateBase for a particular V8 isolate.
  SET_DATA_ISOLATE_BASE,
  // The TypeWrapper object for a particular V8 isolate.
  SET_DATA_TYPE_WRAPPER,
  // The lock associated with the V8 isolate.
  SET_DATA_LOCK,
  // The Worker::Isolate associated with the V8 isolate.
  SET_DATA_ISOLATE,
  // The address of the base of the 4Gbyte compressed pointer area.
  // If we are using the sandbox it's also the base of the sandbox.
  SET_DATA_CAGE_BASE,
  // Used by JSG<->Rust integration.
  SET_DATA_RUST_REALM,
  // The number of slots workerd uses in the API data for Isolate objects.
  SET_DATA_SLOTS_IN_USE,
};

// Refcounted holder of a weak (non-owning) back-reference to a v8::Isolate. The reference is
// nulled out via detach() just before the isolate is destroyed, so that objects which may outlive
// the isolate can cheaply and safely observe whether it is still alive via isIsolateAlive(),
// without dereferencing a dangling pointer.
class IsolateLiveness: public kj::AtomicRefcounted {
 public:
  IsolateLiveness(v8::Isolate* isolate): isolate(isolate) {}

  // Returns the isolate if it is still alive, or nullptr if it has been torn down (detach()ed).
  // The returned pointer is only safe to dereference while the isolate cannot be concurrently
  // destroyed -- e.g. while holding (or about to take) the isolate lock.
  v8::Isolate* tryGetIsolate() const {
    return isolate.load(std::memory_order_relaxed);
  }

  // Returns true if the isolate is still alive (detach() has not been called).
  bool isIsolateAlive() const {
    return tryGetIsolate() != nullptr;
  }

  // Disconnects from the isolate (called just before destroying the isolate).
  void detach() const {
    isolate.store(nullptr, std::memory_order_relaxed);
  }

 protected:
  // Mutable so that it can be set null when the isolate is destroyed.
  mutable std::atomic<v8::Isolate*> isolate;
  static_assert(std::atomic<v8::Isolate*>::is_always_lock_free);
};

// =======================================================================================
// Special types
//
// These types can be used in C++ to represent various JavaScript idioms / Web IDL types.

class Lock;
WD_STRONG_BOOL(RequireEsm);

// Whether loading a module may drain the microtask queue to settle the module's top-level await.
// Draining is only safe with no JavaScript on the stack, so only the evaluation of a Worker's main
// module passes YES. With import defer, nothing else drains: V8 evaluates a deferred module when
// its namespace is first read, so any JavaScript caller may be inside a module evaluation we didn't
// start. Only the new module registry reads it.
WD_STRONG_BOOL(SettleTopLevelAwait);

template <typename T>
class WeakV8Ref;

// Arbitrary V8 data, wrapped for storage from C++. You can't do much with it, so instead you
// should probably use V8Ref<T>, a version of this that's strongly typed.
//
// When storing a Value inside a C++ object that is itself exported back to JavaScript, make sure
// to implement GC visitation -- see GcVisitor, below.
//
// It is safe to destroy a strong jsg::Data object outside of the isolate lock. In this case,
// the underlying V8 handles will be added to a queue, to be destroyed the next time a thread
// locks the isolate. This means their destruction is non-deterministic, but that is true of V8
// objects anyway, due to the GC. Weak jsg::Data (i.e., those which are reachable by V8's GC,
// see GcVisitor below) must still be destroyed under the isolate lock to guard against concurrent
// modification with the GC.
//
// Move construction and move assignment of strong jsg::Data is well-defined even without
// holding the isolate lock. That is, it is safe to move Values unless you have implemented GC
// visitation for them. Moving jsg::Data which are reachable via GC visitation is undefined
// behavior outside of an isolate lock.
class Data {
 public:
  Data(decltype(nullptr)) {}
  ~Data() noexcept(false) {
    destroy();
  }
  Data(Data&& other) noexcept
      : isolateLiveness(kj::mv(other.isolateLiveness)),
        handle(kj::mv(other.handle)) {
    KJ_IF_SOME(t, other.tracedHandle) {
      moveFromTraced(other, t);
    }
  }
  Data& operator=(Data&& other) {
    if (this != &other) {
      destroy();
      isolateLiveness = kj::mv(other.isolateLiveness);
      handle = kj::mv(other.handle);
      KJ_IF_SOME(t, other.tracedHandle) {
        moveFromTraced(other, t);
      }
    }
    assertInvariant();
    other.assertInvariant();
    return *this;
  }
  KJ_DISALLOW_COPY(Data);

  Data(v8::Isolate* isolate, v8::Local<v8::Data> handle)
      : isolateLiveness(getIsolateLiveness(isolate)),
        handle(isolate, handle) {}

  // Get the raw underlying v8 handle.
  v8::Local<v8::Data> getHandle(v8::Isolate* isolate) const {
    return handle.Get(isolate);
  }

  // Get the raw underlying v8 handle.
  JSG_NO_JS v8::Local<v8::Data> getHandle(Lock& js) const;

  Data addRef(v8::Isolate* isolate) {
    return Data(isolate, getHandle(isolate));
  }
  JSG_NO_JS Data addRef(Lock& js);

  // Call fn with the underlying v8::Global<v8::Data> handle.
  // Also resets tracedHandle, which V8 would otherwise report as an unserialized eternal handle
  // during snapshot creation (TracedReferences are stored alongside eternal handles internally).
  template <typename Fn>
  void visitHandle(Fn&& fn) {
    fn(handle);
    tracedHandle = kj::none;
  }

  inline bool operator==(const Data& other) const {
    return handle == other.handle;
  }
  inline bool operator==(const v8::Local<v8::Data>& other) const {
    return handle == other;
  }

 private:
  // Liveness handle for the isolate the handles below are associated with. Null exactly when this
  // Data is empty. Reading the isolate through this (rather than caching a raw v8::Isolate*) lets
  // destroy() detect when the isolate has already been torn down: a strong jsg::Data may outlive
  // its isolate, e.g. an error JsRef held by a WebSocket whose request is cleaned up after the
  // isolate is gone. Without this, destroy() would call v8::Locker::IsLocked() on a freed isolate.
  kj::Arc<const IsolateLiveness> isolateLiveness;

  // The isolate the handles below are associated with, or nullptr if this Data is empty or the
  // isolate has already been torn down.
  v8::Isolate* getIsolate() const {
    return isolateLiveness == nullptr ? nullptr : isolateLiveness->tryGetIsolate();
  }

  // Handle to the value which will be marked strong if any untraced C++ references exist, weak
  // otherwise.
  v8::Global<v8::Data> handle;

  // When `handle` is weak, `tracedHandle` is a copy of it used to integrate with V8 GC tracing.
  // When `handle` is strong, we null out `tracedHandle`, because we don't need it, and it is
  // illegal to hold onto a traced handle without actually marking it during each trace.
  kj::Maybe<v8::TracedReference<v8::Data>> tracedHandle;

  friend class GcVisitor;

  void destroy();

  // Debugging helpers.

  // Assert that only empty values are associated with null isolates.
  //
  // Note that we use IASSERT (which is only enabled in debug) here because this function is
  // intended to be invoked from the move ctor and assignment operator. We expect them to be
  // invoked a lot and want them to be as optimizable as possible.
  void assertInvariant() {
    KJ_IASSERT(isolateLiveness != nullptr || handle.IsEmpty());
  }

  // Implement move constructor when the source of the move has previously been visited for
  // garbage collection.
  void moveFromTraced(Data& other, v8::TracedReference<v8::Data>& otherTracedRef) noexcept;

  // Makes `handle` strong again and forgets `tracedHandle` without resetting it. A GC that did
  // not trace this Data may have freed the traced handle (and, if nothing else kept the value
  // alive, emptied `handle`), so the traced handle must not be touched. A GC frees a traced
  // handle that nothing traced, so forgetting a live one leaks nothing.
  void dropTracedHandle() {
    if (tracedHandle != kj::none) {
      if (!handle.IsEmpty()) {
        handle.ClearWeak<void>();
      }
      tracedHandle = kj::none;
    }
  }

  // Stationary heap box for WeakV8Ref's phantom weak handle. Calling SetWeak() makes V8 store the
  // raw C++ address of `handle`'s slot and write nullptr to it during GC, so the v8::Global itself
  // must never move or be read outside the isolate lock. Moving or deferring destruction of a
  // WeakV8Ref transfers only the kj::Own<WeakGlobalSlot>.
  struct WeakGlobalSlot {
    kj::Arc<const IsolateLiveness> isolateLiveness;
    v8::Global<v8::Data> handle;

    WeakGlobalSlot(v8::Isolate* isolate,
        kj::Arc<const IsolateLiveness> isolateLiveness,
        v8::Local<v8::Data> value)
        : isolateLiveness(kj::mv(isolateLiveness)),
          handle(isolate, value) {
      handle.SetWeak();
    }
    ~WeakGlobalSlot() {
      if (!isolateLiveness->isIsolateAlive()) {
        // The isolate has already been torn down; abandon the slot rather than Reset()ing into
        // freed GlobalHandles storage.
        handle.Clear();
      }
    }
    KJ_DISALLOW_COPY_AND_MOVE(WeakGlobalSlot);
  };

  // Defers destruction of a strong v8::Global handle to the next time the isolate is locked.
  static void deferGlobalDestruction(v8::Isolate* isolate, v8::Global<v8::Data> handle);

  // Looks up the IsolateLiveness handle for the given isolate. Captured at construction so that
  // destroy() can tell whether the isolate is still alive. Used by Data and WeakV8Ref.
  static kj::Arc<const IsolateLiveness> getIsolateLiveness(v8::Isolate* isolate);

  template <typename>
  friend class WeakV8Ref;

  friend class MemoryTracker;
};

namespace _ {
JSG_NO_JS kj::Arc<const IsolateLiveness> getIsolateLiveness(Lock& js);
// Drops `ref` at once if this thread holds the lock of the isolate `liveness` refers to, or if
// that isolate is gone, and otherwise queues it to be dropped the next time a thread takes the
// lock.
void releaseUnderIsolateLock(const IsolateLiveness& liveness, kj::Own<void> ref);
}  // namespace _

// A kj::Rc<T> whose reference count changes only under the isolate lock, for an object that
// JavaScript heap objects share among themselves.
//
// A JSG resource is destroyed on whichever thread holds the isolate lock at the time, which need
// not be the thread of the IoContext it was made in. A plain kj::Rc that a resource holds is
// therefore safe only if every reference to the same object is taken and dropped under that
// lock, and nothing checks that: a reference captured into a KJ continuation and dropped without
// the lock races with the resource's. IsolateRc makes the rule part of the type. Taking a
// reference requires a jsg::Lock, and a reference dropped without the lock is released the next
// time a thread takes it, as the handles of a jsg::Data are.
//
// Reading the object requires no lock. If its state needs the lock, its methods should take a
// jsg::Lock&. Objects that I/O code also holds are shared through kj::Arc or an IoOwn instead.
//
// As with a jsg::Data, a reference must not be dropped without the lock while the isolate is
// being torn down, since its deferred destruction queue is closed then. After the isolate is
// gone, nothing serializes the count, so the references that outlive it must all be dropped on
// one thread. References held by resources, which teardown destroys under the lock, and by
// IoContexts, which keep the isolate alive, meet both rules.
template <typename T>
class IsolateRc {
 public:
  IsolateRc(decltype(nullptr)) {}
  // Takes over `rc`, which must hold the only references to its object outside other IsolateRcs.
  JSG_NO_JS IsolateRc(Lock& js, kj::Rc<T> rc);
  // Takes over `rc`, which nothing else references, outside of any isolate: for a copy that
  // snapshotClone() makes, say. It binds to an isolate when it is first referenced again.
  static IsolateRc unshared(kj::Rc<T> rc) {
    // kj::Rc exposes its count only for a T derived from kj::Refcounted.
    if constexpr (kj::canConvert<T&, kj::Refcounted&>()) {
      KJ_REQUIRE(rc == nullptr || !rc->isShared(), "IsolateRc::unshared() of a shared object");
    }
    IsolateRc result(nullptr);
    result.rc = kj::mv(rc);
    return result;
  }
  IsolateRc(IsolateRc&& other) noexcept = default;
  IsolateRc& operator=(IsolateRc&& other) {
    if (this != &other) {
      // Released only after taking over `other`, which the old object may own.
      IsolateRc previous(kj::mv(*this));
      isolateLiveness = kj::mv(other.isolateLiveness);
      rc = kj::mv(other.rc);
    }
    return *this;
  }
  KJ_DISALLOW_COPY(IsolateRc);
  ~IsolateRc() noexcept(false) {
    release();
  }

  JSG_NO_JS IsolateRc addRef(Lock& js);
  // A plain reference, for an API that takes a kj::Rc and keeps to the same rule itself, such as
  // the virtual file system's. Prefer passing the IsolateRc, which keeps the rule checked.
  JSG_NO_JS kj::Rc<T> addRefAsRc(Lock& js) {
    return addRef(js).rc.addRef();
  }

  T* operator->() {
    return rc.get();
  }
  const T* operator->() const {
    return rc.get();
  }
  T& operator*() {
    return *rc;
  }
  const T& operator*() const {
    return *rc;
  }
  T* get() {
    return rc.get();
  }
  const T* get() const {
    return rc.get();
  }
  bool operator==(decltype(nullptr)) const {
    return rc == nullptr;
  }

 private:
  // The isolate whose lock guards the count. Null when `rc` is, and for an unshared IsolateRc
  // that hasn't been referenced since.
  kj::Arc<const IsolateLiveness> isolateLiveness;
  kj::Rc<T> rc;

  void release() {
    if (isolateLiveness != nullptr) {
      _::releaseUnderIsolateLock(*isolateLiveness, rc.toOwn());
    }
    rc = nullptr;
    isolateLiveness = nullptr;
  }
};

// Makes a new object shared through an IsolateRc.
template <typename T, typename... Params>
JSG_NO_JS IsolateRc<T> isolateRc(Lock& js, Params&&... params);

// A drop-in replacement for v8::Global<T>. Its big feature is that, like jsg::Data, a
// jsg::V8Ref<T> is safe to destroy outside of the isolate lock.
//
// Generally you should prefer using jsg::Value (for v8::Value) or jsg::Ref<T>. Use a
// jsg::V8Ref<T> when you need the type-safety of holding a handle to a specific V8 type.
template <typename T>
class V8Ref: private Data {
 public:
  V8Ref(decltype(nullptr)): Data(nullptr) {}
  V8Ref(v8::Isolate* isolate, v8::Local<T> handle): Data(isolate, handle) {}
  V8Ref(V8Ref&& other) noexcept: Data(kj::mv(other)) {}
  V8Ref& operator=(V8Ref&& other) {
    Data::operator=(kj::mv(other));
    return *this;
  }
  KJ_DISALLOW_COPY(V8Ref);

  v8::Local<T> getHandle(v8::Isolate* isolate) const {
    if constexpr (std::is_base_of<v8::Value, T>()) {
      // V8 doesn't let us cast directly from v8::Data to subtypes of v8::Value, so we're forced to
      // use this double cast... Ech.
      return Data::getHandle(isolate).template As<v8::Value>().template As<T>();
    } else {
      return Data::getHandle(isolate).template As<T>();
    }
  }
  JSG_NO_JS v8::Local<T> getHandle(jsg::Lock& js) const;

  V8Ref addRef(v8::Isolate* isolate) {
    return V8Ref(isolate, getHandle(isolate));
  }
  JSG_NO_JS V8Ref addRef(jsg::Lock& js);

  inline bool operator==(const V8Ref& other) const {
    return Data::operator==(other);
  }
  inline bool operator==(const v8::Local<T>& other) const {
    return Data::operator==(other);
  }

  template <typename U>
  V8Ref<U> cast(jsg::Lock& js);

  using Data::visitHandle;

  // Create a weak reference to the held V8 value. The weak reference does not prevent the
  // value from being garbage collected and is not traced by GC.
  WeakV8Ref<T> getWeakRef(v8::Isolate* isolate) const {
    return WeakV8Ref<T>(isolate, getHandle(isolate));
  }
  WeakV8Ref<T> getWeakRef(jsg::Lock& js) const;

 private:
  friend class GcVisitor;
  friend class MemoryTracker;
};

using Value = V8Ref<v8::Value>;

// Like V8Ref but also implements `hashCode()`. Useful as a key into a kj::HashTable.
//
// T must v8::Object or a subclass (or anything that implements GetIdentityHash()).
template <typename T>
class HashableV8Ref: public V8Ref<T> {
 public:
  HashableV8Ref(decltype(nullptr)): V8Ref<T>(nullptr), identityHash(0) {}
  HashableV8Ref(v8::Isolate* isolate, v8::Local<T> handle)
      // TODO(perf): It's not clear if V8's `GetIdentityHash()` is intended to return uniform
      //   results as required for KJ hashing, so we pass it to `kj::hashCode()` to further hash
      //   it. This may be unnecessary. Note that there are several other call sites of
      //   `GetIdentityHash()` which do the same -- if we decide we don't need this we should fix
      //   all of them.
      : V8Ref<T>(isolate, handle),
        identityHash(kj::hashCode(handle->GetIdentityHash())) {}
  HashableV8Ref(HashableV8Ref&& other) = default;
  HashableV8Ref& operator=(HashableV8Ref&& other) = default;
  KJ_DISALLOW_COPY(HashableV8Ref);

  HashableV8Ref addRef(v8::Isolate* isolate) {
    return HashableV8Ref(isolate, this->getHandle(isolate), identityHash);
  }
  JSG_NO_JS HashableV8Ref addRef(jsg::Lock& js);

  int hashCode() const {
    return identityHash;
  }

 private:
  int identityHash;

  HashableV8Ref(v8::Isolate* isolate, v8::Local<T> handle, int identityHash)
      : V8Ref<T>(isolate, handle),
        identityHash(identityHash) {}
};

// A weak reference to a V8 value (where T is a v8::Value subtype).
//
// Unlike V8Ref<T>, a WeakV8Ref<T> does NOT prevent the referenced value from being garbage
// collected and is NOT traced by V8's GC. Internally it holds a v8::Global<T> with SetWeak()
// applied, which V8 automatically clears when the target is collected.
//
// Use tryGetHandle() to safely access the value:
//
//     KJ_IF_SOME(local, weakRef.tryGetHandle(js)) {
//       // value is still alive, use local
//     }
//
// Use tryAddRef() to promote to a strong V8Ref<T>:
//
//     KJ_IF_SOME(strong, weakRef.tryAddRef(js.v8Isolate)) {
//       // strong keeps the value alive
//     }
//
// Moving and dropping a WeakV8Ref do not require the isolate lock. Dropping a ref (including
// replacing it by move assignment) must not race isolate teardown. It is safe after teardown
// completes. Reading the target requires the owning isolate's lock.
template <typename T>
class WeakV8Ref final {
 public:
  WeakV8Ref(decltype(nullptr)) {}

  WeakV8Ref(v8::Isolate* isolate, v8::Local<T> handle)
      : slot(kj::heap<Data::WeakGlobalSlot>(isolate, Data::getIsolateLiveness(isolate), handle)) {}

  ~WeakV8Ref() noexcept(false) {
    destroy();
  }

  WeakV8Ref(WeakV8Ref&& other) noexcept = default;

  WeakV8Ref& operator=(WeakV8Ref&& other) {
    if (this != &other) {
      auto tmp = kj::mv(other.slot);
      destroy();
      slot = kj::mv(tmp);
    }
    return *this;
  }
  KJ_DISALLOW_COPY(WeakV8Ref);

  // Check if the referenced value is still alive (not yet garbage collected).
  // Must be called under the isolate lock unless this WeakV8Ref is known to be empty/moved-from.
  bool isAlive() const {
    KJ_IF_SOME(s, slot) {
      return !s->handle.IsEmpty();
    }
    return false;
  }

  // Try to get the handle. Returns kj::none if the value has been garbage collected.
  kj::Maybe<v8::Local<T>> tryGetHandle(v8::Isolate* isolate) const {
    auto& s = KJ_UNWRAP_OR(slot, return kj::none);
    if (s->handle.IsEmpty()) return kj::none;
    if constexpr (std::is_base_of_v<v8::Value, T>) {
      auto local = s->handle.Get(isolate).template As<v8::Value>().template As<T>();
      if (local.IsEmpty()) return kj::none;
      return local;
    } else {
      auto local = s->handle.Get(isolate).template As<T>();
      if (local.IsEmpty()) return kj::none;
      return local;
    }
  }
  kj::Maybe<v8::Local<T>> tryGetHandle(Lock& js) const;

  // Get the handle, throwing kj::Exception if collected.
  v8::Local<T> getHandle(v8::Isolate* isolate) const {
    return KJ_ASSERT_NONNULL(
        tryGetHandle(isolate), "attempt to access collected jsg::WeakV8Ref target");
  }
  JSG_NO_JS v8::Local<T> getHandle(Lock& js) const;

  // Try to promote to a strong V8Ref<T>. Returns kj::none if collected.
  kj::Maybe<V8Ref<T>> tryAddRef(v8::Isolate* isolate) const {
    return tryGetHandle(isolate).map([&](v8::Local<T> local) { return V8Ref<T>(isolate, local); });
  }
  JSG_NO_JS kj::Maybe<V8Ref<T>> tryAddRef(Lock& js) const;

 private:
  kj::Maybe<kj::Own<Data::WeakGlobalSlot>> slot;

  void destroy() {
    KJ_IF_SOME(s, kj::mv(slot)) {
      auto& liveness = *s->isolateLiveness;
      _::releaseUnderIsolateLock(liveness, kj::mv(s));
    }
  }
};

template <V8Value T>
void MemoryTracker::trackField(
    kj::StringPtr edgeName, const V8Ref<T>& value, kj::Maybe<kj::StringPtr> nodeName) {
  trackField(edgeName, value.handle.Get(isolate_), nodeName);
}

// A value of type T, or `undefined`.
//
// In C++, this has the same usage as kj::Maybe<T>. However, a null kj::Maybe<T> corresponds to
// `null` in JavaScript, whereas a null Optional<T> corresponds to `undefined` in JavaScript.
//
// Note: Due to Web IDL's undefined-to-nullable coercion rule, a null Maybe<T> can also unwrap
//   from an `undefined` value explicitly passed to a non-optional nullable.
//
// There are two main use cases for Optional<T>: optional function/method parameters and optional
// JSG_STRUCT members. In both cases, a null value in C++ corresponds to the parameter/field not
// being present at all in JavaScript, or explicitly set to `undefined`.
//
// In Web IDL, function parameters are considered required unless marked `optional`, while
// dictionary (JSG_STRUCT) members are considered optional unless marked `required`. So, if you
// were implementing an API specified in Web IDL like so:
//
//     dictionary Data {
//       double number;
//       required DOMString string;
//     };
//     void foo(optional Data data);
//
// An appropriate representation in C++ would be:
//
//     struct Data {
//       Optional<double> number;
//       kj::String string;
//       JSG_STRUCT(number, string);
//     };
//     void foo(Optional<Data> data);
template <typename T>
class Optional: public kj::Maybe<T> {
 public:
  // Inheriting constructors does not inherit copy/move constructors, so we declare a forwarding
  // constructor instead.
  template <typename... Params>
  Optional(Params&&... params): kj::Maybe<T>(kj::fwd<Params>(params)...) {}
};

//  Identical to Optional, but rather than treating failures to unwrap a JS value to type T as an
//  error, it just results in an unset LenientOptional.
template <typename T>
class LenientOptional: public kj::Maybe<T> {
 public:
  // Inheriting constructors does not inherit copy/move constructors, so we declare a forwarding
  // constructor instead.
  template <typename... Params>
  LenientOptional(Params&&... params): kj::Maybe<T>(kj::fwd<Params>(params)...) {}
};

// Use this type in a JSG_STRUCT to define a special field that will be filled in with a
// reference to the original struct's JavaScript representation. This is useful e.g. if you
// may need to pull additional fields out of the struct.
//
// Another option is to use jsg::Identified<MyStruct>, but sometimes storing the reference
// into a field of the unwrapped struct is more convenient.
class SelfRef: public V8Ref<v8::Object> {
 public:
  using V8Ref::V8Ref;

  // Convert the V8Ref<v8::Object> to a V8Ref<v8::Value>
  inline Value asValue(Lock& js) const;
};

template <typename U>
static constexpr bool isUsableStructField = !kj::isSameType<U, SelfRef>() &&
    !kj::isSameType<U, Unimplemented>() && !kj::isSameType<U, WontImplement>();

// A USVString has the exact same representation as a kj::String, but we guarantee that it meets
// the WHATWG definition of a "scalar value string". Particularly, a USVString will never contain
// invalid surrogate characters. A USVString should be used when implementing a Web API that
// requires this behaviour.
// See <https://infra.spec.whatwg.org/#scalar-value-string>
class USVString: public kj::String {
 public:
  // Inheriting constructors does not inherit copy/move constructors, so we declare a forwarding
  // constructor instead.
  template <typename... Params>
  explicit USVString(Params&&... params): kj::String(kj::fwd<Params>(params)...) {
    KJ_DASSERT(isValidUtf8());
  }

 private:
  // This is a seperate method to avoid including simdutf in the header file.
  bool isValidUtf8() const;
};

// A DOMString has the exact same representation as a kj::String, but may contain WTF-8 encoded
// data like unpaired surrogate characters, that are not strictly valid in UTF-8. A DOMString
// should be used when implementing a Web API that requires this behaviour, or when an explicit
// decision is made to accept potentially invalid strings.
class DOMString: public kj::String {
 public:
  // Inheriting constructors does not inherit copy/move constructors, so we declare a forwarding
  // constructor instead.
  template <typename... Params>
  explicit DOMString(Params&&... params): kj::String(kj::fwd<Params>(params)...) {}
};

// A Dict<V, K> in C++ corresponds to a JavaScript object that is being used as a string -> value
// map, where all the values are of type T.
//
// Note: A Dict<V, K> corresponds to a record<K, V> in the Web IDL language.
template <typename Value, typename Key = kj::String>
struct Dict {
  // TODO(someday): Maybe make this a map and not an array? Current use case doesn't care, though.

  // Field of an object.
  struct Field {
    Key name;
    Value value;

    JSG_MEMORY_INFO(Field) {
      tracker.trackField("name", name);
      tracker.trackField("value", value);
    }
  };

  kj::Array<Field> fields;

  JSG_MEMORY_INFO(Dict) {
    for (const auto& field: fields) {
      tracker.trackField(nullptr, field);
    }
  }
};

template <typename T>
class TypeHandler;

// When used as a function argument type, captures all remaining arguments passed to the method,
// unwrapping them all as type T.
template <typename T>
class Arguments: public kj::Array<T> {
 public:
  Arguments(kj::Array<T>&& value): kj::Array<T>(kj::mv(value)) {}

  using ElementType = T;
};

// Is `T` some specialization of `Arguments<U>`?
template <typename T>
struct IsArguments_ {
  static constexpr bool value = false;
};
template <typename T>
struct IsArguments_<Arguments<T>> {
  static constexpr bool value = true;
};
template <typename T>
consteval bool isArguments() {
  return IsArguments_<T>::value;
}

template <typename T>
consteval bool resourceNeedsGcTracing();
template <typename T>
void visitSubclassForGc(T* obj, GcVisitor& visitor);

// Forward declaration for weak reference types.
template <typename T>
class WeakRef;

// All resource types must inherit from this.
class Object: private Wrappable {
 public:
  using jsgThis = Object;

  // Objects that extend from jsg::Object should never be copied or moved
  // independently of their owning jsg::Ref so we explicitly delete the
  // copy and move constructors and assignment operators to be safe.
  KJ_DISALLOW_COPY_AND_MOVE(Object);

  // Since we explicitly delete the copy and move constructors, we have
  // to explicitly declare the default constructor.
  Object() = default;

  inline Object* jsgTryGetObject() override {
    return this;
  }

  inline void jsgVisitForGc(GcVisitor& visitor) override {}

  // Subclasses should override these to provide appropriate information for
  // the heap snapshot process.
  inline kj::StringPtr jsgGetMemoryName() const override {
    return "Object";
  }
  inline size_t jsgGetMemorySelfSize() const override {
    return sizeof(Object);
  }
  inline void jsgGetMemoryInfo(MemoryTracker& tracker) const override {
    Wrappable::jsgGetMemoryInfo(tracker);
  }
  inline v8::Local<v8::Object> jsgGetMemoryInfoWrapperObject(v8::Isolate* isolate) override {
    return Wrappable::jsgGetMemoryInfoWrapperObject(isolate);
  }
  inline bool jsgGetMemoryInfoIsRootNode() const override {
    return Wrappable::jsgGetMemoryInfoIsRootNode();
  }

  static constexpr bool jsgHasReflection = false;
  template <typename TypeWrapper>
  inline void jsgInitReflection(TypeWrapper& wrapper) {}

  // This is used to detect when a subclass has defined a custom serializer.
  static constexpr uint jsgSerializeLevel = 0;

  // A subclass that sets this declares that any freshly constructed instance is interchangeable
  // with any other. A V8 startup snapshot then records only the wrapper's type tag for each live
  // instance, and a worker started from the snapshot attaches a fresh instance to each restored
  // wrapper, built by the type's constructor (see jsgRecreateForSnapshot()).
  // Types with state override Wrappable::snapshotClone() instead.
  //
  // The constructor runs when a worker starts from the snapshot: under the isolate lock, before
  // the context exists, outside any IoContext. It must not throw. The restore runs inside
  // jsg::Isolate::newContext(), outside the Worker constructor's error handling, so an exception
  // fails the Worker's startup; it does not fall back to starting without a snapshot. Allocating
  // other JSG objects with js.alloc() is fine (it creates a C++ object with no wrapper, as
  // api::Crypto does for its SubtleCrypto); touching the JS heap is not.
  static constexpr bool jsgSnapshotStateless = false;

  // The snapshot recreate function of a stateless type U (jsgSnapshotStateless == true): builds the
  // instance a restored wrapper is attached to. The instance is created with kj::refcounted rather
  // than js.alloc because it must not be held by a jsg::Ref: the restore path requires a strong
  // refcount of zero (see ownAsWrappable()).
  template <typename U>
  static kj::Own<Wrappable> jsgRecreateForSnapshot(Lock& js) {
    // A subclass would inherit the flag and be rebuilt as a fresh instance, losing its own state.
    static_assert(std::is_final_v<U>,
        "a type that sets jsgSnapshotStateless must be final: a subclass inherits the flag");
    if constexpr (requires(Lock& lock) { U(lock); }) {
      return ownAsWrappable(kj::refcounted<U>(js));
    } else {
      return ownAsWrappable(kj::refcounted<U>());
    }
  }

 protected:
  template <typename T>
  WeakRef<T> getWeakRefToThis(Lock& js);

  // Upcasts an instance built for a startup-snapshot restore (by jsgRecreateForSnapshot() or a
  // snapshotClone() override) to the kj::Own<Wrappable> the restore path takes. Wrappable is a
  // private base of Object, so the upcast has to happen in Object.
  //
  // Unlike every other JSG object, such an instance is never held by a jsg::Ref. It comes from
  // kj::refcounted<T>(), so `obj` is its only kj ownership share and its strong (jsg::Ref)
  // refcount is zero; HeapTracer::allocateShimForSnapshotRestore() checks both. The returned
  // share moves whole into the CppgcShim allocated ahead of the context deserialization
  // (CppgcShim::Restoring, wrappable.c++), and HeapTracer::linkRestoredWrapper() turns it into
  // the shim's ordinary CppgcShim::Active ownership, the same share attachWrapper() gives a shim
  // through kj::addRef(). From there the object's life is the usual one: when the wrapper is
  // collected the shim drops its share and the object is destroyed, unless a jsg::Ref obtained by
  // unwrapping keeps it alive.
  template <typename T>
  static kj::Own<Wrappable> ownAsWrappable(kj::Own<T> obj) {
    Wrappable& wrappable = *static_cast<Object*>(obj.get());
    return kj::addRef(wrappable);
  }

  // For a snapshotReferences() override: `obj` as the Wrappable the snapshot knows it by.
  static const Wrappable* snapshotReferenceTo(const Object& obj) {
    return &obj;
  }

  // For a snapshotRelink() override: a restored reference as a Ref<T>, or none when the snapshot
  // carried none or the object is not a T.
  template <typename T>
  static kj::Maybe<Ref<T>> snapshotRelinkedRef(Wrappable* restored) {
    if (restored == nullptr) return kj::none;
    T* obj = dynamic_cast<T*>(static_cast<Object*>(restored));
    if (obj == nullptr) return kj::none;
    return _jsgThis(obj);
  }

 private:
  inline void visitForMemoryInfo(MemoryTracker& tracker) const {}
  inline void visitForGc(GcVisitor& visitor) {}
  template <typename>
  friend consteval bool ::workerd::jsg::resourceNeedsGcTracing();
  template <typename T>
  friend void visitSubclassForGc(T* obj, GcVisitor& visitor);
  template <typename T>
  friend void visitSubclassForMemoryInfo(const T* obj, MemoryTracker& visitor);
  template <typename T>
  friend class Ref;
  friend class kj::Refcounted;
  template <typename T>
  friend kj::Own<T> kj::addRef(T& object);
  template <typename T, typename... Params>
  friend kj::Own<T> kj::refcounted(Params&&... params);
  template <typename T, typename... Params>
  friend kj::Rc<T> kj::rc(Params&&... params);
  template <typename T, typename U>
  friend constexpr bool kj::canConvert();
  friend class GcVisitor;
  template <typename, typename...>
  friend class TypeWrapper;
  template <typename>
  friend class TypeWrapperOps;
  template <typename, typename>
  friend class ResourceWrapper;
  template <typename>
  friend class ObjectWrapper;
  template <typename>
  friend class SelfPropertyReader;
  friend class MemoryTracker;
  template <typename>
  friend class WeakRef;
};

// Declared in wrappable.h; see there for why this check exists.
template <typename T>
T& downcastObject(Object& object) {
  const auto& actualType = typeid(object);
  if (&actualType == &typeid(T) || actualType == typeid(T)) {
    return static_cast<T&>(object);
  }
  T* result = dynamic_cast<T*>(&object);
  if (result == nullptr) {
    reportWrapperTypeMismatch(typeid(T), actualType);
  }
  return *result;
}

// Ref<T> is a reference to a resource type (a type with a JSG_RESOURCE_TYPE block) living on
// the V8 heap.
//
// Use Ref<T> when you want a long-lived reference to such a type. If you only need a reference
// that lasts until your method returns, you can specify the parameter type `T&` instead, which
// is more efficient. Use Ref<T> when you need to keep the reference longer than that.
//
// WARNING: When storing Ref<T> in a C++ object that itself is referenced from the JS heap,
// you must implement GC visitation; see GcVisitor, below.
//
// It is safe to destroy a jsg::Ref<T> object outside of the isolate lock. In this case,
// the underlying V8 handles will be added to a queue, to be destroyed the next time a thread
// locks the isolate. This means their destruction is non-deterministic, but that is true of V8
// objects anyway, due to the GC.
//
// Move construction and move assignment of strong jsg::Ref<T>s is well-defined even without
// holding the isolate lock. That is, it is safe to move Refs unless you have implemented GC
// visitation for them. Moving jsg::Ref<T>s which are reachable via GC visitation is undefined
// behavior outside of an isolate lock.
template <typename T>
class Ref {
 public:
  Ref(decltype(nullptr)): strong(false) {}
  Ref(Ref&& other) noexcept: inner(kj::mv(other.inner)), strong(true) {
    if (other.strong) {
      other.strong = false;
    } else {
      inner->addStrongRef();
    }
  }

  // Upgrade a KJ allocation to a Ref. This is useful if you want to allocate the object outside
  // the isolate lock and then bring it in later. The object must be allocated with
  // kj::refcounted. Once the Ref is constructed, the refcount is protected by the isolate lock
  // going forward; you can no longer add or remove refs outside the lock.
  explicit Ref(kj::Own<T> innerParam): inner(kj::mv(innerParam)), strong(true) {
    inner->addStrongRef();
  }
  template <typename U, typename = kj::EnableIf<kj::canConvert<U&, T&>()>>
  Ref(Ref<U>&& other) noexcept: inner(kj::mv(other.inner)),
                                strong(true) {
    if (other.strong) {
      other.strong = false;
    } else {
      inner->addStrongRef();
    }
  }
  template <typename U>
  Ref& operator=(Ref<U>&& other) {
    destroy();
    inner = kj::mv(other.inner);
    strong = true;
    if (other.strong) {
      other.strong = false;
    } else {
      // Mark this Ref strong only once the add succeeds, so a throw doesn't leave it claiming a
      // reference it never took.
      strong = false;
      inner->addStrongRef();
      strong = true;
    }
    return *this;
  }
  ~Ref() noexcept(false) {
    destroy();
  }
  KJ_DISALLOW_COPY(Ref);

  T& operator*() {
    return *inner;
  }
  T* operator->() {
    return inner.get();
  }
  T* get() {
    return inner.get();
  }

  const T& operator*() const {
    return *inner;
  }
  const T* operator->() const {
    return inner.get();
  }
  const T* get() const {
    return inner.get();
  }

  Ref addRef() & {
    return Ref(kj::addRef(*inner));
  }
  Ref addRef() && = delete;  // would be redundant

  // If the object has a JS wrapper, return it. Note that the JS wrapper is initialized lazily
  // when the object is first passed to JS, so you can't be sure that it exists. To reliably
  // get a handle (creating it on-demand if necessary), use a TypeHandler<Ref<T>>.
  kj::Maybe<v8::Local<v8::Object>> tryGetHandle(v8::Isolate* isolate) {
    return inner->tryGetHandle(isolate);
  }

  kj::Maybe<v8::Local<v8::Object>> tryGetHandle(Lock& js);

  // Attach a JavaScript object which implements the JS interface for this C++ object. Normally,
  // this happens automatically the first time the Ref is passed across the FFI barrier into JS.
  // This method may be useful in order to use a different wrapper type than the one that would
  // be used automatically. This method is also useful when implementing TypeWrapperExtensions.
  //
  // It is an error to attach a wrapper when another wrapper is already attached. Hence,
  // typically this should only be called on a newly-allocated object.
  // `tag` is the per-type CppHeapPointerTag for T, computed by the caller via
  // TypeWrapper::wrappableTag<T>() (the caller has the TypeWrapper and thus the full type list
  // needed to number T; Ref<T> does not). Context globals pass kContextGlobalWrappableTag and
  // IsContextGlobal::YES instead; see Wrappable::attachWrapper().
  void attachWrapper(v8::Isolate* isolate,
      v8::Local<v8::Object> object,
      v8::CppHeapPointerTag tag,
      IsContextGlobal isContextGlobal = IsContextGlobal::NO) {
    inner->Wrappable::attachWrapper(
        isolate, object, resourceNeedsGcTracing<T>(), tag, isContextGlobal);
  }

  // Obtain a weak reference to the referenced object. The weak reference does not keep the
  // object alive and does not participate in GC tracing. It becomes invalid when the underlying
  // Wrappable is destroyed (all Ref<T>s dropped and JS wrapper collected).
  WeakRef<T> getWeakRef(Lock& js) &;
  WeakRef<T> getWeakRef(Lock& js) && = delete;  // Don't weaken an expiring ref

 private:
  kj::Own<T> inner;

  // If this has ever been traced, the parent object from which the trace originated. This is kept
  // for debugging purposes only -- there should only ever be one parent for a particular ref.
  //
  // This field does NOT move when the Ref moves, because it's a property of the specific Ref
  // location.
  kj::Maybe<Wrappable&> parent;

  // True if the ref is currently counted in the target's strong refcount.
  bool strong;

  void destroy() {
    if (auto ptr = inner.get(); ptr != nullptr) {
      inner->maybeDeferDestruction(strong, kj::mv(inner), static_cast<Wrappable*>(ptr));
    }
  }

  template <typename>
  friend class Ref;
  template <typename U, typename... Params>
  friend Ref<U> alloc(Params&&... params);
  friend class Lock;
  template <typename U>
  friend Ref<U> _jsgThis(U* obj);
  template <typename, typename>
  friend class ResourceWrapper;
  template <typename>
  friend class ObjectWrapper;
  friend class GcVisitor;
  template <typename>
  friend class WeakRef;
};

template <MemoryRetainer T>
void MemoryTracker::trackField(
    kj::StringPtr edgeName, const Ref<T>& value, kj::Maybe<kj::StringPtr> nodeName) {
  trackField(edgeName, value.get(), nodeName);
}

template <typename T, typename... Params>
// TODO(js.alloc): When most of the jsg::alloc users are updated we can uncomment
// the deprecation here. When all uses are updated to use js.alloc, we can remove
// this method entirely.
//[[deprecated("Use js.alloc<T>(...) instead")]]
Ref<T> alloc(Params&&... params) {
  return Ref<T>(kj::refcounted<T>(kj::fwd<Params>(params)...));
}

template <typename T>
Ref<T> _jsgThis(T* obj) {
  return Ref<T>(kj::addRef(*obj));
}

#define JSG_THIS (::workerd::jsg::_jsgThis(this))
#define JSG_THIS_WEAK(js) (getWeakRefToThis<std::remove_pointer_t<decltype(this)>>(js))

// A non-owning weak reference to a resource type (a type with a JSG_RESOURCE_TYPE block).
//
// Unlike Ref<T>, a WeakRef<T> does NOT keep the referenced object alive and is NOT traced by
// V8's GC. When the underlying Wrappable is destroyed (all Ref<T>s are dropped and the JS
// wrapper is collected), the WeakRef automatically becomes invalid — no manual invalidation
// is required.
//
// The accessors answer two different questions:
//
// - tryGet() and operator->() answer "is the C++ object still alive?". They require no
//   isolate lock, and the result is valid for pure C++/KJ access ONLY. The target may be
//   *condemned*: its JS wrapper died in a major GC whose deferred cleanup has not yet
//   destroyed the object, in which case its V8-facing state (the wrapper TracedReference,
//   V8Ref/JsRef members, promise resolvers) is already zapped. Taking a Ref, calling
//   getHandle(), dispatching events, or touching any V8 handle through the result can be a
//   use-after-free.
//
// - tryAddRef(js) answers "is the object still usable from JS?". It requires the isolate
//   lock and returns kj::none for condemned objects (see Wrappable::isCondemned()).
//   Any JS-facing work through a WeakRef must go through tryAddRef().
//
// Use operator->() for convenient single-expression access that asserts liveness:
//
//     weakFoo->doPureCppThing();  // throws kj::Exception if dead
//
// Use tryGet() or tryAddRef() when the target might legitimately be dead:
//
//     KJ_IF_SOME(strong, weakFoo.tryAddRef(js)) {
//       strong->doSomething();
//     }
//
// operator*() is deliberately omitted to discourage storing dangling references.
//
// Safe to drop outside of the isolate lock, but requires the isolate lock to
// acquire more references.
template <typename T>
class WeakRef {
 public:
  WeakRef(decltype(nullptr)) {}

  WeakRef(WeakRef&& other) noexcept: impl(kj::mv(other.impl)) {}
  template <typename U>
    requires(kj::canConvert<U&, T&>())
  WeakRef(WeakRef<U>&& other) noexcept {
    KJ_IF_SOME(o, kj::mv(other.impl)) {
      impl = Impl{
        .target = o.target,
        .anchor = kj::mv(o.anchor),
        .isolateLiveness = kj::mv(o.isolateLiveness),
      };
    }
  }
  KJ_DISALLOW_COPY(WeakRef);

  WeakRef& operator=(WeakRef&& other) noexcept {
    if (this != &other) {
      auto otherImpl = kj::mv(other.impl);
      destroy();
      impl = kj::mv(otherImpl);
    }
    return *this;
  }

  template <typename U>
    requires(kj::canConvert<U&, T&>())
  WeakRef& operator=(WeakRef<U>&& other) noexcept {
    auto otherImpl = kj::mv(other.impl);
    destroy();
    KJ_IF_SOME(o, otherImpl) {
      impl = Impl{
        .target = o.target,
        .anchor = kj::mv(o.anchor),
        .isolateLiveness = kj::mv(o.isolateLiveness),
      };
    }
    return *this;
  }

  ~WeakRef() noexcept(false) {
    destroy();
  }

  // Dereference. Asserts if the target has been destroyed.
  // Safe for single-expression use: weakFoo->doSomething()
  //
  // Valid for pure C++/KJ access only — the target may be condemned (see the class comment).
  // Use tryAddRef() for anything that touches V8 state.
  T* operator->() const KJ_LIFETIMEBOUND {
    auto& i = KJ_ASSERT_NONNULL(impl, "attempt to access destroyed jsg::WeakRef target");
    KJ_ASSERT(i.anchor->isAlive(), "attempt to access invalidated jsg::WeakRef target");
    return &i.target;
  }

  // Deliberately omitted: operator*()
  // This prevents: T& ref = *weakRef;  (dangling reference risk)

  // Check if the referenced object is still alive.
  bool isAlive() const {
    KJ_IF_SOME(i, impl) {
      return i.anchor->isAlive();
    }
    return false;
  }

  // Try to get a raw reference. Returns kj::none if the target has been destroyed.
  // Use of tryGet is discouraged because it does return a raw reference that can
  // dangle. Use it only for single-expression access, essentially as a non-asserting
  // version of operator->().
  //
  // Valid for pure C++/KJ access only — the target may be condemned (see the class comment).
  // Use tryAddRef() for anything that touches V8 state.
  kj::Maybe<T&> tryGet() const KJ_LIFETIMEBOUND {
    KJ_IF_SOME(i, impl) {
      if (i.anchor->isAlive()) {
        return i.target;
      }
    }
    return kj::none;
  }

  // Try to promote to a strong Ref<T>. Returns kj::none if the target has been destroyed,
  // or if the target's V8 wrapper died in a major GC whose deferred cleanup has not yet
  // released the target (detected via Wrappable::isCondemned();
  // see the implementation in setup.h). In the latter case the target is condemned and this
  // WeakRef is permanently invalidated.
  JSG_NO_JS kj::Maybe<Ref<T>> tryAddRef(Lock&) const;

  // Create another weak ref to the same target.
  JSG_NO_JS WeakRef addRef(jsg::Lock& js) &;
  WeakRef addRef(jsg::Lock& js) && = delete;  // Redundant, just move.

 private:
  struct Impl {
    T& target;
    kj::Rc<WeakRefAnchor> anchor;
    // Holds the isolate this WeakRef belongs to and, crucially, lets destroy() learn whether that
    // isolate has already been torn down. A WeakRef may outlive its isolate (e.g. a hibernatable
    // WebSocket held by a HibernationManager); after teardown this reports the isolate as gone so
    // destroy() never dereferences a dangling isolate pointer. See destroy() in setup.h.
    kj::Arc<const IsolateLiveness> isolateLiveness;
  };

  kj::Maybe<Impl> impl;

  WeakRef(T& target, kj::Rc<WeakRefAnchor> anchor, kj::Arc<const IsolateLiveness> isolateLiveness)
      : impl(Impl{
          .target = target,
          .anchor = kj::mv(anchor),
          .isolateLiveness = kj::mv(isolateLiveness),
        }) {}

  // Arranges to have the anchor always dropped under isolate lock
  void destroy();

  template <typename>
  friend class WeakRef;
  template <typename>
  friend class Ref;
  friend class Object;
};

// Holds a value of type `T` and allows it to be passed to JavaScript multiple times, resulting
// in exactly the same JavaScript object each time (will compare equal using `===`). You may
// pass `MemoizedIdentity<T>` by reference, e.g. you could define a method of a JSG_RESOURCE_TYPE
// which returns `MemoizedIdentity<T>&`, returning a reference to a member of the object.
//
// Note that you don't need to wrap `jsg::Ref<T>` this way, as it already has the property that
// only one wrapper will be created. `MemoizedIdentity` can wrap any type that is convertible to
// JavaScript, including types that are otherwise pass-by-value.
template <typename T>
class MemoizedIdentity {
 public:
  inline MemoizedIdentity(T value): value(kj::mv(value)) {}

  inline MemoizedIdentity& operator=(T value) {
    this->value = kj::mv(value);
    return *this;
  }

  void visitForGc(GcVisitor& visitor);

  JSG_MEMORY_INFO(MemoizedIdentity) {
    KJ_SWITCH_ONEOF(value) {
      KJ_CASE_ONEOF(val, T) {
        if constexpr (MemoryRetainer<T>) {
          tracker.trackField("value", val);
        } else {
          tracker.trackFieldWithSize("value", sizeof(T));
        }
      }
      KJ_CASE_ONEOF(val, Value) {
        tracker.trackField("value", val);
      }
    }
  }

 private:
  kj::OneOf<T, Value> value;

  friend class MemoizedIdentityWrapper;
  friend class MemoryTracker;
};

// Accept this type from JavaScript when you want to receive an object's identity in addition to
// unwrapping it. This is useful, for example, if you need to be able to recognize when the
// application passes in the same object again later.
//
// `T` must be a type whose JavaScript representation is an Object (including Functions), since
// other types do not have a notion of identity-equality.
template <typename T>
struct Identified {
  // Handle to the original object.
  HashableV8Ref<v8::Object> identity;

  // The object's unwrapped value.
  T unwrapped;

  JSG_MEMORY_INFO(Identified) {
    tracker.trackField("identity", identity);
    if constexpr (MemoryRetainer<T>) {
      tracker.trackField("unwrapped", unwrapped);
    } else {
      tracker.trackFieldWithSize("unwrapped", sizeof(T));
    }
  }
};

// jsg::Function<T> behaves much like kj::Function<T>, but can be passed to/from JS. It works in
// both directions: you can receive a jsg::Function from JavaScript and call it from C++, and you
// can also initialize a jsg::Function from a C++ lambda and pass it back to JavaScript.
//
// Since the function could be backed by JavaScript, when calling it, you must always pass
// `jsg::Lock&` as the first parameter. When implementing a `jsg::Function` using a C++ lambda,
// the lambda should similarly take `jsg::Lock&` as the first parameter. Note that this first
// parameter is not declared in the function's signature. For example, `jsg::Function<int(int)>`
// declares a function that accepts a parameter of type int and returns an int. However, when
// actually calling it, you must still pass `jsg::Lock&`, with the `int` as the second parameter.
// (Of course, from the JavaScript side, the lock parameter is hidden, and the `int` is in fact
// the first parameter.)
//
// jsg::Function can be visited using a GcVisitor. If a jsg::Function is initialized from a
// C++ functor object that happens to have a public method `visitForGc(jsg::GcVisitor&)`, then
// it will arrange for that method to be called during GC tracing.
//
// Note that, obviously, a normal C++ lambda cannot have a `visitForGc()` method. So when writing
// a visitable function in C++, you have to write out a struct or class with an `operator()`
// method and a `visitForGc()` method. That's a bit of a pain, so the macro JSG_VISITABLE_LAMBDA()
// is provided to assist. This lets you write something like a lambda expression where some of the
// captured variables can be GC visited. Example:
//
//     jsg::Function<void(int)> myFunc =
//         JSG_VISITABLE_LAMBDA((foo = getFoo(), bar, &baz),
//                               (foo, baz.handle),
//                               (jsg::Lock& js, int param) {
//       // ... body of function ...
//     });
//
// The first parameter to JSG_VISITABLE_LAMBDA is your capture list, in exactly the syntax that a
// regular lambda would use, except in parentheses instead of square brackets. The second
// parameter is a parenthesized list of visitation expressions. This will literally be used as a
// parameter list to `gcVisitor.visit()`, e.g. in the above example
// `gcVisitor.visit(foo, baz.handle)` will be called when visited. Finally, the third parameter
// is the rest of the lambda expression -- parameter list followed by body block.
template <typename Signature>
class Function;

// Whether a JavaScript function that wraps a C++ callback will be called at most once.
//
// A wrapped callback, and everything it captures, normally lives until the GC collects the
// function. In practice that means the next full GC: v8::Function::New() allocates a template in
// old space that references the callback's data, so minor GCs never free it. With Once::YES, the
// callback is destroyed as soon as its first call returns, and a second call is an internal
// error. Use it for functions that only ever run once, such as microtasks.
WD_STRONG_BOOL(Once);

// Use this to unwrap a JavaScript function that should be called as a constructor (with `new`).
// The return type in this case is the constructed type. `Constructor` is a subclass of `Function`;
// it can be used in all the same ways.
template <typename T>
class Constructor;

// jsg::Promise<T> wraps a JavaScript promise. Use it when you want to pass Promises to or from
// JavaScript.
//
// jsg::Promise<T> offers a `.then()` method which looks a lot like kj::Promise<T>'s similar
// function, except that you must pass `Lock&` to it, and it passes `Lock&` back to the callback:
//
//     Promise<int> promise = ...;
//     Promise<kj::String> promise2 = promise.then(js,
//         [](Lock& js, int val) { return kj::str(val); })
//
// Unlike kj::Promise, jsg::Promises run on the V8 microtask loop, NOT on the KJ event loop. That
// implies that the isolate is already locked and active during callbacks, and control does not
// return to the KJ event loop at all if a promise continuation is immediately runnable.
//
// `.catch_()` and two-argument `.then()` are supported. Thrown exceptions are represented using
// `jsg::Value`, since technically JavaScript allows throwing any type.
//
// The type T does not have to be convertible to/from JavaScript unless a Promise<T> is actually
// passed to/from JavaScript. That is, you can have an intermediate Promise<U> where U is a type
// that has no JavaScript representation. What actually happens is, when a Promise<T> is passed
// from JS into C++, JSG adds a .then() which unwraps the value T, and when a Promise<T> is
// passed back to JS, JSG adds a .then() to wrap the value again.
//
// If the type T is GC visitable (i.e. it is a type that you could pass to GcVisitor::visit()),
// then the system will arrange to correctly visit it when the T is wrapped in a Promise.
// Additionally, if a continuation function passed to `.then()` is GC-visitable, it will similarly
// be visited. JSG_VISITABLE_LAMBDA is a useful in conjunction with `.then()` (see jsg::Function,
// above).
//
// Unlike KJ promises, dropping a jsg::Promise does not cancel it. However, like a KJ promise,
// a jsg::Promise can only have `.then()` called on it once; the continuation consumes the value.
// This is so that pass-by-move C++ types can safely be passed through jsg::Promises. Of course,
// once returned to JavaScript, JS code is free to call `.then()` as many times as it wants; this
// restriction only applies to calling `.then()` in C++.
//
// When a JSG method returns a Promise, the system ensures that the object on which the method
// was called will not be GC'ed until the Promise resolves (or is itself GC'ed, indicating it will
// never resolve). This is a convenience so that method implementations that return promises do
// not need to carefully capture a reference to `JSG_THIS`.
//
// You can construct an immediate Promise value using js.resolvedPromise() and
// js.rejectedPromise() (see below).
//
// You can also create a promise/resolver pair:
//
//     auto [promise, resolver] = js.newPromiseAndResolver<kj::String>();
//     resolver.resolve(js, kj::str(foo));
//
// The Promise exposes a markAsHandled() API that will mark JavaScript Promise such that rejections
// are not reported to the isolate's unhandled rejection tracking mechanisms. Importantly, any then
// then() or catch_() continuation on either type will return an unhandled Promise. But, any
// whenResolved() continuation, and any type handler continuations added internally will be
// automatically marked handled. Use of markAsHandled() should be rare. It is largely used by Web
// Platform APIs in certain cases where consumption of a promise is optional, or where a promise
// rejection is likely to be surfaced via multiple promises (and therefore only needs to be handled
// once).
template <typename T>
class Promise;

template <typename T>
struct PromiseResolverPair;

// Convenience template to detect a `jsg::Promise` type.
template <typename T>
struct IsPromise_ {
  static constexpr bool value = false;
};
template <typename T>
struct IsPromise_<Promise<T>> {
  static constexpr bool value = true;
};
template <typename T>
consteval bool isPromise() {
  return IsPromise_<T>::value;
}

// Convenience template to strip off `jsg::Promise`.
template <typename T>
struct RemovePromise_ {
  using Type = T;
};
template <typename T>
struct RemovePromise_<Promise<T>> {
  using Type = T;
};
template <typename T>
using RemovePromise = RemovePromise_<T>::Type;

// Convenience template to add `jsg::Promise` if it is not present.
template <typename T>
struct MaintainPromise_ {
  using Type = Promise<T>;
};
template <typename T>
struct MaintainPromise_<Promise<T>> {
  using Type = Promise<T>;
};
template <typename T>
using MaintainPromise = MaintainPromise_<T>::Type;

// Convenience template to calculate the return type of a function when passed parameter type T.
// `T = void` is understood to mean no parameters.
template <typename Func, typename T, bool passLock>
struct ReturnType_;
template <typename Func, typename T>
struct ReturnType_<Func, T, false> {
  using Type = decltype(kj::instance<Func>()(kj::instance<T>()));
};
template <typename Func, typename T>
struct ReturnType_<Func, T, true> {
  using Type = decltype(kj::instance<Func>()(kj::instance<Lock&>(), kj::instance<T>()));
};
template <typename Func>
struct ReturnType_<Func, void, false> {
  using Type = decltype(kj::instance<Func>()());
};
template <typename Func>
struct ReturnType_<Func, void, true> {
  using Type = decltype(kj::instance<Func>()(kj::instance<Lock&>()));
};
template <typename Func, typename T, bool passLock = false>
using ReturnType = ReturnType_<Func, T, passLock>::Type;

// Convenience template to produce a promise for the result of calling a function with the given
// parameter type. This wraps the function's result type in `jsg::Promise` UNLESS the function
// already returns a `jsg::Promise`, in which case the type is unchanged.
// TODO(cleanup): The passLock = false variation is currently only used for js.evalNow().
// It would be nice to refactor that a bit so we can clean up this template and simplify.
template <typename Func, typename Param, bool passLock>
using PromiseForResult = MaintainPromise<ReturnType<Func, Param, passLock>>;

class ModuleRegistry;

// All types declared with JSG_RESOURCE_TYPE which are intended to be used as the global object
// must inherit jsg::ContextGlobal, in addition to inheriting jsg::Object
// (or a subclass of jsg::Object).
// jsg::Object should always be the first inherited class, and jsg::ContextGlobal second.
// The lifetime of the global object matches the lifetime of the JavaScript context.
class ContextGlobal {
 public:
  ContextGlobal() {}

  KJ_DISALLOW_COPY_AND_MOVE(ContextGlobal);

  const capnp::SchemaLoader& getSchemaLoader();

  // Reports the module registry to the heap snapshot. Called from the memory info of the
  // resource type that inherits ContextGlobal (see visitSubclassForMemoryInfo()).
  void jsgGetContextGlobalMemoryInfo(MemoryTracker& tracker) const;

 private:
  // This opaque owner is used to keep the ModuleRegistry alive as long as the ContextGlobal
  // object is alive. This may be the legacy or new module registry, depending which one is
  // in use. We don't care about the actual type here, just that it is kept alive.
  kj::Own<void> moduleRegistryBackingOwner;
  // The registry that moduleRegistryBackingOwner owns, if it is the legacy one.
  kj::Maybe<const ModuleRegistry&> legacyModuleRegistry;
  kj::Maybe<const capnp::SchemaLoader&> schemaLoader;

  void setModuleRegistryBackingOwner(kj::Own<void> registry) {
    moduleRegistryBackingOwner = kj::mv(registry);
  }
  void setLegacyModuleRegistry(kj::Own<ModuleRegistry> registry) {
    legacyModuleRegistry = *registry;
    moduleRegistryBackingOwner = kj::mv(registry);
  }
  void setSchemaLoader(const capnp::SchemaLoader& schemaLoader);

  template <typename, typename>
  friend class ResourceWrapper;
};

// Reference to a JavaScript context whose global object wraps a C++ object of type T. This is
// similar to Ref but not the same, since JsContext provides access to the Context itself,
// which is more than just the global object.
template <typename T>
class JsContext {
 public:
  static_assert(
      std::is_base_of_v<ContextGlobal, T>, "context global type must extend jsg::ContextGlobal");

  JsContext(v8::Local<v8::Context> handle, Ref<T> object)
      : handle(v8::Isolate::GetCurrent(), handle),
        object(kj::mv(object)) {}

  JsContext(JsContext&&) = default;
  KJ_DISALLOW_COPY(JsContext);

  T& operator*() {
    return *object;
  }
  T* operator->() {
    return object.get();
  }

  v8::Local<v8::Context> getHandle(v8::Isolate* isolate) const {
    return handle.Get(isolate);
  }
  JSG_NO_JS v8::Local<v8::Context> getHandle(Lock& js) const;

  // Moves out the underlying Global<Context> handle so snapshot preparation can reset it
  // ahead of CreateBlob. Leaves this JsContext with an empty handle, so this is only valid
  // in PREPARE_SNAPSHOT mode, where the context is never used again.
  v8::Global<v8::Context> extractContextGlobalForSnapshot() {
    return kj::mv(handle);
  }

 private:
  v8::Global<v8::Context> handle;
  Ref<T> object;
};

template <typename T>
consteval bool hasPublicVisitForGc() {
  return requires { &T::visitForGc; };
}

// Opt-out for a type with no public `visitForGc()`, required by templates that would otherwise skip
// it silently (such as the State of JSG_ITERATOR). Mark a struct by putting JSG_HOLDS_NO_GC_HANDLES
// in its body. For a type you can't add a member to, specialize the variable in workerd::jsg:
//
//     template <>
//     inline constexpr bool holdsNoGcHandles<IoOwn<Foo>> = true;
template <typename T>
inline constexpr bool holdsNoGcHandles = requires { typename T::JsgHoldsNoGcHandles; };

#define JSG_HOLDS_NO_GC_HANDLES using JsgHoldsNoGcHandles = void

// Visitor used during garbage collection. Any resource class that holds `Ref`s should
// implement GC visitation by declaring a private method like:
//
//     private:
//       void visitForGc(GcVisitor& visitor);
//
// In this method, call visitor.visit() on each `Ref` owned by the object.
//
// A `visitForGc()` method does NOT need to handle visiting superclasses. The JSG framework will
// automatically discover the presence of `visitForGc()` in each class in the hierarchy and will
// arrange for them all to be called. (Thus, when adding a new `visitForGc()` method to a class
// that has many subclasses, there is no need to update the subclasses.)
//
// Functors (freestanding functions/callbacks/lambdas, not declared as resources) can also
// implement GC visitation. To do so, implement the function as a struct with `operator()`, and
// also give the function a `visitForGc()` method. In this case, `visitForGc()` must be public.
//
// GC visitation is optional. If your type owns no `Ref`s, it can skip implementing
// `visitForGc()`. A handle (`Ref`, `V8Ref`, `JsRef`, etc.) that is never visited stays strong:
// it keeps its target alive and is not eligible for garbage collection. Missing visitation can
// therefore cause leaks, for example when the handle is part of a cycle through JavaScript, but
// not use-after-free.
//
// Visiting a handle switches it to traced mode. From then on, the target is kept alive only
// because the GC reaches the handle by tracing its holder. So only visit handles held by objects
// that the GC traverses on every cycle, such as a Resource Type with a live wrapper. Moving a
// single handle is safe, because the destination becomes strong again. Moving a container of
// visited handles without moving each element (for example `auto list = kj::mv(pending)` on a
// `kj::Vector`) is not: the elements are still traced, but nothing visits them anymore, so the
// GC can free their targets while they are still in use. Moving a `kj::Own<T>` of an object with
// visited handles has the same problem; hold such an object in a `TracedOwn<T>` instead.
//
// Note that GC visitation technically only collects JavaScript objects, including wrapper
// objects. C++ objects will not be collected if they contain reference cycles entirely in C++
// land. That is, if you have two C++ objects that contain `Ref`s to each other, and you
// implement GC visitation, the JavaScript wrapper objects wrapping these C++ objects will be
// collected, but the C++ objects will not -- a `Ref` can never becomes "dangling", and
// therefore the C++ objects cannot be destroyed because there's no correct order in which to
// destroy them. To avoid this situation, make sure your C++ objects have clear ownership, so
// that the reference graph is a DAG, just like you always would in C++.
template <typename T>
class TracedOwn;

class GcVisitor {
 public:
  template <typename T>
  void visit(Ref<T>& ref) {
    ref.inner->visitRef(*this, ref.parent, ref.strong);
  }

  template <typename T>
  void visit(kj::Maybe<Ref<T>>& maybeRef) {
    KJ_IF_SOME(ref, maybeRef) {
      visit(ref);
    }
  }

  void visit(Data& data);

  /// Visit a raw `v8::Global<Value>` + `v8::TracedReference<Data>` pair,
  /// implementing the same strong↔traced dual-mode switching as `visit(Data&)`.
  ///
  /// Used by the Rust JSG FFI to support `v8::Global<T>` fields on Rust
  /// resources without a full `jsg::Data` wrapper.
  void visit(v8::Global<v8::Value>& strong, v8::TracedReference<v8::Data>& traced);

  // The isolate of the object being visited: the one its wrapper was attached in, or that of the
  // object whose trace reached it. Null if neither has happened yet, or the isolate is gone; a
  // visit made by a garbage collection always has one.
  v8::Isolate* v8Isolate() const {
    return isMakingStrong() ? strengtheningIsolate : parent->getIsolate();
  }

  // Makes every handle reachable through `value` strong, so `value` stays alive without being
  // visited. Use it when an object that a traced owner visited leaves that owner; see
  // `TracedOwn`. Requires the isolate lock.
  template <typename T>
  static void makeStrong(v8::Isolate* isolate, T& value) {
    GcVisitor visitor(isolate);
    visitor.visit(value);
  }

  void visit(kj::Maybe<Data>& maybeData) {
    KJ_IF_SOME(data, maybeData) {
      visit(data);
    }
  }

  template <typename T>
  void visit(V8Ref<T>& value) {
    visit(static_cast<Data&>(value));
  }

  template <typename T>
  void visit(kj::Maybe<V8Ref<T>>& maybeValue) {
    KJ_IF_SOME(value, maybeValue) {
      visit(value);
    }
  }

  template <typename T, typename = kj::EnableIf<hasPublicVisitForGc<T>()>()>
  void visit(T& supportsVisit) {
    supportsVisit.visitForGc(*this);
  }

  template <typename T, typename = kj::EnableIf<hasPublicVisitForGc<T>()>()>
  void visit(kj::Maybe<T>& maybeSupportsVisit) {
    KJ_IF_SOME(supportsVisit, maybeSupportsVisit) {
      supportsVisit.visitForGc(*this);
    }
  }

  // No visit() overload for WeakRef<T>.
  // WeakRef is intentionally NOT GC-visitable — attempting to visit one is a compile error,
  // which is the correct signal that weak references should not be traced.

  void visit() {}

  template <typename T, typename U, typename... Args>
  void visit(T& t, U& u, Args&... remaining) {
    visit(t);
    visit(u, kj::fwd<Args&>(remaining)...);
  }

  void visitAll(auto& collection) {
    for (auto& item: collection) {
      visit(item);
    }
  }

 private:
  // Null when the visitor makes handles strong instead of matching them to a parent; see
  // `makeStrong()`.
  Wrappable* parent;
  bool isMakingStrong() const {
    return parent == nullptr;
  }
  // Whether this visit leaves handles strong instead of tracing them: when making them strong, or
  // when the parent is held strongly from C++ and has no wrapper for the GC to trace.
  bool keepsHandlesStrong() const {
    return isMakingStrong() || (parent->strongRefcount > 0 && !parent->hasWrapper());
  }
  v8::Isolate* strengtheningIsolate = nullptr;
  kj::Maybe<cppgc::Visitor&> cppgcVisitor;

  explicit GcVisitor(Wrappable& parent, kj::Maybe<cppgc::Visitor&> cppgcVisitor)
      : parent(&parent),
        cppgcVisitor(cppgcVisitor) {}
  explicit GcVisitor(v8::Isolate* isolate): parent(nullptr), strengtheningIsolate(isolate) {}
  KJ_DISALLOW_COPY_AND_MOVE(GcVisitor);

  friend class Wrappable;
  friend class Object;
  friend class HeapTracer;
  template <typename>
  friend class TracedOwn;
};

// Returns true if we are currently executing C++ destructors as a result of garbage collection
// occurring.
bool isInGcDestructor();

// An owning pointer, like `kj::Own<T>`, for a heap object whose handles its owner visits.
//
// Visiting a handle switches it to traced mode, where only the visit keeps its target alive. A
// `kj::Own<T>` moves the pointer but not the handles behind it, so an object moved out of the
// owner that visited it, for example popped from a queue, keeps traced handles that nothing
// visits, and the GC can free their targets while the object still uses them. A `TracedOwn<T>`
// makes those handles strong again whenever it moves, or `release()` hands the object out, after
// a visit. Requires the isolate lock to move or release after a visit.
//
// The handles are strong again until the next visit: one that stays in a traced container, for
// example a `RingBuffer` element relocated as the buffer grows, is traced again by the
// container's next visit.
//
// `T` must not be refcounted. Another `kj::Own` from `kj::addRef()` could keep the object alive
// after the `TracedOwn` is destroyed, with traced handles that nothing visits any more.
template <typename T>
class TracedOwn {
 public:
  TracedOwn(decltype(nullptr)) {}
  TracedOwn(kj::Own<T> inner): inner(kj::mv(inner)) {
    assertNotRefcounted();
  }
  TracedOwn(TracedOwn&& other) noexcept
      : inner(kj::mv(other.inner)),
        visitedIn(std::exchange(other.visitedIn, nullptr)) {
    makeStrong();
  }
  // Making handles strong fails only on a broken invariant, so neither move throws.
  TracedOwn& operator=(TracedOwn&& other) noexcept {
    inner = kj::mv(other.inner);
    visitedIn = std::exchange(other.visitedIn, nullptr);
    makeStrong();
    return *this;
  }
  KJ_DISALLOW_COPY(TracedOwn);

  T& operator*() {
    return *inner;
  }
  const T& operator*() const {
    return *inner;
  }
  T* operator->() {
    return inner.get();
  }
  const T* operator->() const {
    return inner.get();
  }
  T* get() {
    return inner.get();
  }
  const T* get() const {
    return inner.get();
  }
  bool operator==(decltype(nullptr)) const {
    return inner == nullptr;
  }

  // Makes the object's handles strong now, for an owner that is about to stop visiting it while
  // still holding it.
  void makeStrong() {
    if (visitedIn != nullptr && inner.get() != nullptr) {
      KJ_ASSERT(v8::Locker::IsLocked(visitedIn), "TracedOwn moved without the isolate lock");
      // The handles' targets may have died in the GC that is finalizing the owner, so the moved
      // object would fail later, far from this move. Release builds log it rather than abort,
      // since a move whose targets are still alive works.
      if (isInGcDestructor()) {
        DEBUG_FATAL_RELEASE_LOG(ERROR, "TracedOwn moved during GC finalization");
      }
      GcVisitor::makeStrong(visitedIn, *inner);
    }
    visitedIn = nullptr;
  }

  // Hands out the object with its handles strong, so it can outlive the owner that visited it.
  kj::Own<T> release() {
    makeStrong();
    return kj::mv(inner);
  }

  void visitForGc(GcVisitor& visitor) {
    assertNotRefcounted();
    if (inner.get() != nullptr) {
      // A visit that leaves handles strong leaves nothing for a later move to undo.
      visitedIn = visitor.keepsHandlesStrong() ? nullptr : visitor.v8Isolate();
      visitor.visit(*inner);
    }
  }

 private:
  // Checked where `T` is complete, rather than in the class body, so that a `TracedOwn` of a
  // forward-declared type can be a member.
  static constexpr void assertNotRefcounted() {
    static_assert(
        !std::is_base_of_v<kj::Refcounted, T> && !std::is_base_of_v<kj::AtomicRefcounted, T>,
        "TracedOwn cannot hold a refcounted object; see the comment on TracedOwn");
  }

  kj::Own<T> inner;
  // The isolate of the last visit, or null if the handles are strong.
  v8::Isolate* visitedIn = nullptr;
};

template <typename T>
consteval bool isGcVisitable() {
  return requires { kj::instance<GcVisitor>().visit(kj::instance<T&>()); };
}

// TypeHandler translates between V8 values and local values for a particular type T.
//
// When you define a function or method that is to be wrapped by V8, you can append TypeHandler
// references to your argument list, and they will automatically be filled in by the caller.
// This allows you to manually manage objects of this type in your code. For example, you could
// use this to manually test two different possible input types:
//
//     void myMethod(v8::Local<v8::Value> handle,
//                   const TypeHandler<MyType1>& wrapper,
//                   const TypeHandler<MyType2>& wrapper) {
//       KJ_IF_SOME(value1, wrapper.tryUnwrap(handle)) {
//         value1.someMyType1Method();
//       } KJ_IF_SOME(value2, wrapper.tryUnwrap(handle)) {
//         value2.someMyType2Method();
//       }
//     }
//
// To use a JSG_RESOURCE_TYPE in the TypeHandler, it must be listed in your isolate type's
// JSG_DECLARE_ISOLATE_TYPE declaration. See JSG_DECLARE_ISOLATE_TYPE in setup.h for info.
// For resource types, also need to wrap in Ref, i.e. `TypeHandler<jsg::Ref<T>>`.
template <typename T>
class TypeHandler {
 public:
  // ---------------------------------------------------------------------------
  // Interface for value types (i.e. types not declared using JSG_RESOURCE_TYPE).
  //
  // This includes builtin types, e.g. `double` or `kj::String`.
  //
  // These methods will fail for resource types.

  // Wrap by value.
  virtual v8::Local<v8::Value> wrap(Lock& js, T value) const = 0;

  // Unwrap by value. Returns null if not the right type.
  virtual kj::Maybe<T> tryUnwrap(Lock& js, v8::Local<v8::Value> handle) const = 0;
};

// Internal implementation detail of Lock::tryGetTypeHandler(). Looks up the type-erased
// TypeHandler singleton registered with the isolate for the given typeid(TypeHandler<T>).
// Defined in setup.c++ (the registry lives on IsolateBase).
kj::Maybe<const void*> tryGetTypeHandlerErased(v8::Isolate* isolate, const std::type_info& type);

// Utility that allows C++ code in a resource type to examine properties that have been added to
// its JavaScript wrapper.
//
// To use this, add a member of type `PropertyReflection<T>` to your resource type, then after
// your JSG_RESOURCE_TYPE block (NOT inside it; at the class scope), write
// `JSG_REFLECTION(name)`. You will then be able to use the reflection to read properties
// set on the JavaScript side, interpreting them as the type `T`.
//
//     class Foo: public jsg::Object {
//     public:
//       ...
//       JSG_RESOURCE_TYPE(EventTarget) {
//         ...
//       }
//       JSG_REFLECTION(intReader, stringReader);
//     private:
//       PropertyReflection<int> intReader;
//       PropertyReflection<kj::String> stringReader;
//     }
//
// PropertyReflection's trick is that it isn't initialized until the JavaScript wrapper is
// created. Until that point, get() just always returns nullptr.
//
// PropertyReflection's main use case is reading event handler `onfoo` properties. That is,
// traditionally, instead of using `obj.addEventListener("foo", func)` to register an event
// handler, you can also do `obj.onfoo = func`.
template <typename T>
class PropertyReflection {
 public:
  // Read the property of this object called `name`, unwrapping it as type `T`.
  kj::Maybe<T> get(Lock& js, kj::StringPtr name);

  // Read the property of this object called `name`, unwrapping it as type `T`.
  kj::Maybe<T> get(v8::Isolate* isolate, kj::StringPtr name) {
    v8::HandleScope scope(isolate);
    KJ_IF_SOME(s, self) {
      KJ_IF_SOME(h, s.tryGetHandle(isolate)) {
        return unwrapper(isolate, h, name);
      }
    }
    return kj::none;
  }

  // TODO(someday): Support for reading Symbols and Privates?

 private:
  kj::Maybe<Wrappable&> self;

  using Unwrapper = kj::Maybe<T>(v8::Isolate*, v8::Local<v8::Object> object, kj::StringPtr name);
  Unwrapper* unwrapper = nullptr;

  template <typename, typename...>
  friend class TypeWrapper;
  template <typename>
  friend class TypeWrapperOps;
};

template <typename T>
concept CoercibleType = kj::isSameType<kj::String, T>() || kj::isSameType<USVString, T>() ||
    kj::isSameType<DOMString, T>() || kj::isSameType<bool, T>() || kj::isSameType<double, T>();
// When updating this list, be sure to keep the corresponding checks in the NonCoercibleWrapper
// class in value.h updated as well.

// By default types in JavaScript can be implicitly converted to other types as needed. This
// can lead to surprising results. For instance, passing null into an API method that accepts
// string will have the null coerced into the string value "null". The NonCoercible type can
// be used to disable automatic type coercion in APIs. For instance, NonCoercible<kj::String>
// will ensure that any value other than a string will be rejected with a TypeError.
//
// Here, T can be only one of several types that support coercion:
//
// * kj::String, jsg::USVString, jsg::DOMString (value must be a string)
// * bool (value must be a boolean)
// * double (value must be a number)
//
// It should be pointed out that using NonCoercible<T> runs counter to Web IDL and general
// Web Platform API best practices, which use type coercion fairly often. However, in certain
// Cloudflare-specific APIs, automatic coercion can cause surprising developer experience
// issues. Only use NonCoercible if you have a good reason to disable coercion. When in
// doubt, don't use it.
template <CoercibleType T>
struct NonCoercible {
  T value;
};

// A Required<T> is a `required` member of a Web IDL dictionary. A JSG_STRUCT field of a type
// like kj::String converts an undefined value like any other value, so a missing member becomes
// the string "undefined". A Required<T> field rejects undefined with a TypeError instead, and
// otherwise converts exactly like T, coercion included. It derives from T, so it can be read
// wherever a T can. T must be a class type, such as kj::String.
template <typename T>
class Required: public T {
 public:
  Required() = default;
  Required(T&& value): T(kj::mv(value)) {}
};

// -----------------------------------------------------------------------------

// A Sequence<T> in C++ corresponds to a Sequence IDL type. A sequence is a list of values
// that may or may not be an array. The key difference between the kj::Array mapping in
// JSG and a jsg::Sequence, is that the jsg::Sequence can be initialized from any object
// that exposes an @@iterable symbol. However, when a Sequence is surfaced back up to
// JavaScript, it will always be an array.
//
// At the C++ level, the Sequence itself is just a kj::Array<Value>.
//
// Both jsg::Sequence and jsg::Generator provide the ability to work with synchronous
// iterable/generator objects. The key difference is that jsg::Sequence will always
// produce a kj::Array of the elements, does not allow for early termination of the
// iteration, and does not provide access to the return value. jsg::Generator, on the
// other hand, allows performing an action on each individual item, terminating the
// iteration early, and retrieving the generators final return value, if any.
template <typename T>
struct Sequence;

// jsg::Generator wraps a JavaScript synchronous generator.
//
// jsg::Generator offers a `.forEach()` method that will invoke a callback function for
// each individual item produced by the generator:
//
//   Generator<int> generator = ...;
//   generator.forEach(js, [](Lock& js, int val, GeneratorContext<T> context) {
//     // Do something with val.
//     // To exit early from the iteration, either call `context.return_()`,
//     // which will call the `.return()` method on the underlying generator,
//     // or throw a JavaScript exception, which will call the `.throw()`
//     // method on the underlying generator.
//   });
//
// The Generator<T> is intended only to be used when receiving a Generator object as
// a parameter. Instances of Generator<T> cannot be passed back out to JavaScript. Refer
// to the documentation for JSG_ITERATOR to see how to create and pass Generator/Iterable
// objects back out to JavaScript.
//
// The `.forEach()` method is fully synchronous and will fully consume the generator
// before it returns. Calling `.forEach()` a second time on the generator will return
// immediately as a non-op.
template <typename T>
class Generator;

// The jsg::AsyncGenerator wraps a JavaScript asynchronous generator.
//
// The jsg::AsyncGenerator is similar to jsg::Generator except that it supports
// async iteration over the individual elements produced by the generator. The
// `.forEach()` method returns a `Promise<kj::Maybe<T>>>` that is resolved once the
// generator as been fully consumed. The callback passed in to `.forEach()` must
// also return a `Promise<void>` that is resolved whenever the item has been consumed
// and the iterator should advance to the next item.
//
//   AsyncGenerator<int> generator = ...;
//   generator.forEach(js, [](Lock& js, int val, GeneratorContext<T> context) {
//     // Do something with val.
//     // To exit early from the iteration, either call `context.return_()`,
//     // which will call the `.return()` method on the underlying generator,
//     // or throw a JavaScript exception, which will call the `.throw()`
//     // method on the underlying generator.
//     return js.resolvedPromise();
//   }).then(js, [](Lock&, kj::Maybe<T>) { KJ_DBG("DONE!"); });
//
// The `.forEach()` method will fully consume the generator, returning a Promise
// that is resolved once the generator completes. Calling `.forEach()` a second
// time on the generator will return an immediately resolved promise.
template <typename T>
class AsyncGenerator;

// The jsg::GeneratorContext is used with both jsg::Generator and jsg::AsyncGenerator
// to allow for early termination of the generator iteration.
template <typename T>
class GeneratorContext;

// -----------------------------------------------------------------------------

struct JsgConfig {
  bool noSubstituteNull = false;
  bool unwrapCustomThenables = false;
  bool fetchIterableTypeSupport = false;
  bool fetchIterableTypeSupportOverrideAdjustment = false;
  bool fastApiEnabled = false;
};

static constexpr JsgConfig DEFAULT_JSG_CONFIG = {};

template <typename Config>
const JsgConfig& getConfig(const Config& config) {
  if constexpr (kj::isSameType<Config, JsgConfig>() || kj::canConvert<Config, JsgConfig>()) {
    // Returning a reference to a parameter is harmless here since call sites pass in a reference to
    // config, which they can continue to use if returned here.
    // NOLINTNEXTLINE(bugprone-return-const-ref-from-parameter)
    return config;
  } else {
    return DEFAULT_JSG_CONFIG;
  }
}

// -----------------------------------------------------------------------------

class IsolateBase;
template <typename TypeWrapper>
class Isolate;
// Defined in setup.h -- most code doesn't need to use these directly.

template <typename T>
constexpr bool isV8Ref(T*) {
  return false;
}
template <typename T>
constexpr bool isV8Ref(V8Ref<T>*) {
  return true;
}

template <typename T>
constexpr bool isV8Ref() {
  return isV8Ref(static_cast<T*>(nullptr));
}

template <typename T>
constexpr bool isV8Local(T*) {
  return false;
}
template <typename T>
constexpr bool isV8Local(v8::Local<T>*) {
  return true;
}

template <typename T>
constexpr bool isV8Local() {
  return isV8Local(static_cast<T*>(nullptr));
}

template <typename T>
constexpr bool isV8MaybeLocal(T*) {
  return false;
}
template <typename T>
constexpr bool isV8MaybeLocal(v8::MaybeLocal<T>*) {
  return true;
}

template <typename T>
constexpr bool isV8MaybeLocal() {
  return isV8MaybeLocal(static_cast<T*>(nullptr));
}

class AsyncContextFrame;
template <typename T>
class JsRef;

#define JS_V8_SYMBOLS(V)                                                                           \
  V(AsyncIterator)                                                                                 \
  V(HasInstance)                                                                                   \
  V(IsConcatSpreadable)                                                                            \
  V(Iterator)                                                                                      \
  V(Match)                                                                                         \
  V(Replace)                                                                                       \
  V(Search)                                                                                        \
  V(Split)                                                                                         \
  V(ToPrimitive)                                                                                   \
  V(ToStringTag)                                                                                   \
  V(Unscopables)                                                                                   \
  V(Dispose)                                                                                       \
  V(AsyncDispose)

class ExternalMemoryAdjustment;

// Used to save a reference to an isolate that is responsible for external memory usage.
// getAdjustment() can be invoked at any time to create a new RAII adjustment object
// pointing to this isolate.
//
// Each isolate has a singleton `ExternalMemoryTarget`, which all `ExternalMemoryAdjustment`s
// point to. As an `IsolateLiveness`, it holds a weak reference back to the isolate that is nulled
// out when the isolate is destroyed.
class ExternalMemoryTarget: public IsolateLiveness {
 public:
  ExternalMemoryTarget(v8::Isolate* isolate): IsolateLiveness(isolate) {}

  ExternalMemoryAdjustment getAdjustment(size_t amount) const;

  // Apply any deferred external memory updates. Must be called with isolate locked.
  void applyDeferredMemoryUpdate() const;

  // This method is for tests only.
  int64_t getPendingMemoryUpdateForTest() const;

 private:
  void maybeDeferAdjustment(ssize_t amount) const;
  void adjustNow(Lock& js, ssize_t amount) const;

  // Reports a decrease (`amount` < 0) to `target`, this target's isolate, whose lock the caller
  // holds, with a pending rise netted into it. Never passes V8 a rise.
  void decreaseNow(v8::Isolate* target, int64_t amount) const;

  // Tracks changes to external memory that were applied from a thread that did not hold the
  // isolate lock. These are applied the next time the lock is taken, or netted into a decrease
  // made under it.
  mutable std::atomic<int64_t> pendingExternalMemoryUpdate = {0};
  static_assert(std::atomic<int64_t>::is_always_lock_free);

  friend class ExternalMemoryAdjustment;
};

// RAII class to adjust the amount of external memory attributed to an isolate.
// The adjustment will be automatically decremented when the object is destroyed.
// The allocation amount can be adjusted up or down during the lifetime of an object.
class ExternalMemoryAdjustment final {
 public:
  ExternalMemoryAdjustment(kj::Arc<const ExternalMemoryTarget> externalMemory, size_t amount);
  ExternalMemoryAdjustment(ExternalMemoryAdjustment&& other) noexcept;
  ExternalMemoryAdjustment& operator=(ExternalMemoryAdjustment&& other);
  KJ_DISALLOW_COPY(ExternalMemoryAdjustment);
  ~ExternalMemoryAdjustment() noexcept(false);

  // Adjust the amount of external memory report up or down.
  void adjust(ssize_t amount);

  // Like adjust(), but reports immediately when `js` locks this adjustment's isolate.
  // Otherwise, defers to that isolate's next lock; a destroyed isolate receives no update.
  void adjustNow(Lock& js, ssize_t amount);

  // Set a specific amount of external memory to be attributed, overriding
  // the previous amount.
  void set(size_t amount);

  // Like set(), but follows adjustNow()'s rules for reporting under `js`.
  void setNow(Lock& js, size_t amount);

  inline size_t getAmount() const {
    return amount;
  }

 private:
  kj::Arc<const ExternalMemoryTarget> externalMemory;
  size_t amount = 0;

  // If the isolate is locked, adjust the external memory immediately.
  // Otherwise, if we don't have the isolate locked, defer the adjustment to the next
  // time that we do.
  void maybeDeferAdjustment(ssize_t amount);
};

// If memory protection keys are enabled, provides the ability to run a function
// within the scope of a particular protection key associated with the isolate lock.
// This class is designed to be movable.
class MemoryProtectionKeyScope final {
 public:
  KJ_DISALLOW_COPY(MemoryProtectionKeyScope);
  MemoryProtectionKeyScope(MemoryProtectionKeyScope&&) = default;
  MemoryProtectionKeyScope& operator=(MemoryProtectionKeyScope&&) = default;

  auto runWithKey(auto func) {
#ifdef V8_ENABLE_SANDBOX
    PkeyScope scope(pkey);
#endif
    return func();
  }

 private:
#ifdef V8_ENABLE_SANDBOX
  int pkey;
  MemoryProtectionKeyScope(Lock&);

  struct PkeyScope {
    int key;
    int saved;
    PkeyScope(int pkey);
    ~PkeyScope();
  };
#else
  MemoryProtectionKeyScope(Lock&) {
    // No-op if sandboxing is not enabled.
  }
#endif

  friend class Lock;
};

// Represents an isolate lock, which allows the current thread to execute JavaScript code within
// an isolate. A thread must lock an isolate -- obtaining an instance of `Lock` -- before it can
// manipulate JavaScript objects or execute JavaScript code inside the isolate.
//
// The `Lock` interface also provides access to basic JavaScript functionality, such as the
// ability to construct basic JS values, throw and catch errors, etc.
//
// By convention, all functions which manipulate JavaScript take `Lock& js` as their first
// parameter. A `Lock&` reference must never be stored as an object member nor captured in a
// lambda, as `Lock`s are always constructed on the stack and so their lifetime is never
// guaranteed beyond the end of the function call.
//
// Methods declared with JSG_METHOD and similar macros may optionally take a `Lock&` as the
// first parameter. Template magic will automatically discover if the parameter is present and
// will populate it. Such methods are always invoked under lock whether or not they have a
// `Lock&` parameter, but it is recommended that you declare the parameter if the function
// touches the JS heap in any way. This way, if someone wants to call the method directly from
// C++, they know whether a lock is required.
//
// To create a lock in the first place, you have to create a specific instance of
// Isolate<TypeWrapper>::Lock. Usually this is only done in top-level code, and the Lock is
// passed down to everyone else from there. See setup.h for details.

class Lock {
 public:
  // The underlying V8 isolate, useful for directly calling V8 APIs. Hopefully, this is rarely
  // needed outside JSG itself.
  v8::Isolate* const v8Isolate;

  template <typename T, typename... Params>
  Ref<T> alloc(Params&&... params) {
    maybeAllocGcStress();
    // TODO(soon): While it is possible to create jsg::Object instances outside of the
    // isolate lock, we intend to change that in order to improve memory accounting and
    // tracking of objects created while under lock. As such, all instances of jsg::alloc<T>(...)
    // are to be replaced by js.alloc<T>(...). For now, these are functionally equivalent.
    return Ref<T>(kj::refcounted<T>(kj::fwd<Params>(params)...));
  }

  // Like alloc, except it returns the wrapped JS object.
  template <typename T, typename... Params>
  JsObject allocWrapped(Params&&... params);

  // Like alloc() but attaches an external memory adjustment of size indicated by `accountedSize`.
  template <typename T, typename... Params>
  Ref<T> allocAccounted(size_t accountedSize, Params&&... params) {
    maybeAllocGcStress();
    return Ref<T>(kj::refcounted<T>(kj::fwd<Params>(params)...)
                      .attach(getExternalMemoryAdjustment(accountedSize)));
  }

  // When you want to temporarily use a memory allocation that is protected
  // by the isolate's memory protection key, use this to get a utility that
  // will capture the key and allow you to run a function with the key enabled.
  // The key use case is to allow tempporary access outside of the isolate lock
  // for things like ArrayBuffer backing stores.
  MemoryProtectionKeyScope getMemoryProtectionKeyScope() {
    return MemoryProtectionKeyScope(*this);
  }

  v8::Local<v8::Context> v8Context() {
    auto context = v8Isolate->GetCurrentContext();
    KJ_ASSERT(!context.IsEmpty(), "Isolate has no currently active v8::Context::Scope");
    return context;
  }

  // Get the current Lock for the given V8 isolate. Segfaults if the isolate is not locked.
  //
  // This method is intended to be used in callbacks from V8 that pass an isolate pointer but
  // don't provide any further context. Most code should rely on the caller passing in a `Lock&`.
  static Lock& from(v8::Isolate* v8Isolate) {
    return *reinterpret_cast<Lock*>(v8Isolate->GetData(SET_DATA_LOCK));
  }

  // TODO(someday): A clang-tidy rule to enforce use of Lock::current over
  // v8::Isolate::GetCurrent would be helpful.
  static Lock& current() {
    return from(v8::Isolate::GetCurrent());
  }

  // RAII construct that reports amount of external memory to be manually attributed to
  // the isolate. When the returned ExtrernalMemoryAdjuster is dropped, the amount will
  // be subtracted from the isolate's external memory accounting. If the adjuster is
  // dropped while the isolate lock is not being held, the adjustment will be deferred
  // until the next time the lock is held. The ExternalMemoryAdjustment itself can be
  // moved and can be used to increment or decrement the amount of external memory
  // held.
  ExternalMemoryAdjustment getExternalMemoryAdjustment(int64_t amount = 0);

  // Used to save a reference to an isolate that is responsible for external memory usage.
  // getAdjustment() can be invoked at any time to create a new RAII adjustment object
  // pointing to this isolate
  kj::Arc<const ExternalMemoryTarget> getExternalMemoryTarget();

  Value parseJson(kj::ArrayPtr<const char> data);
  Value parseJson(v8::Local<v8::String> text);
  template <typename T>
  kj::String serializeJson(V8Ref<T>& value) {
    return serializeJson(value.getHandle(*this));
  }
  template <typename T>
  kj::String serializeJson(V8Ref<T>&& value) {
    // Callers expect the rvalue-reference to be consumed, and to ensure
    // that, explicitly move it into a local variable
    auto moved = kj::mv(value);
    return serializeJson(moved.getHandle(*this));
  }

  void recursivelyFreeze(Value& value);

  // ---------------------------------------------------------------------------
  // Exception-related stuff

  // Converts the KJ exception to a JS exception. If the KJ exception is a tunneled JavaScript
  // error, this reproduces the original error. If it is not a tunneled error, then it is treated
  // as an internal error: the KJ exception message is logged to stderr, and a JavaScript error
  // is returned with a generic description.
  Value exceptionToJs(kj::Exception&& exception, ExceptionToJsOptions options = {});

  JsRef<JsValue> exceptionToJsValue(kj::Exception&& exception, ExceptionToJsOptions options = {});

  // Encodes the given JavaScript exception into a KJ exception, formatting the description in
  // such a way that hopefully exceptionToJs() can reproduce something equivalent to the original
  // JavaScript error.
  kj::Exception exceptionToKj(const JsValue& exception);

  // Encodes the given JavaScript exception into a KJ exception, formatting the description in
  // such a way that hopefully exceptionToJs() can reproduce something equivalent to the original
  // JavaScript error.
  kj::Exception exceptionToKj(Value&& exception);

  // Throws a JavaScript exception. The exception is scheduled on the isolate, and then an
  // instance of `JsExceptionThrown` is thrown in C++. All places where JavaScript calls into C++
  // via JSG understand how to handle this and propagate the exception back to JavaScript.
  [[noreturn]] void throwException(Value&& exception);

  [[noreturn]] void throwException(kj::Exception&& exception, ExceptionToJsOptions options = {}) {
    throwException(exceptionToJs(kj::mv(exception), options));
  }

  [[noreturn]] void throwException(const JsValue& exception);

  // Invokes `func()` synchronously, catching exceptions. In the event of an exception,
  // `errorHandler()` will be called, passing the exception as type `jsg::Value`.
  //
  // KJ exceptions are also caught and will be converted to JS exceptions using exceptionToJs().
  //
  // Some kinds of exceptions explicitly will not be caught:
  // - Exceptions where JavaScript execution cannot continue, such as the "uncatchable exception"
  //   produced by IsolateBase::TerminateExecution().
  // - C++ exceptions other than `kj::Exception`, e.g. `std::bad_alloc`. These exceptions are
  //   assumed to be serious enough that they cannot be caught as if they were JavaScript errors,
  //   and instead unwind must continue until C++ catches them.
  //
  // func() and errorHandler() must return the same type; the value they return will be returned
  // from `tryCatch()` itself.
  template <typename Func, typename ErrorHandler>
  auto tryCatch(Func&& func,
      ErrorHandler&& errorHandler,
      // If an exception occurs, convert KJ exceptions to JS exceptions
      // using these options.
      ExceptionToJsOptions options = {}) -> decltype(func()) {
    Value error = nullptr;

    {
      // NOLINTNEXTLINE(custom-raw-v8-trycatch): the handler runs after its scope ends.
      v8::TryCatch tryCatch(v8Isolate);
      try {
        return func();
      } catch (JsExceptionThrown&) {
        // If tryCatch.HasCaught() is false, it typically means that JsExceptionThrown
        // was thrown without an exception actually being scheduled on the isolate.
        // This may happen in particular when the JsExceptionThrown was the result of
        // TerminateExecution() but V8 has since cleared the terminate flag because all
        // JavaScript call frames have been unwound. Hence, we want to treat this the
        // same as if `CanContinue()` returned false.
        // TODO(cleanup): Do more investigation, maybe explicitly check for the termination
        // flag or arrange to maintain our own separate termination flag to avoid confusion.
        if (!tryCatch.CanContinue() || !tryCatch.HasCaught() || tryCatch.Exception().IsEmpty()) {
          tryCatch.ReThrow();
          throw;
        }

        error = Value(v8Isolate, tryCatch.Exception());
      } catch (kj::Exception& e) {
        error = exceptionToJs(kj::mv(e), options);
      }
    }

    // We have to make sure the `v8::TryCatch` is off the stack before invoking `errorHandler`,
    // otherwise the same `TryCatch` will catch any exceptions the error handler throws, ugh.
    return errorHandler(kj::mv(error));
  }

  // ---------------------------------------------------------------------------
  // Promise-related stuff

  // Get a pair of a Promise<T> and a Promise<T>::Resolver that resolves the promise. You should
  // call this like:
  //
  //     auto [promise, resolver] = js.newPromiseAndResolver();
  template <typename T>
  PromiseResolverPair<T> newPromiseAndResolver();

  // Construct an immediately-resolved promise resolving to the given value.
  template <typename T>
  Promise<T> resolvedPromise(T&& value);

  // Construct an immediately-resolved promise resolving to the given value.
  Promise<void> resolvedPromise();

  // Construct an immediately-rejected promise throwing the given exception.
  template <typename T>
  Promise<T> rejectedPromise(v8::Local<v8::Value> exception);

  // Construct an immediately-rejected promise throwing the given exception.
  template <typename T>
  Promise<T> rejectedPromise(jsg::Value exception);

  // Construct an immediately-rejected promise throwing the given exception.
  template <typename T>
  Promise<T> rejectedPromise(kj::Exception&& exception, ExceptionToJsOptions options = {});

  // Like above, but return a pure-JS promise, not a typed Promise.
  JsPromise rejectedJsPromise(jsg::JsValue exception);
  JsPromise rejectedJsPromise(kj::Exception&& exception, ExceptionToJsOptions options = {});
  JsPromise resolvedJsPromise(jsg::JsValue value);

  // Like `kj::evalNow()`, but returns a jsg::Promise for the result. Synchronous exceptions are
  // caught and returned as a rejected promise.
  //
  // If an exception is caught as a result of TerminateExecution() being called, it is rethrown
  // to the caller, not encapsulated in a promise.
  //
  // Note `func` is NOT expected to take `Lock&` as a parameter, as normally func should be a lambda
  // that captures `[&]`, so will capture the caller's lock reference. Capturing the lock here is
  // allowed since `func` is invoked synchronously.
  template <class Func>
  PromiseForResult<Func, void, false> evalNow(Func&& func);

  // ---------------------------------------------------------------------------
  // Logging stuff

  inline bool areWarningsLogged() const {
    return warningsLogged;
  }

  // Emits the warning only if there is anywhere for the log to go (for instance,
  // if debug logging is enabled or the inspector is being used).
  void logWarning(kj::StringPtr message);

  // TODO(later): Add the other log variants from IoContext? eg. logWarningOnce,
  // logErrorOnce, logUncaughtException, etc.

  // ---------------------------------------------------------------------------
  // v8 Local handle related stuff
  // TODO(cleanup): Direct use of v8::Local handles is discouraged and is something we are trying
  // to move away from. However, there are still plenty of cases where we need to do so. The
  // methods here help avoid directly using v8::Isolate and serve as an interim until we can
  // eliminate direct use as much as possible.
  // Convenience methods to unwrap various types of V8 values. All of these could be done manually
  // via the V8 API, but these methods are much easier.

  v8::Local<v8::Value> v8Undefined();
  v8::Local<v8::Value> v8Null();

  v8::Local<v8::Value> v8Error(kj::StringPtr message);

  void v8Set(v8::Local<v8::Object> obj, V8Ref<v8::String>& name, Value& value);
  void v8Set(v8::Local<v8::Object> obj, kj::StringPtr name, v8::Local<v8::Value> value);
  void v8Set(v8::Local<v8::Object> obj, kj::StringPtr name, Value& value);
  v8::Local<v8::Value> v8Get(v8::Local<v8::Object> obj, kj::StringPtr name);
  v8::Local<v8::Value> v8Get(v8::Local<v8::Array> obj, uint idx);

  template <typename T>
  V8Ref<T> v8Ref(v8::Local<T> local);

  kj::String serializeJson(v8::Local<v8::Value> value);

  v8::Local<v8::String> wrapString(kj::StringPtr text);
  virtual v8::Local<v8::ArrayBuffer> wrapBytes(kj::Array<byte> data) = 0;
  // Wraps a C++ callback as a JavaScript function. Pass Once::YES if the function will be called
  // at most once; see `Once`.
  virtual v8::Local<v8::Function> wrapSimpleFunction(v8::Local<v8::Context> context,
      jsg::Function<void(const v8::FunctionCallbackInfo<v8::Value>& info)> simpleFunction,
      Once once = Once::NO) = 0;

  // A variation on wrapSimpleFunction that allows for a return value. While the wrapSimpleFunction
  // implementation passes the FunctionCallbackInfo into the called function, any call to
  // GetReturnValue().Set(...) to specify a return value will be ignored by the FunctorCallback
  // wrapper. The wrapReturningFunction variation forces the wrapper to use the version that
  // pays attention to the return value.
  virtual v8::Local<v8::Function> wrapReturningFunction(v8::Local<v8::Context> context,
      jsg::Function<v8::Local<v8::Value>(const v8::FunctionCallbackInfo<v8::Value>& info)>
          returningFunction) = 0;
  virtual v8::Local<v8::Function> wrapPromiseReturningFunction(v8::Local<v8::Context> context,
      jsg::Function<jsg::Promise<jsg::Value>(const v8::FunctionCallbackInfo<v8::Value>& info)>
          returningFunction) = 0;
  // TODO(later): See if we can easily combine wrapSimpleFunction and wrapReturningFunction
  // into one.

  virtual v8::Local<v8::Promise> wrapSimplePromise(Promise<Value> promise) = 0;

  bool toBool(v8::Local<v8::Value> value);
  virtual kj::String toString(v8::Local<v8::Value> value) = 0;
  virtual jsg::Dict<v8::Local<v8::Value>> toDict(v8::Local<v8::Value> value) = 0;
  virtual jsg::Dict<JsValue> toDict(const jsg::JsValue& value) = 0;
  virtual Promise<Value> toPromise(v8::Local<v8::Value> promise) = 0;
  virtual Promise<void> toVoidPromise(v8::Local<v8::Value> promise) = 0;

  // Looks up the TypeHandler for type T among the RESOURCE types registered with this
  // isolate via JSG_DECLARE_ISOLATE_TYPE, returning kj::none if T was not registered.
  // Request the resource type's handler as TypeHandler<jsg::Ref<T>>.
  //
  // Unlike TypeHandler parameter injection (which is only available in JSG-called
  // functions), this works anywhere a Lock is available. It is useful when C++-initiated
  // code needs to wrap a fresh resource object into its JavaScript wrapper (or unwrap a
  // JS value) outside of any JSG callback.
  //
  // Only resource types are registered: their handlers always support both wrap and
  // tryUnwrap. Value types (JSG_STRUCTs etc.) are not available here because eagerly
  // instantiating their handlers requires both directions to compile, and some structs
  // are deliberately one-directional; they continue to use parameter injection. See
  // TypeWrapper::forEachTypeHandler in type-wrapper.h.
  template <typename T>
  kj::Maybe<const TypeHandler<T>&> tryGetTypeHandler() {
    KJ_IF_SOME(handler, tryGetTypeHandlerErased(v8Isolate, typeid(TypeHandler<T>))) {
      return *static_cast<const TypeHandler<T>*>(handler);
    }
    return kj::none;
  }

  // ---------------------------------------------------------------------------
  // Setup stuff

  // Use to enable/disable dynamic code evaluation (via eval(), new Function(), or WebAssembly).
  void setAllowEval(bool allow);
  bool isEvalAllowed();

  // RAII scope that temporarily sets whether dynamic code evaluation (eval(),
  // new Function(), WebAssembly compilation) is permitted, restoring the
  // previous setting on destruction. Prefer this over paired setAllowEval()
  // calls with a hard-coded restore value: such a restore revokes permission
  // granted by an enclosing scope. For example, Wasm modules compile lazily at
  // evaluation time, which can be nested inside the worker-startup window
  // where the allow_eval_during_startup compat flag has already permitted
  // eval; that permission must survive the compilation.
  class AllowEvalScope {
   public:
    AllowEvalScope(Lock& js, bool allow);
    ~AllowEvalScope() noexcept(false);
    KJ_DISALLOW_COPY_AND_MOVE(AllowEvalScope);

   private:
    Lock& js;
    bool previous;
  };

  // Tracks whether JavaScript execution is currently disallowed so that conversions in unwrap()
  // can choose a safe, non-JS-invoking path. Prefer the RAII `DisallowJavaScriptScope` (which
  // also installs V8's hard guard) over calling this directly.
  void setDisallowJavascriptExecution(bool allow);
  bool isJavascriptExecutionDisallowed() const;

  void setCaptureThrowsAsRejections(bool capture);
  void setUsingEnhancedErrorSerialization();
  void setUsingFastJsgStruct();
  bool isUsingFastJsgStruct() const;
  bool isUsingEnhancedErrorSerialization() const;

  void setNodeJsCompatEnabled();
  void setNodeJsProcessV2Enabled();
  void setRequireReturnsDefaultExportEnabled();
  void setThrowOnUnrecognizedImportAssertion();
  bool getThrowOnUnrecognizedImportAssertion() const;
  void setWasmEsmIntegrationBuiltinsEnabled();
  bool isWasmEsmIntegrationBuiltinsEnabled() const;
  void setWasmSourceUrlSupportEnabled();
  bool isWasmSourceUrlSupportEnabled() const;
  void setImportDeferEnabled();
  bool isImportDeferEnabled() const;
  void setToStringTag();
  void setImmutablePrototype();
  void setSpecCompliantPropertyAttributes();
  void disableTopLevelAwait();

  using Logger = void(Lock&, kj::StringPtr);
  void setLoggerCallback(kj::Function<Logger>&& logger);

  using ErrorReporter = void(Lock&, kj::String, const JsValue&, const JsMessage&);
  void setErrorReporterCallback(kj::Function<ErrorReporter>&& errorReporter);

  // ---------------------------------------------------------------------------
  // Misc. Stuff

  // Sends an immediate request for full GC, this function is to ONLY be used in testing, otherwise
  // it will throw. If a need for a minor GC is needed look at the call in jsg.c++ and the
  // implementation in setup.c++. Use responsibly.
  JSG_MAY_RUN_JS void requestGcForTesting() const;

  // Like requestGcForTesting(), but sweeps cppgc the way an allocation-triggered GC would: a
  // forced GC always sweeps atomically, whereas this uses the sweeping type newCppHeap()
  // configured. It is the only way a test can observe the finalization timing production
  // actually gets, and so notice if the configuration stops being honoured. Test-only, same as
  // requestGcForTesting().
  JSG_MAY_RUN_JS void requestGcWithDefaultSweepForTesting() const;

  // Runs the given function synchronously with a v8::HandleScope on the stack.
  // If the fn returns a v8::Local<T> or v8::MaybeLocal<T> type, then
  // v8::EscapableHandleScope is used ensuring that the v8::Local<T> return
  // value is properly handled.
  auto withinHandleScope(auto&& fn) {
    using Ret = decltype(fn());
    if constexpr (IsJsValue<Ret>) {
      v8::EscapableHandleScope scope(v8Isolate);
      v8::Local<v8::Value> value = fn();
      return Ret(scope.Escape(value));
    } else if constexpr (isV8Local<Ret>()) {
      v8::EscapableHandleScope scope(v8Isolate);
      return scope.Escape(fn());
    } else if constexpr (isV8MaybeLocal<Ret>()) {
      v8::EscapableHandleScope scope(v8Isolate);
      return scope.EscapeMaybe(fn());
    } else {
      v8::HandleScope scope(v8Isolate);
      return fn();
    }
  }

  // Creates a DOMException without running JavaScript. Its stack is `stackValue` if given, or
  // else captured from the current one.
  JsObject domException(
      kj::String name, kj::String message, kj::Maybe<kj::String> stackValue = kj::none);

  struct DomExceptionInfo {
    kj::String name;
    kj::String message;
  };

  // If `value` is a DOMException, returns the name and message it was created with, which own
  // properties shadowing its attributes do not change. Does not run JavaScript.
  kj::Maybe<DomExceptionInfo> tryGetDomExceptionInfo(const JsValue& value);

  // Get the prototype object for the given C++ type (which must be a JSG_RESOURCE_TYPE).
  //
  // WARNING: A malicious script can tamper with this by overwriting the `prototype` property
  // of the class object.
  template <typename T>
  JsObject getPrototypeFor();

  // Get the FunctionTemplate for the given C++ type (which must be a JSG_RESOURCE_TYPE). Its
  // HasInstance() is the exact receiver check JSG applies to the type's own members: unlike
  // TypeHandler::tryUnwrap(), it does not accept objects that merely inherit from an instance.
  // The template is per isolate, so callers on a hot path may cache it.
  template <typename T>
  v8::Local<v8::FunctionTemplate> getTemplateFor() {
    return getTemplateFor(typeid(T));
  }

  // Get the CppHeapPointerTag range of the given JSG_RESOURCE_TYPE and its subclasses: the range
  // JSG's own member dispatch passes to Wrappable::unwrapFromShimInRangeOrAbort(). It depends on
  // every type the isolate's TypeWrapper knows, so code that cannot see the TypeWrapper gets it
  // here. Like the template, it is fixed per isolate and callers on a hot path may cache it.
  template <typename T>
  v8::CppHeapPointerTagRange getWrappableTagRangeFor() {
    return getWrappableTagRangeFor(typeid(T));
  }

  // ====================================================================================
  JsObject global() KJ_WARN_UNUSED_RESULT;
  JsValue undefined() KJ_WARN_UNUSED_RESULT;
  JsValue null() KJ_WARN_UNUSED_RESULT;
  JsBoolean boolean(bool val) KJ_WARN_UNUSED_RESULT;
  JsNumber num(double) KJ_WARN_UNUSED_RESULT;
  JsNumber num(float) KJ_WARN_UNUSED_RESULT;
  JsInt32 num(int8_t) KJ_WARN_UNUSED_RESULT;
  JsInt32 num(int16_t) KJ_WARN_UNUSED_RESULT;
  JsInt32 num(int32_t) KJ_WARN_UNUSED_RESULT;
  JsUint32 num(uint8_t) KJ_WARN_UNUSED_RESULT;
  JsUint32 num(uint16_t) KJ_WARN_UNUSED_RESULT;
  JsUint32 num(uint32_t) KJ_WARN_UNUSED_RESULT;
  JsBigInt bigInt(int64_t) KJ_WARN_UNUSED_RESULT;
  JsBigInt bigInt(uint64_t) KJ_WARN_UNUSED_RESULT;
  JsString str() KJ_WARN_UNUSED_RESULT;
  JsString str(kj::ArrayPtr<const char16_t>) KJ_WARN_UNUSED_RESULT;
  JsString str(kj::ArrayPtr<const uint16_t>) KJ_WARN_UNUSED_RESULT;
  JsString str(kj::ArrayPtr<const char>) KJ_WARN_UNUSED_RESULT;
  JsString str(kj::ArrayPtr<const kj::byte>) KJ_WARN_UNUSED_RESULT;
  JsString strIntern(kj::StringPtr) KJ_WARN_UNUSED_RESULT;
  JsString strExtern(kj::ArrayPtr<const char>) KJ_WARN_UNUSED_RESULT;
  JsString strExtern(kj::Arc<OwnedAscii>) KJ_WARN_UNUSED_RESULT;
  JsString strExtern(kj::ArrayPtr<const uint16_t>) KJ_WARN_UNUSED_RESULT;
  JsString strExtern(kj::Arc<OwnedUtf16>) KJ_WARN_UNUSED_RESULT;
  JsSymbol symbol(kj::StringPtr) KJ_WARN_UNUSED_RESULT;
  JsSymbol symbolInternal(kj::StringPtr) KJ_WARN_UNUSED_RESULT;
  JsObject obj() KJ_WARN_UNUSED_RESULT;
  JsObject obj(kj::ArrayPtr<const kj::StringPtr> keys,
      kj::ArrayPtr<jsg::JsValue> values) KJ_WARN_UNUSED_RESULT;
  JsObject objNoProto() KJ_WARN_UNUSED_RESULT;
  JsObject objNoProto(
      kj::ArrayPtr<kj::StringPtr> keys, kj::ArrayPtr<jsg::JsValue> values) KJ_WARN_UNUSED_RESULT;
  JsMap map() KJ_WARN_UNUSED_RESULT;
  JsValue error(kj::StringPtr message) KJ_WARN_UNUSED_RESULT;
  JsValue typeError(kj::StringPtr message) KJ_WARN_UNUSED_RESULT;
  JsValue rangeError(kj::StringPtr message) KJ_WARN_UNUSED_RESULT;
  JsDate date(double timestamp) KJ_WARN_UNUSED_RESULT;
  JsDate date(kj::Date date) KJ_WARN_UNUSED_RESULT;
  JsDate date(kj::StringPtr date) KJ_WARN_UNUSED_RESULT;

  // Returns a JsObject that is backed internally by a v8::External object that
  // takes ownership over the inner.
  template <typename T>
  JsObject opaque(T&& inner) KJ_WARN_UNUSED_RESULT;

  enum class AllocOption { ZERO_INITIALIZED, UNINITIALIZED };

  // Utility method to safely allocate a v8::BackingStore with allocation failure handling.
  // Throws a javascript error if allocation fails.
  //
  // IMPORTANT: This method can trigger garbage collection, which may move or invalidate V8
  // objects. Do NOT call this method while:
  // - A v8::String::ValueView is alive (it holds internal V8 heap locks)
  // - You have raw pointers to V8 heap data (e.g., from view.data8(), view.data16())
  //
  // Safe pattern: Copy V8 string data to off-heap memory FIRST (e.g., via JsString::writeInto()
  // into kj::SmallArray), THEN call allocBackingStore().
  std::unique_ptr<v8::BackingStore> allocBackingStore(
      size_t size, AllocOption init_mode = AllocOption::ZERO_INITIALIZED) KJ_WARN_UNUSED_RESULT;

  enum RegExpFlags {
    kNONE = v8::RegExp::Flags::kNone,
    kGLOBAL = v8::RegExp::Flags::kGlobal,
    kIGNORE_CASE = v8::RegExp::Flags::kIgnoreCase,
    kMULTILINE = v8::RegExp::Flags::kMultiline,
    kSTICKY = v8::RegExp::Flags::kSticky,
    kUNICODE = v8::RegExp::Flags::kUnicode,
    kDOTALL = v8::RegExp::Flags::kDotAll,
    kLINEAR = v8::RegExp::Flags::kLinear,
    kHAS_INDICES = v8::RegExp::Flags::kHasIndices,
    kUNICODE_SETS = v8::RegExp::Flags::kUnicodeSets,
  };

  JsRegExp regexp(kj::StringPtr pattern,
      RegExpFlags flags = RegExpFlags::kNONE,
      kj::Maybe<uint32_t> backtrackLimit = kj::none) KJ_WARN_UNUSED_RESULT;

  template <typename... Args>
    requires(std::assignable_from<JsValue&, Args> && ...)
  JsArray arr(const Args&... args) KJ_WARN_UNUSED_RESULT;

  JsArray arr(kj::ArrayPtr<JsValue> values) KJ_WARN_UNUSED_RESULT;

  // Create a JavaScript array from the given kj::ArrayPtr, passing each
  // item through the given transformation function to create the appropriate
  // JsValue.
  template <typename T, typename Func>
  JsArray arr(kj::ArrayPtr<T> values, Func fn) KJ_WARN_UNUSED_RESULT;

  template <typename... Args>
    requires(std::assignable_from<JsValue&, Args> && ...)
  JsSet set(const Args&... args) KJ_WARN_UNUSED_RESULT;

#define V(Name) JsSymbol symbol##Name() KJ_WARN_UNUSED_RESULT;
  JS_V8_SYMBOLS(V)
#undef V

  // Runs a microtask checkpoint, then the extra checkpoints requested by
  // requestExtraMicrotaskCheckpoint() until none is requested or execution terminates.
  //
  // V8 drops the queue when a microtask terminates execution. When an unhandledrejection listener
  // does, the microtasks queued since the last checkpoint stay queued: the caller cancels them
  // with terminateNextExecution() and another call, as IoContext does.
  JSG_MAY_RUN_JS void runMicrotasks();

  // Request an extra microtask checkpoint after the current one completes.
  void requestExtraMicrotaskCheckpoint();

  bool isEvaluatingModule();

  class ModuleEvaluationScope {
   public:
    explicit ModuleEvaluationScope(Lock& js);
    ~ModuleEvaluationScope() noexcept(false);
    KJ_DISALLOW_COPY_AND_MOVE(ModuleEvaluationScope);

   private:
    Lock& js;
  };

  // True when the underlying isolate was created in the corresponding snapshot mode.
  bool isPreparingSnapshot() const;
  bool isStartingFromSnapshot() const;

  // Throws in a zygote, which must not create a WebAssembly object, and records the attempt; see
  // IsolateBase::refuseWasmInZygote(). Call it before creating one through V8's API.
  void requireWasmObjectAllowed();

  // Sets the terminate-execution flag on the isolate so that the next time code tries to run, it
  // will be terminated. (But note that V8 only checks the flag at certain times, so it's possible
  // some code will actually execute before termination kicks in.)
  void terminateNextExecution();

  // Terminates exution immediately, forcing V8 to see the flag and react to it before returning.
  // Always throws JsExceptionThrown.
  [[noreturn]] void terminateExecutionNow();

  bool pumpMsgLoop();

  // Logs and reports the error to tail workers (if called within an request),
  // the inspector (if attached), or to KJ_LOG(Info).
  virtual void reportError(const JsValue& value) = 0;

  // Store the worker environment.
  virtual void setWorkerEnv(V8Ref<v8::Object> value) = 0;

  // Retrieve the worker environment.
  virtual kj::Maybe<V8Ref<v8::Object>> getWorkerEnv() = 0;

  // Store the worker exports.
  virtual void setWorkerExports(V8Ref<v8::Object> value) = 0;

  // Retrieve the worker exports.
  virtual kj::Maybe<V8Ref<v8::Object>> getWorkerExports() = 0;

  // Resolve an internal module namespace from the given specifier.
  // This variation can be used only for internal built-ins.
  kj::Maybe<JsObject> resolveInternalModule(kj::StringPtr specifier);

  // Resolve a user-importable built-in module namespace from the given specifier.
  // Unlike resolveInternalModule, this only searches user-importable built-ins
  // (PUBLIC_BUILTIN context), excluding internal-only modules and worker bundle
  // modules. Use this for user-facing APIs like process.getBuiltinModule() that
  // must not expose internal modules or return user bundle overrides.
  // Only valid when the new module registry is in use.
  kj::Maybe<JsObject> resolvePublicBuiltinModule(kj::StringPtr specifier);

  // Resolve a module namespace from the given specifier.
  // This variation includes modules from the worker bundle.
  kj::Maybe<JsObject> resolveModule(kj::StringPtr specifier,
      RequireEsm requireEsm = RequireEsm::NO,
      SettleTopLevelAwait settle = SettleTopLevelAwait::NO);

  // Returns the capnp::SchemaLoader for this isolate/context
  template <typename T>
  const capnp::SchemaLoader& getCapnpSchemaLoader() const {
    auto context = v8Isolate->GetCurrentContext();
    return extractInternalPointer<T, true>(
        v8Isolate, context, context->Global(), kNonResourceWrappableTagRange)
        .getSchemaLoader();
  }

 private:
#ifdef WORKERD_ASAN
  void maybeAllocGcStress();
#else
  void maybeAllocGcStress() {}
#endif

  // Mark the jsg::Lock as being disallowed from being passed as a parameter into
  // a kj promise coroutine. Note that this only blocks directly passing the Lock
  // in. Types that have the Lock included as a member field won't be caught and
  // should themselves be marked with KJ_DISALLOW_AS_COROUTINE_PARAM. Note also
  // that this would not stop someone from passing the v8::Isolate reference into
  // the coroutine and using `Lock::from(...)` to get the Lock. Don't do that.
  // jsg::Lock should NOT be used within a kj promise coroutine.
  KJ_DISALLOW_AS_COROUTINE_PARAM;
  friend class IsolateBase;
  template <typename TypeWrapper>
  friend class Isolate;

  Lock(v8::Isolate* v8Isolate);
  ~Lock() noexcept(false);

  v8::Locker locker;
  v8::Isolate::Scope isolateScope;

  void* previousData;

  bool warningsLogged;

  friend class JsObject;
  virtual kj::Maybe<Object&> getInstance(v8::Local<v8::Object> obj, const std::type_info& type) = 0;
  virtual v8::Local<v8::Object> getPrototypeFor(const std::type_info& type) = 0;
  virtual v8::Local<v8::FunctionTemplate> getTemplateFor(const std::type_info& type) = 0;
  virtual v8::CppHeapPointerTagRange getWrappableTagRangeFor(const std::type_info& type) = 0;
};

template <typename T>
inline WeakV8Ref<T> V8Ref<T>::getWeakRef(jsg::Lock& js) const {
  return getWeakRef(js.v8Isolate);
}

template <typename T>
inline kj::Maybe<v8::Local<T>> WeakV8Ref<T>::tryGetHandle(Lock& js) const {
  return tryGetHandle(js.v8Isolate);
}

template <typename T>
inline v8::Local<T> WeakV8Ref<T>::getHandle(Lock& js) const {
  return getHandle(js.v8Isolate);
}

template <typename T>
inline kj::Maybe<V8Ref<T>> WeakV8Ref<T>::tryAddRef(Lock& js) const {
  return tryAddRef(js.v8Isolate);
}

template <typename T>
inline IsolateRc<T>::IsolateRc(Lock& js, kj::Rc<T> rc)
    : isolateLiveness(rc == nullptr ? nullptr : _::getIsolateLiveness(js)),
      rc(kj::mv(rc)) {}

template <typename T>
inline IsolateRc<T> IsolateRc<T>::addRef(Lock& js) {
  if (rc != nullptr && isolateLiveness == nullptr) {
    // An unshared IsolateRc, now shared under this isolate's lock.
    isolateLiveness = _::getIsolateLiveness(js);
  }
  KJ_DASSERT(rc == nullptr || isolateLiveness->tryGetIsolate() == js.v8Isolate,
      "IsolateRc referenced under another isolate's lock");
  return IsolateRc(js, rc.addRef());
}

template <typename T, typename... Params>
inline IsolateRc<T> isolateRc(Lock& js, Params&&... params) {
  return IsolateRc<T>(js, kj::rc<T>(kj::fwd<Params>(params)...));
}

// RAII scope that forbids executing JavaScript for its lifetime. Any attempt to run JS while in
// scope — invoking a getter or callback, hitting a Proxy trap, adopting a thenable — is a fatal
// error (process abort via V8). Use this to enforce invariants where C++ relies on no user code
// running, e.g. resolving a promise with an opaque (null-prototype) value.
//
// As well as the hard V8 guard, this sets jsg's "JavaScript execution disallowed" flag so that
// jsg's own conversions take their safe, non-JS-invoking paths (see
// Lock::isJavascriptExecutionDisallowed()).
class DisallowJavaScriptScope final {
 public:
  explicit DisallowJavaScriptScope(Lock& js);
  ~DisallowJavaScriptScope() noexcept(false);
  KJ_DISALLOW_COPY_AND_MOVE(DisallowJavaScriptScope);

 private:
  Lock& js;
  v8::Isolate::DisallowJavascriptExecutionScope scope;
};

// Ensures that the given fn is run within both a handlescope and the context scope.
// The lock must be assignable to a jsg::Lock, and the context must be or be assignable
// to a v8::Local<v8::Context>. The context will be evaluated within the handle scope.
#define JSG_WITHIN_CONTEXT_SCOPE(lock, context, fn)                                                \
  (static_cast<jsg::Lock&>(lock)).withinHandleScope([&]() -> auto {                                \
    v8::Local<v8::Context> ctx = context;                                                          \
    KJ_ASSERT(!ctx.IsEmpty(), "unable to enter invalid v8::Context");                              \
    v8::Context::Scope scope(ctx);                                                                 \
    return fn(static_cast<jsg::Lock&>(lock));                                                      \
  })

// The V8StackScope is used only as a marker to prove that we are running in the V8 stack
// established by calling runInV8Stack(...)
class V8StackScope final {
 public:
  KJ_DISALLOW_COPY_AND_MOVE(V8StackScope);

 private:
  V8StackScope() = default;
  KJ_DISALLOW_AS_COROUTINE_PARAM;

  static auto runInV8StackImpl(void* pos, auto callback) __attribute__((noinline)) {
#if V8_HAS_STACK_START_MARKER
    // This currently depends on a V8 patch which hasn't been upstreamed. Note that workerd does
    // not use this patch; it's only used internally. The patch is needed in order to work around
    // oddities of our internal environment which do not apply to workerd. For workerd, V8's default
    // behavior is just fine.
    v8::StackStartMarker marker(pos);
#endif
    // We create a V8StackScope only as proof that we are running in the V8 stack.
    V8StackScope stackScope;
    return callback(stackScope);
  }

  friend auto runInV8Stack(auto callback);
};

// Ensures that a v8::StackStartMarker is allocated on the stack before calling the callback.
// This must be used, for instance, before taking an isolate lock.
// The reason why Isolate::Lock doesn't take care of this automatically is because it is often
// allocated on the heap. The purpose of using runInV8Stack is to capture the start of the stack
// range that V8 must scan when performing conservative stack-scanning garbage collection.
auto runInV8Stack(auto callback) {
  return V8StackScope::runInV8StackImpl(__builtin_frame_address(0), kj::mv(callback));
};

// =======================================================================================
// inline implementation details

template <typename T>
template <typename U>
V8Ref<U> V8Ref<T>::cast(jsg::Lock& js) {
  return js.v8Ref(getHandle(js).template As<U>());
}

template <typename T>
inline kj::Maybe<T> PropertyReflection<T>::get(Lock& js, kj::StringPtr name) {
  return get(js.v8Isolate, name);
}

template <typename T>
inline V8Ref<T> Lock::v8Ref(v8::Local<T> local) {
  return V8Ref(v8Isolate, local);
}

inline v8::Local<v8::Value> Lock::v8Undefined() {
  return v8::Undefined(v8Isolate);
}

inline v8::Local<v8::Value> Lock::v8Null() {
  return v8::Null(v8Isolate);
}

inline Data Data::addRef(jsg::Lock& js) {
  return Data(js.v8Isolate, getHandle(js));
}

template <typename T>
kj::Maybe<v8::Local<v8::Object>> Ref<T>::tryGetHandle(Lock& js) {
  return tryGetHandle(js.v8Isolate);
}

template <typename T>
inline V8Ref<T> V8Ref<T>::addRef(jsg::Lock& js) {
  return js.v8Ref(getHandle(js));
}

template <typename T>
inline HashableV8Ref<T> HashableV8Ref<T>::addRef(jsg::Lock& js) {
  return HashableV8Ref(js.v8Isolate, this->getHandle(js), identityHash);
}

template <typename T>
inline v8::Local<T> V8Ref<T>::getHandle(jsg::Lock& js) const {
  return getHandle(js.v8Isolate);
}

inline v8::Local<v8::Data> Data::getHandle(jsg::Lock& js) const {
  return getHandle(js.v8Isolate);
}

template <typename T>
inline v8::Local<v8::Context> JsContext<T>::getHandle(Lock& js) const {
  return handle.Get(js.v8Isolate);
}

inline Value SelfRef::asValue(Lock& js) const {
  return Value(js.v8Isolate, getHandle(js).As<v8::Value>());
}

namespace _ {

// Helper class for JSG_TRY / JSG_CATCH macros.
//
// Sets up a v8::TryCatch on construction and converts caught exceptions to jsg::Value.
// Handles both JsExceptionThrown (returns V8 exception directly) and kj::Exception
// (converts via Lock::exceptionToJs()).
//
// This class is an implementation detail of the JSG_TRY / JSG_CATCH macros and should
// not be used directly.
class JsgCatchScope {
 public:
  explicit JsgCatchScope(Lock& js);

  // Converts the in-flight exception to a jsg::Value and stores it.
  // Called by JSG_CATCH macro.
  void catchException(ExceptionToJsOptions options = {});

  // Returns the caught exception. Must be called after catchException().
  Value& getCaughtException() {
    return KJ_ASSERT_NONNULL(caughtException);
  }

 private:
  Lock& js;

  // Simple wrapper to work around v8::TryCatch's deleted operator new.
  struct Holder {
    // NOLINTNEXTLINE(custom-raw-v8-trycatch): catchException() destroys it before the handler.
    v8::TryCatch tryCatch;
    explicit Holder(v8::Isolate* isolate): tryCatch(isolate) {}
  };

  // We use two separate Maybe members rather than kj::OneOf<Holder, Value> because v8::TryCatch
  // has deleted copy/move constructors, making it incompatible with OneOf's internal storage.
  // The tryCatchHolder is active during the try block and released by catchException(), which
  // then populates caughtException.

  // Active during the try block, consumed by catchException().
  kj::Maybe<Holder> tryCatchHolder;

  // Populated by catchException(), returned by getCaughtException().
  kj::Maybe<Value> caughtException;
};

}  // namespace _

// JSG_TRY / JSG_CATCH macros for exception handling in JSG code.
//
// These macros provide clean exception handling that automatically converts both JavaScript
// exceptions (JsExceptionThrown) and KJ exceptions (kj::Exception) to jsg::Value. This is
// the recommended way to handle exceptions in JSG code.
//
// Usage:
//   JSG_TRY(js) {
//     someCodeThatMightThrow();
//   } JSG_CATCH(exception) {
//     // `exception` is a jsg::Value& containing the caught exception
//     return js.rejectedPromise<void>(kj::mv(exception));
//   }
//
// With ExceptionToJsOptions:
//   JSG_TRY(js) {
//     someCodeThatMightThrow();
//   } JSG_CATCH(exception, {.ignoreDetail = true}) {
//     // Handle exception with custom conversion options
//   }
//
// JSG_TRY(js): Sets up exception handling with the given jsg::Lock. The `js` parameter makes
// the isolate explicit and enables future coroutine support.
//
// JSG_CATCH(name, ...): Catches any exception and converts it to a jsg::Value. The `name`
// parameter is a user-chosen identifier that will be a `jsg::Value&` in the handler block.
// Optional ExceptionToJsOptions can be passed as a second argument.
//
// IMPORTANT: The code block following JSG_CATCH is NOT a true catch handler:
// - You CANNOT rethrow with `throw` (there is no current exception)
//
// To rethrow the exception, use: js.throwException(kj::mv(exception));

// Since we have two macros -- JSG_TRY and JSG_CATCH -- which must both access the same state,
// we use a hard-coded variable name. This causes benign shadowing in nested JSG_TRY/JSG_CATCHes,
// so we disable shadowing warnings. The `_jsg` prefix makes name collision unlikely.
//
// The `if` that holds the catch scope has an unbraced `try` statement as its body and an `else`
// supplied by JSG_CATCH, so clang-tidy sees inconsistent braces in every JSG_TRY expansion.
#define JSG_TRY(js)                                                                                \
  KJ_SILENCE_SHADOWING_BEGIN                                                                       \
  /* NOLINTNEXTLINE(readability-inconsistent-ifelse-braces) */                                     \
  if (::workerd::jsg::_::JsgCatchScope _jsgTryCatch(js); true) try KJ_SILENCE_SHADOWING_END

#define JSG_CATCH(exception, ...)                                                                  \
  catch (...) {                                                                                    \
    _jsgTryCatch.catchException(__VA_ARGS__);                                                      \
    goto KJ_UNIQUE_NAME(_jsgTryCatchHandler);                                                      \
  }                                                                                                \
  else KJ_UNIQUE_NAME(_jsgTryCatchHandler)                                                         \
      : if (auto& exception = _jsgTryCatch.getCaughtException(); false) {}                         \
  else

}  // namespace workerd::jsg

// clang-format off
// These includes are needed for the JSG type glue macros to work.
#include "promise.h"
#include "modules.h"
#include "resource.h"
// JSG has very entrenched include cycles
// NOLINTNEXTLINE(misc-header-include-cycle)
#include "jsvalue.h"
// clang-format on

// The main JSG API no longer depends on the Type Wrapper, but to avoid extensive changes in
// external code using JSG we still want it to be available when including jsg.h. This technically
// violates Bazel's encapsulation philosophy (type-wrapper.h should not be visible from jsg.h), so
// we only make jsg.h available for external code as part of the main jsg target including type-wrapper.h.
#ifndef JSG_IMPLEMENTATION
#include <workerd/jsg/type-wrapper.h>
#endif  // JSG_IMPLEMENTATION
