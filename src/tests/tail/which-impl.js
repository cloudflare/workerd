// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Which implementation this cell runs, and the compat flags and autogate
// the suite branches on. A cell says which implementation it is meant to
// run through its USING_TS_IMPL binding, since user code can't read
// autogates.

import { env } from 'cloudflare:workers';

export const usingTsImpl = env.USING_TS_IMPL === true;

const flags = globalThis.Cloudflare.compatibilityFlags;

// Symbol.toStringTag on the runtime's classes.
export const setToStringTag = flags['set_tostring_tag'] === true;

// Event's attributes are accessors of Event.prototype rather than own data
// properties of each event.
export const gettersOnPrototype =
  flags['workers_api_getters_setters_on_prototype'] === true;

// An exception's name is the thrown Error's own, where the handler set one,
// rather than its class's.
export const enhancedErrorSerialization =
  flags['enhanced_error_serialization'] === true;

// A struct's absent optional property is present and undefined.
export const fastJsgStruct = flags['enable_fast_jsg_struct'] === true;

// Whether Event is the TypeScript class of the TS_EVENT_TARGET autogate,
// which the @all-autogates variant turns on. No binding says which variant
// runs, so this reads Event's source text.
export const usingTsEventTarget = !Function.prototype.toString
  .call(Event)
  .includes('[native code]');
