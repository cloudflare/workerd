// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import {
  constants,
  kMaxLength,
  kStringMaxLength,
  Buffer,
  SlowBuffer,
  isAscii,
  isUtf8,
  transcode,
  INSPECT_MAX_BYTES,
  setInspectMaxBytes,
  resolveObjectURL,
} from 'node-internal:internal_buffer';

const atob = globalThis.atob.bind(globalThis);
const btoa = globalThis.btoa.bind(globalThis);
const Blob = globalThis.Blob;
const File = globalThis.File;

export {
  atob,
  btoa,
  constants,
  kMaxLength,
  kStringMaxLength,
  Blob,
  Buffer,
  File,
  SlowBuffer,
  isAscii,
  isUtf8,
  transcode,
  INSPECT_MAX_BYTES,
  resolveObjectURL,
};

export default {
  atob,
  btoa,
  constants,
  kMaxLength,
  kStringMaxLength,
  Blob,
  Buffer,
  File,
  SlowBuffer,
  isAscii,
  isUtf8,
  transcode,
  // As in Node.js, assigning buffer.INSPECT_MAX_BYTES changes how many
  // bytes util.inspect() prints for a Buffer.
  get INSPECT_MAX_BYTES(): number {
    return INSPECT_MAX_BYTES;
  },
  set INSPECT_MAX_BYTES(val: unknown) {
    setInspectMaxBytes(val);
  },
  resolveObjectURL,
};
