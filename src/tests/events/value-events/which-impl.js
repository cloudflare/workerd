// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Which implementation this cell runs, and the compat flags the suite
// branches on. The implementation is selected by an autogate, which user
// code cannot read, so each cell says which one it is meant to run through
// its USING_TS_IMPL binding.
import { env } from 'cloudflare:workers';

export const usingTsImpl = env.USING_TS_IMPL === true;

const flags = globalThis.Cloudflare.compatibilityFlags;

// isTrusted is an own property of each event, currentTarget is null outside
// dispatch, and returnValue has a setter.
export const pedanticWpt = flags['pedantic_wpt'] === true;

// Accessors have Web IDL's names and lengths, the constructors their
// required argument counts, and the constants are non-configurable.
export const specCompliantPropertyAttributes =
  flags['spec_compliant_property_attributes'] === true;

// The constructors' `prototype` is read-only.
export const immutablePrototypes = flags['immutable_api_prototypes'] === true;

// Event's attributes are accessors of Event.prototype, not own properties
// of each event.
export const gettersOnPrototype =
  flags['workers_api_getters_setters_on_prototype'] === true;

// Each class's prototype has a Symbol.toStringTag.
export const setToStringTag = flags['set_tostring_tag'] === true;

// A value of the wrong type for a member that may be null is a TypeError,
// rather than null.
export const dontSubstituteNull =
  flags['dont_substitute_null_on_type_error'] === true;

// A WebSocket's binary messages are Blobs, not ArrayBuffers.
export const standardBinaryType =
  flags['websocket_standard_binary_type'] === true;
