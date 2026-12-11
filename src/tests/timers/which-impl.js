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

// Function lengths count the required arguments.
export const specCompliantPropertyAttributes =
  flags['spec_compliant_property_attributes'] === true;

// setImmediate() and clearImmediate() are globals.
export const nodeJsCompatV2 = flags['nodejs_compat_v2'] === true;

// JSG takes an argument of the wrong type for clearImmediate()'s optional
// Immediate as null, unless dont_substitute_null_on_type_error is set.
export const substituteNullOnTypeError =
  flags['dont_substitute_null_on_type_error'] !== true;
