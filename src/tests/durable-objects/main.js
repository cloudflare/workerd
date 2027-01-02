// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the Durable Object namespace suite. Re-exports are explicit
// (not `export *`) so a name collision between modules is a load-time
// SyntaxError instead of a silently dropped test.

export { Counter, Child, Other } from 'objects';

export { outsideRequest, globals } from 'global-scope';

export {
  namespaceIdentity,
  namespaceShape,
  namespaceConstructor,
  namespaceReceivers,
} from 'namespace-surface';

export {
  idFromNameConversion,
  idFromStringConversion,
  newUniqueIdConversion,
  getConversion,
  getByNameConversion,
  getExistingConversion,
  jurisdictionConversion,
  conversionOrder,
  optionsReachStub,
} from 'arguments';

export {
  idShape,
  idMutation,
  idMethods,
  idConstructor,
  stubId,
  ctxId,
  facetIds,
} from 'id';

export {
  loopbackShape,
  loopbackCall,
  loopbackNamespaceMethods,
  loopbackArgumentErrors,
  persistentStubs,
  loopbackFacets,
} from 'loopback';

export { serialization } from 'serialization';

export {
  implementation,
  inspectOptions,
  methodsAreReplaceable,
  idPropertiesAreNotRead,
  detachedMethods,
  receiverCheckedBeforeArguments,
  lookAlikes,
  encodedNames,
  falsyValues,
  stringCoercion,
  optionBags,
  otherNamespaceReceivers,
  idsCrossContexts,
  storedBindings,
  constructorTricks,
} from 'hostile';

export { pollutedPrototypes } from 'polluted';
