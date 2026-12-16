'use strict';

// Secondary bootstrap. To be run after restoring the snapshot.
// This section must install the stuff that is compat-flag dependent.
//
// There are several pseudo-globals available in this script:
// - `globalThis`: the global object of the context being initialized.
// - `nativeOps`: returns the native ops of a name (see per_isolate-env.d.ts),
//   among them `nativeOps('bootstrap').getCompatFlags()`, which returns an
//   object mapping each compatibility flag to whether it is enabled for the
//   context.
// - `autogates`: an object containing autogates enabled for the context.
// - `require`: a function to load other per-isolate bootstrap scripts.
// - `module`: the commonjs-style module object for this script, used for exporting values
// - `exports`: the commonjs-style exports object for this script, used for exporting values
// - `primordials`: an object containing references to built-in methods and constructors,
//   used to prevent prototype pollution

// Everything installed here is intentionally not included in the zygote
// snapshot.

import type { NavigatorExports } from './navigator';
import type { TimersExports } from './timers';

const { EventTarget, ObjectDefineProperties, ObjectGetPrototypeOf } =
  primordials;

const { defineLazyDataProperty } = nativeOps('bootstrap');

const compatFlags = nativeOps('bootstrap').getCompatFlags();

// The bootstrap classes carry Symbol.toStringTag whatever set_tostring_tag
// says (see markAsRuntimeClass()). This takes it off those loaded here.
const { removeToStringTagUnlessFlagged } = require('runtime-class');

const globalPrototype = ObjectGetPrototypeOf(globalThis) as object;

// main.ts installed performance.now() and performance.timeOrigin.
require('performance/now').nameGetterIfFlagged();

// EventTarget, a nested type of WorkerGlobalScope, is on that prototype
// whatever the flags. Under spec_compliant_property_attributes it is also
// defined as JSG_NESTED_TYPE would define it on the leaf global scope: on the
// global scope's prototype, with all three attributes true, and as an own
// property of the global, non-enumerable per Web IDL. JSG cannot do this
// itself, since V8's FunctionTemplate::Inherit() does not propagate the parent
// type's instance-template properties.
if (compatFlags['spec_compliant_property_attributes']) {
  ObjectDefineProperties(globalPrototype, {
    __proto__: null,
    EventTarget: {
      __proto__: null,
      configurable: true,
      enumerable: true,
      writable: true,
      value: EventTarget,
    },
  });
  ObjectDefineProperties(globalThis, {
    __proto__: null,
    EventTarget: {
      __proto__: null,
      configurable: true,
      enumerable: false,
      writable: true,
      value: EventTarget,
    },
  });
}

if (
  autogates['ts-web-streams'] ||
  compatFlags['typescript_implemented_streams']
) {
  const {
    installWebStreams,
    maybeInstallWebFileSystemStreams,
    maybeInstallDrainingReader,
  } = require('webstreams/installer');
  // Under the ts-web-streams autogate, main.ts has already installed the
  // streams; installWebStreams() does nothing the second time.
  installWebStreams();
  require('webstreams/streams').removeToStringTagsUnlessFlagged();
  maybeInstallWebFileSystemStreams();
  maybeInstallDrainingReader();
}

// MessageChannel and MessagePort are loaded on first use, since few Workers
// use them: through the globals defined here, or through
// cloudflare-internal:messagechannel (MessageChannelModule in
// api/messagechannel.h), which node:worker_threads uses. Whichever comes first
// loads the module; the other finds it in the require() cache.
if (compatFlags['expose_global_message_channel']) {
  const specifier = 'messagechannel/messagechannel';
  // Defined as JSG_NESTED_TYPE defines a global class: always on the global
  // scope's prototype, with all three attributes true, and under
  // spec_compliant_property_attributes also as own properties of the global,
  // non-enumerable per Web IDL. Each is a lazy data property, an ordinary data
  // property once read.
  defineLazyDataProperty(globalPrototype, 'MessageChannel', specifier, true);
  defineLazyDataProperty(globalPrototype, 'MessagePort', specifier, true);
  if (compatFlags['spec_compliant_property_attributes']) {
    defineLazyDataProperty(globalThis, 'MessageChannel', specifier, false);
    defineLazyDataProperty(globalThis, 'MessagePort', specifier, false);
  }
}

