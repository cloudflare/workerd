'use strict';

// The values of the globals that are still instances of C++ classes:
// `crypto`, `caches`, `scheduler`, `performance` and `Cloudflare`, which
// main.ts defines, and `navigator`, which main-post.ts defines under
// global_navigator. Each is a lazy data property naming this module, so this
// module loads when the first of them is read. Each getter below runs when
// its own global is first read, so reading one global does not create the
// others' values. Under the ts-scheduler, ts-cloudflare-global and
// ts-navigator autogates, the TypeScript `scheduler`, `Cloudflare` and
// `navigator` replace the C++ ones, and this module does not make them.

// TODO(soon): Remove each global from here, and its native op, as its class
// moves to TypeScript.
const {
  getCrypto,
  getCaches,
  getScheduler,
  getPerformance,
  getCloudflare,
  getNavigator,
} = nativeOps('globals');

// The exports that main.ts names: the values of the globals.
module.exports = {
  get crypto(): object {
    return getCrypto();
  },
  get caches(): object {
    return getCaches();
  },
  get scheduler(): object {
    return getScheduler();
  },
  get performance(): object {
    return getPerformance();
  },
  get Cloudflare(): object {
    return getCloudflare();
  },
  get navigator(): object {
    return getNavigator();
  },
};
