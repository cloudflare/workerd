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

const {
  ObjectDefineProperties,
  ObjectDefineProperty,
  ObjectGetPrototypeOf,
  TypeError,
} = primordials;

const { defineLazyDataProperty, defineNativeDataProperty } =
  nativeOps('bootstrap');

const compatFlags = nativeOps('bootstrap').getCompatFlags();

// The bootstrap classes carry Symbol.toStringTag whatever set_tostring_tag
// says (see markAsRuntimeClass()). This takes it off those loaded here.
const { removeToStringTagUnlessFlagged } = require('runtime-class');

const globalPrototype = ObjectGetPrototypeOf(globalThis) as object;

// Captures the runtime's classes and their methods, which the scripts loaded
// below and later use, before anything here installs a class on the global or
// any user code runs.
require('runtime-primordials');

// main.ts installed performance.now() and performance.timeOrigin.
require('performance/now').nameGetterIfFlagged();

// The classes of the global scope that are still C++: the nested types of
// GlobalNestedTypes (api/global-scope.h), whatever the flags. Each is
// installed below, as the flags say, where JSG_NESTED_TYPE on the global
// scope installed it. per-isolate-bootstrap-test.c++ fails if no flags
// install one.
// TODO(soon): Remove each class from here, and from GlobalNestedTypes, as it
// moves to TypeScript.
const globalNestedTypes = nativeOps('globals').getGlobalNestedTypes();

// Defines each class of GlobalNestedTypes that `names` names as a data
// property of `target`, writable and configurable, and enumerable if
// `enumerable` is true.
function defineGlobalNestedTypes(
  target: object,
  names: readonly string[],
  enumerable: boolean
): void {
  for (let i = 0; i < names.length; i++) {
    const name = names[i] as string;
    const value = globalNestedTypes[name];
    if (typeof value !== 'function') {
      throw new TypeError(`GlobalNestedTypes has no class named ${name}`);
    }
    ObjectDefineProperty(target, name, {
      __proto__: null,
      configurable: true,
      enumerable,
      writable: true,
      value,
    } as PropertyDescriptor);
  }
}

// Installs the classes of GlobalNestedTypes that `names` names as
// JSG_NESTED_TYPE installed them: on the global scope's prototype, with all
// three attributes true, and under spec_compliant_property_attributes also as
// own properties of the global, non-enumerable per Web IDL.
function installGlobalNestedTypes(names: readonly string[]): void {
  defineGlobalNestedTypes(globalPrototype, names, true);
  if (compatFlags['spec_compliant_property_attributes']) {
    defineGlobalNestedTypes(globalThis, names, false);
  }
}

// ====
// TODO(soon): Note that this is not the final state of main.ts and main-post.ts.
// Because the JSG_RESOURCE_TYPE macros for each of the classes below can be
// dependent on compat flags, we have to initialize the classes here in
// main-post since the constructed FunctionTemplate is compat flag dependent.
// Ultimately, however, we want to front load the snapshot with as much as
// possible in main.ts and mutate as necessary in main-post.ts once the compat
// flags are known. That will require additional refactoring that will happen
// in follow up changes.
// ====

// The C++ classes the global scope has whatever the flags, in the order
// GlobalNestedTypes lists them. EventTarget is on WorkerGlobalScope.prototype,
// with all three attributes true, and under
// spec_compliant_property_attributes also installed as the others are, as
// JSG_NESTED_TYPE installed the classes of the leaf global scope. The
// TypeScript classes installed below replace some of them.
//
// JSG builds the global's prototype chain from separate templates, so the
// global's WorkerGlobalScope prototype is not the prototype of the
// WorkerGlobalScope class installed below. JSG_NESTED_TYPE put EventTarget on
// both, and so does this.
defineGlobalNestedTypes(
  ObjectGetPrototypeOf(globalPrototype) as object,
  ['EventTarget'],
  true
);
defineGlobalNestedTypes(
  globalNestedTypes.WorkerGlobalScope.prototype,
  ['EventTarget'],
  true
);
installGlobalNestedTypes([
  'WorkerGlobalScope',
  'Event',
  'ExtendableEvent',
  'CustomEvent',
  'PromiseRejectionEvent',
  'FetchEvent',
  'TailEvent',
  'TraceEvent',
  'ScheduledEvent',
  'MessageEvent',
  'CloseEvent',
  'ErrorEvent',
  'Headers',
  'Body',
  'Request',
  'Response',
  'WebSocket',
  'WebSocketPair',
  'WebSocketRequestResponsePair',
  'AbortController',
  'AbortSignal',
  'TextDecoder',
  'Blob',
  'File',
  'FormData',
  'Crypto',
  'SubtleCrypto',
  'CryptoKey',
  'CacheStorage',
  'Cache',
  'HTMLRewriter',
]);
if (compatFlags['spec_compliant_property_attributes']) {
  installGlobalNestedTypes(['EventTarget']);
}