// The TypeScript TextDecoder replaces the C++ one on the global, keeping the
// property's place. Installed before EventSource and URL below so they capture
// whichever TextDecoder is active directly from globalThis. The C++ class stays
// registered for primordials.ts, which captures it before main.ts runs. The
// module reads the flags as it loads.
if (autogates['ts-text-decoder']) {
  const { TextDecoder } = require('text-decoder');
  removeToStringTagUnlessFlagged(TextDecoder.prototype);
  ObjectDefineProperties(globalPrototype, {
    __proto__: null,
    TextDecoder: {
      __proto__: null,
      configurable: true,
      enumerable: true,
      writable: true,
      value: TextDecoder,
    },
  });
  if (compatFlags['spec_compliant_property_attributes']) {
    ObjectDefineProperties(globalThis, {
      __proto__: null,
      TextDecoder: {
        __proto__: null,
        configurable: true,
        enumerable: false,
        writable: true,
        value: TextDecoder,
      },
    });
  }
}

// EventSource is always a global. Its module captures built-ins off
// globalThis, the streams reader and TextDecoder among them, so it is loaded
// here, before any user code can patch them, and after the streams and
// TextDecoder installs above. It reads the flags as it loads, so it cannot load
// in main.ts. Installed as JSG_NESTED_TYPE installs a global class: on the
// global scope's prototype, with all three attributes true, and under
// spec_compliant_property_attributes also as an own property of the global,
// non-enumerable per Web IDL.
{
  const { EventSource } = require('eventsource/eventsource');
  removeToStringTagUnlessFlagged(EventSource.prototype);
  ObjectDefineProperties(globalPrototype, {
    __proto__: null,
    EventSource: {
      __proto__: null,
      configurable: true,
      enumerable: true,
      writable: true,
      value: EventSource,
    },
  });
  if (compatFlags['spec_compliant_property_attributes']) {
    ObjectDefineProperties(globalThis, {
      __proto__: null,
      EventSource: {
        __proto__: null,
        configurable: true,
        enumerable: false,
        writable: true,
        value: EventSource,
      },
    });
  }
}

// TextEncoder, installed as JSG_NESTED_TYPE installs a global class: on the
// global scope's prototype, with all three attributes true, and under
// spec_compliant_property_attributes also as an own property of the global,
// non-enumerable per Web IDL. The module reads the flags as it loads.
{
  const { TextEncoder } = require('text-encoder');
  removeToStringTagUnlessFlagged(TextEncoder.prototype);
  ObjectDefineProperties(globalPrototype, {
    __proto__: null,
    TextEncoder: {
      __proto__: null,
      configurable: true,
      enumerable: true,
      writable: true,
      value: TextEncoder,
    },
  });
  if (compatFlags['spec_compliant_property_attributes']) {
    ObjectDefineProperties(globalThis, {
      __proto__: null,
      TextEncoder: {
        __proto__: null,
        configurable: true,
        enumerable: false,
        writable: true,
        value: TextEncoder,
      },
    });
  }
}

// URL and URLSearchParams, installed as WebIDL installs an interface: own,
// non-enumerable properties of the global, and not on its prototype. The
// module reads the flags as it loads, the url_standard backend among them.
{
  const {
    URL,
    URLSearchParams,
    URLSearchParamsIteratorPrototype,
  } = require('url/url');
  // The C++ bridge's functions, which it finds already loaded.
  require('url/cpp_exports');
  removeToStringTagUnlessFlagged(URL.prototype);
  removeToStringTagUnlessFlagged(URLSearchParams.prototype);
  removeToStringTagUnlessFlagged(URLSearchParamsIteratorPrototype);
  ObjectDefineProperties(globalThis, {
    __proto__: null,
    URL: {
      __proto__: null,
      configurable: true,
      enumerable: false,
      writable: true,
      value: URL,
    },
    URLSearchParams: {
      __proto__: null,
      configurable: true,
      enumerable: false,
      writable: true,
      value: URLSearchParams,
    },
  });
}

// URLPattern, installed as URL is. The module reads the flags as it loads,
// the urlpattern_standard parser among them.
{
  const { URLPattern } = require('urlpattern/urlpattern');
  removeToStringTagUnlessFlagged(URLPattern.prototype);
  ObjectDefineProperties(globalThis, {
    __proto__: null,
    URLPattern: {
      __proto__: null,
      configurable: true,
      enumerable: false,
      writable: true,
      value: URLPattern,
    },
  });
}

