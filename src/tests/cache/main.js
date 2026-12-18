// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the cache suite. The worker is its own cacheApiOutbound:
// fetch() is the cache (backend.js). Re-exports are explicit (not
// `export *`) so a name collision between modules is a load-time SyntaxError
// instead of a silently dropped test.

import { fetch } from 'backend';

export default { fetch };

export {
  nativeMethods,
  prototypeShape,
  internalSymbols,
  constructorShape,
  stringTags,
  serialization,
  wrongReceivers,
  streamsImplementation,
  cellFlags,
} from 'api-surface';

export {
  cachesGlobal,
  cacheStorageOpen,
  unimplementedMembers,
  outsideRequestCalls,
} from 'storage';

export {
  matchRequests,
  matchMethods,
  matchAnswers,
  matchDecodesBody,
  matchErrors,
} from 'match';

export {
  putRequests,
  putAnswers,
  putErrors,
  putCheckOrder,
  putOfErroringBody,
  putDisturbsBody,
  putEncodesBody,
  putOfMatchedBody,
} from 'put';

export {
  deleteRequests,
  deleteOptions,
  deleteAnswers,
  deleteErrors,
} from 'delete';
