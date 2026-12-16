'use strict';

// The values of the `Buffer` and `process` globals under nodejs_compat_v2.
// main-post.ts defines each global as a lazy data property naming this
// module, so this module loads when the first of them is read. Each getter
// below runs when its own global is first read, so reading `Buffer` does not
// resolve the process module, nor `process` node:buffer. V8 then replaces the
// global with a data property holding the value, which a startup snapshot
// carries like any other. A read that throws leaves the global lazy, so the
// next read tries again.

const { getBuffer, getProcess } = nativeOps('globals');

// The exports that main-post.ts names: the values of the globals.
module.exports = {
  get Buffer(): unknown {
    return getBuffer();
  },
  get process(): unknown {
    return getProcess();
  },
};