// Under the ts-event-target autogate, the TypeScript EventTarget, Event and
// CustomEvent replace the C++ classes installed above, keeping their
// properties' places (events/install.ts), before anything below can use them.
if (autogates['ts-event-target']) {
  const { installEvents, applyCompatFlags } = require('events/install');
  installEvents();
  applyCompatFlags();
}

// The web file system is opt-in. Installed before the streams, since
// maybeInstallWebFileSystemStreams() below looks for these classes.
if (compatFlags['enable_web_file_system']) {
  installGlobalNestedTypes([
    'FileSystemHandle',
    'FileSystemFileHandle',
    'FileSystemDirectoryHandle',
    'FileSystemWritableFileStream',
    'StorageManager',
  ]);
}

if (
  compatFlags['enable_global_performance_classes'] ||
  compatFlags['enable_nodejs_perf_hooks_module']
) {
  installGlobalNestedTypes([
    'Performance',
    'PerformanceEntry',
    'PerformanceMark',
    'PerformanceMeasure',
    'PerformanceResourceTiming',
    'PerformanceObserver',
    'PerformanceObserverEntryList',
  ]);
}

// The Web Streams are the TypeScript ones under the ts-web-streams autogate
// or typescript_implemented_streams, and otherwise the C++ ones.
if (
  autogates['ts-web-streams'] ||
  compatFlags['typescript_implemented_streams']
) {
  const {
    installWebStreams,
    maybeInstallWebFileSystemStreams,
    maybeInstallDrainingReader,
  } = require('webstreams/installer');
  installWebStreams();
  const streams = require('webstreams/streams');
  streams.removeToStringTagsUnlessFlagged();
  streams.matchCppClassShapesUnlessSpecCompliant();
  maybeInstallWebFileSystemStreams();
  maybeInstallDrainingReader();
} else {
  installGlobalNestedTypes([
    'ReadableStreamDefaultReader',
    'ReadableStreamBYOBReader',
    'ReadableStream',
    'WritableStream',
    'WritableStreamDefaultWriter',
    'TransformStream',
    'ByteLengthQueuingStrategy',
    'CountQueuingStrategy',
    'CompressionStream',
    'DecompressionStream',
    'TextEncoderStream',
    'TextDecoderStream',
    'FixedLengthStream',
    'IdentityTransformStream',
  ]);
  // The TypeScript streams under spec_compliant_streams have their
  // controllers whatever this flag says; installWebStreams() follows it
  // otherwise.
  if (compatFlags['streams_enable_constructors']) {
    installGlobalNestedTypes([
      'ReadableStreamBYOBRequest',
      'ReadableStreamDefaultController',
      'ReadableByteStreamController',
      'WritableStreamDefaultController',
      'TransformStreamDefaultController',
    ]);
  }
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

// The TypeScript TextDecoder replaces the C++ one installed above on the
// global, keeping the property's place. Installed before EventSource and URL
// below so they capture whichever TextDecoder is active directly from
// globalThis. runtime-primordials.ts captures the C++ class. The module reads
// the flags as it loads.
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

// main.ts installed the timers, which take on here what JSG does under the
// flags, such as the functions' lengths. Under nodejs_compat_v2,
// setImmediate() and clearImmediate(), installed as JSG_METHOD installed the
// C++ methods they replaced: on the global scope's prototype, with all three
// attributes true.
{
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
// TypeScript Navigator replace the C++ ones, which are installed otherwise,
// and the navigator is made here, as the context is created: `Navigator` is
// where JSG_NESTED_TYPE put a class, and under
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
    // The C++ Navigator's class, and the navigator as a lazy data property,
    // as JSG_LAZY_INSTANCE_PROPERTY defined it: native-globals.ts makes the
    // instance on the first read, so a Worker that never reads it does not
    // pay for it.
    installGlobalNestedTypes(['Navigator']);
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

// fuzzilli(), through which the Fuzzilli fuzzer prints and tests crashes, on
// the global scope's prototype, with all three attributes true. The op exists
// only in builds with WORKERD_FUZZILLI, so other builds never have the global.
// It wraps the op, which user code must not reach, and is a method so that it
// is not a constructor.
if (compatFlags['experimental']) {
  const { fuzzilli: nativeFuzzilli } = nativeOps('fuzzilli');
  if (nativeFuzzilli !== undefined) {
    const { fuzzilli } = {
      fuzzilli(operation: unknown, arg: unknown): void {
        nativeFuzzilli(operation, arg);
      },
    };
    ObjectDefineProperties(globalPrototype, {
      __proto__: null,
      fuzzilli: {
        __proto__: null,
        configurable: true,
        enumerable: true,
        writable: true,
        value: fuzzilli,
      },
    });
  }
}

if (compatFlags['nodejs_compat_v2']) {
  // `Buffer` and `process` are writable, enumerable, configurable native data
  // properties of the global. node-globals.ts loads on first read and replaces
  // the property with the resolved value if it was not already modified.
  defineNativeDataProperty(globalThis, 'Buffer', 'node-globals', true);
  defineNativeDataProperty(globalThis, 'process', 'node-globals', true);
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
