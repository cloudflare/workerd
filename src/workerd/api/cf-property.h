// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// Common functionality to manage cf headers and properties.

#include <workerd/jsg/jsg.h>

namespace workerd::api {

// A holder for Cf header property value.
// The string header is parsed on demand and the parsed value cached.
class CfProperty {

 public:
  KJ_DISALLOW_COPY(CfProperty);

  explicit CfProperty() {}
  CfProperty(decltype(nullptr)) {}
  CfProperty(CfProperty&&) = default;
  CfProperty& operator=(CfProperty&&) = default;

  explicit CfProperty(kj::Maybe<kj::StringPtr> unparsed);

  explicit CfProperty(jsg::Lock& js, const jsg::JsObject& object);

  explicit CfProperty(kj::Maybe<jsg::JsRef<jsg::JsObject>>&& parsed);

  // The methods below throw a TypeError if the property came from cloneFrom() and isn't an object.

  // Get parsed value
  jsg::Optional<jsg::JsObject> get(jsg::Lock& js);

  // Get parsed value as a global ref
  jsg::Optional<jsg::JsRef<jsg::JsObject>> getRef(jsg::Lock& js);

  // Serialize to string. Throws a TypeError if the result isn't a JSON object.
  kj::Maybe<kj::String> serialize(jsg::Lock& js);

  // Clone by deep cloning parsed v8 object (if any). Throws a TypeError if the object doesn't
  // serialize to a JSON object, for example because the application gave it a toJSON() method.
  CfProperty deepClone(jsg::Lock& js);

  // Make a CfProperty from a deep clone of an object that the application passed as `cf`. If the
  // object doesn't serialize to a JSON object, this succeeds, and using the result throws. Deployed
  // Workers may construct a Request or Response with such a `cf` and never use it.
  static CfProperty cloneFrom(jsg::Lock& js, jsg::JsObject object);

  void visitForGc(jsg::GcVisitor& visitor);

  JSG_MEMORY_INFO(CfProperty) {
    KJ_IF_SOME(v, value) {
      KJ_SWITCH_ONEOF(v) {
        KJ_CASE_ONEOF(str, kj::String) {
          tracker.trackField("value", str);
        }
        KJ_CASE_ONEOF(obj, jsg::JsRef<jsg::JsObject>) {
          tracker.trackField("value", obj);
        }
        KJ_CASE_ONEOF_DEFAULT {}
      }
    }
  }

 private:
  // The application passed an object whose JSON value is not an object.
  struct NotAnObject {};

  kj::Maybe<kj::OneOf<kj::String, jsg::JsRef<jsg::JsObject>, NotAnObject>> value;
};

}  // namespace workerd::api
