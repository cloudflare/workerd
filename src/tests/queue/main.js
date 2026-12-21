// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Entry point for the queue suite. Re-exports are explicit (not `export *`)
// so a name collision between modules is a load-time SyntaxError instead of a
// silently dropped test.

import { fetch } from 'backend';

export default { fetch };

export {
  prototypeShape,
  internalSymbols,
  constructorShape,
  stringTags,
  serialization,
  wrongReceivers,
} from 'api-surface';

export { sequenceConversion } from 'sequence';

export {
  contentTypeErrors,
  serializerErrors,
  argumentOrder,
  delaySeconds,
  defaultFormat,
  resolvedValues,
  responseErrors,
  bytesBodies,
  bufferDetachment,
  textBodies,
  optionValues,
  requestHeaders,
  timestamps,
} from 'calls';
