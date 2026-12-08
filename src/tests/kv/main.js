// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the KV suite. Re-exports are explicit (not `export *`) so
// a name collision between modules is a load-time SyntaxError instead of a
// silently dropped test.

export { outsideRequest } from 'global-scope';

export { wireFormat } from 'wire';

export {
  bindingIdentity,
  ownProperties,
  prototypeChain,
  methodShape,
  constructorShape,
  stringTags,
  inspectOutput,
  methodsAreReplaceable,
} from 'api-surface';

export {
  wrongReceivers,
  receiverCheckedBeforeArguments,
  detachedMethods,
} from 'receiver';

export { serialization } from 'serialization';

export {
  getKeyConversion,
  getWithMetadataKeyConversion,
  putKeyConversion,
  deleteKeyConversion,
  getOptionsConversion,
  bulkGetOptionsConversion,
  putValueConversion,
  putOptionsConversion,
  listOptionsConversion,
  conversionOrder,
} from 'arguments';
