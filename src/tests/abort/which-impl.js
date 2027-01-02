// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Which implementation this cell runs, and the compat flags the suite
// branches on. The implementation is selected by autogates, which user code
// cannot read, so each cell says which one it is meant to run through its
// USING_TS_IMPL binding.
import { env } from 'cloudflare:workers';

export const usingTsImpl = env.USING_TS_IMPL === true;

// Whether EventTarget is the TypeScript one (TS_EVENT_TARGET), which the
// C++ cells' @all-autogates variant turns on: a TypeScript class's source
// text is not [native code].
export const tsEventTarget = !Function.prototype.toString
  .call(EventTarget)
  .includes('[native code]');

const flags = globalThis.Cloudflare.compatibilityFlags;

// aborted and reason are accessors of AbortSignal.prototype, and signal one
// of AbortController.prototype, rather than own properties of each object.
export const gettersOnPrototype =
  flags['workers_api_getters_setters_on_prototype'] === true;

// Web IDL's lengths, and named accessors.
export const specCompliantPropertyAttributes =
  flags['spec_compliant_property_attributes'] === true;

// The constructors' `prototype` is read-only.
export const immutablePrototypes = flags['immutable_api_prototypes'] === true;

// [object AbortSignal] and [object AbortController].
export const setToStringTag = flags['set_tostring_tag'] === true;

// A listener's exception is reported, rather than thrown out of abort().
export const specCompliantDispatchExceptions =
  flags['spec_compliant_dispatch_exceptions'] === true;

// Whether an Error reason's own properties are read as a structured clone
// reads them, under which a throwing getter's exception does not escape.
export const enhancedErrorSerialization =
  flags['enhanced_error_serialization'] === true;

// A signal can be sent over JS RPC.
export const abortSignalRpc = flags['enable_abortsignal_rpc'] === true;

// AbortSignal.prototype has the test-only methods.
export const experimental = flags['experimental'] === true;