// main.ts installed the TypeScript timers, which take on here what JSG does
// under the flags, such as the functions' lengths. Under nodejs_compat_v2,
// setImmediate() and clearImmediate() replace the C++ methods, which
// global-scope.h then leaves out, installed as JSG_METHOD installs those: on
// the global scope's prototype, with all three attributes true.
if (autogates['ts-timers']) {
  const {
    setImmediate,
    clearImmediate,
    applyCompatFlags,
  }: TimersExports = require('timers');
  applyCompatFlags();
  if (compatFlags['nodejs_compat_v2']) {
    ObjectDefineProperties(globalPrototype, {
      __proto__: null,
      setImmediate: {
        __proto__: null,
        configurable: true,
        enumerable: true,
        writable: true,
        value: setImmediate,
      },
      clearImmediate: {
        __proto__: null,
        configurable: true,
        enumerable: true,
        writable: true,
        value: clearImmediate,
      },
    });
  }
}

// atob() and btoa(), installed as JSG_METHOD installs a method, with the same
// attributes whatever the flags: on the global scope's prototype, with all
// three true, btoa first. The module reads the flags as it loads.
{
  const { atob, btoa } = require('atob-btoa');
  ObjectDefineProperties(globalPrototype, {
    __proto__: null,
    btoa: {
      __proto__: null,
      configurable: true,
      enumerable: true,
      writable: true,
      value: btoa,
    },
    atob: {
      __proto__: null,
      configurable: true,
      enumerable: true,
      writable: true,
      value: atob,
    },
  });
}

// The `navigator` global, a writable, enumerable, configurable own data
// property of the global. Under the ts-navigator autogate, it and the
// TypeScript Navigator replace the C++ ones, which global-scope.h then leaves
// out, and the navigator is made here, as the context is created: `Navigator`
// is where JSG_NESTED_TYPE puts a class, and under
// spec_compliant_property_attributes also a non-enumerable own property of
// the global. The module reads the flags as it loads.
if (compatFlags['global_navigator']) {
  if (autogates['ts-navigator']) {
    const {
      Navigator,
      createNavigator,
    }: NavigatorExports = require('navigator');
    removeToStringTagUnlessFlagged(Navigator.prototype);
    ObjectDefineProperties(globalThis, {
      __proto__: null,
      navigator: {
        __proto__: null,
        configurable: true,
        enumerable: true,
        writable: true,
        value: createNavigator(),
      },
    });
    ObjectDefineProperties(globalPrototype, {
      __proto__: null,
      Navigator: {
        __proto__: null,
        configurable: true,
        enumerable: true,
        writable: true,
        value: Navigator,
      },
    });
    if (compatFlags['spec_compliant_property_attributes']) {
      ObjectDefineProperties(globalThis, {
        __proto__: null,
        Navigator: {
          __proto__: null,
          configurable: true,
          enumerable: false,
          writable: true,
          value: Navigator,
        },
      });
    }
  } else {
    // The C++ Navigator, whose class global-scope.h registers as a nested
    // type under the same flag. A lazy data property, as
    // JSG_LAZY_INSTANCE_PROPERTY defined it: native-globals.ts makes the
    // instance on the first read, so a Worker that never reads it does not
    // pay for it.
    defineLazyDataProperty(globalThis, 'navigator', 'native-globals', true);
  }
}

// WorkerEntrypoint, DurableObject and WorkflowEntrypoint replace the C++
// classes, which workers-module.h then leaves out. They are no globals:
// the runtime reads them from the module's exports, for
// cloudflare-internal:workers (EntrypointsModule) and
// api::getEntrypointClasses(). The module reads the flags as it loads.
if (autogates['ts-rpc-entrypoints']) {
  require('entrypoints');
}

// Internal-only: a cloneable class for testing the serialization protocol
// (serialization.ts), such as over RPC. Gated by an experimental flag that
// may never lose its experimental annotation.
if (compatFlags['expose_serialization_test_class']) {
  const { CloneableTestBox } = require('testing/cloneable-test-box');
  ObjectDefineProperties(globalThis, {
    __proto__: null,
    CloneableTestBox: {
      __proto__: null,
      configurable: true,
      enumerable: false,
      writable: true,
      value: CloneableTestBox,
    },
  });
}

if (compatFlags['nodejs_compat_v2']) {
  // `Buffer` and `process` are lazy data properties of the global, writable,
  // enumerable and configurable, as JSG_INSTANCE_PROPERTY's native data
  // properties were. node-globals.ts resolves each one's module when that
  // global is first read.
  defineLazyDataProperty(globalThis, 'Buffer', 'node-globals', true);
  defineLazyDataProperty(globalThis, 'process', 'node-globals', true);
  ObjectDefineProperties(globalThis, {
    __proto__: null,
    global: {
      __proto__: null,
      configurable: true,
      enumerable: true,
      writable: true,
      value: globalThis,
    },
  });
}
