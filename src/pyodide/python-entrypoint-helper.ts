// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

/* eslint-disable @typescript-eslint/no-unsafe-argument, @typescript-eslint/no-unsafe-assignment, @typescript-eslint/no-unsafe-member-access, @typescript-eslint/no-unsafe-return  */
// This file is a BUILTIN module that provides the actual implementation for the
// python-entrypoint.js USER module.

import { enterJaegerSpan } from 'pyodide-internal:jaeger';
import { default as Limiter } from 'pyodide-internal:limiter';
import {
  COMPATIBILITY_FLAGS,
  IS_WORKERD,
  LEGACY_GLOBAL_HANDLERS,
  EXTERNAL_SDK,
  MAIN_MODULE_NAME,
  SHOULD_SNAPSHOT_TO_DISK,
  WORKFLOWS_ENABLED,
} from 'pyodide-internal:metadata';
import {
  beforeRequest,
  clearSignals,
  INTROSPECTION_MODULE,
  loadPyodide,
} from 'pyodide-internal:python';
import {
  fillSnapshotJsModules,
  LOADED_SNAPSHOT_TYPE,
  maybeCollectDedicatedSnapshot,
} from 'pyodide-internal:snapshot';
import {
  PythonUserError,
  PythonWorkersInternalError,
  reportError,
} from 'pyodide-internal:util';
import { PyodideVersion } from 'pyodide-internal:const';
import { createImportProxy } from 'pyodide-internal:serializeJsModule';
import { default as asgiSource } from 'pyodide-internal:workers-api/src/asgi.py';
import { default as workersInitSource } from 'pyodide-internal:workers-api/src/workers/__init__.py';
import { default as workersImplSource } from 'pyodide-internal:workers-api/src/workers/_workers.py';
import { default as workflowsSource } from 'pyodide-internal:workers-api/src/workers/workflows.py';

type PyFuture<T> = Promise<T> & { copy(): PyFuture<T>; destroy(): void };

const waitUntilPatched = new WeakSet();
function getPatchedWaitUntil(ctx: {
  waitUntil: (p: Promise<void> | PyFuture<void>) => void;
}): (p: Promise<void> | PyFuture<void>) => void {
  const origWaitUntil: (p: Promise<void>) => void = ctx.waitUntil.bind(ctx);
  function waitUntil(p: Promise<void> | PyFuture<void>): void {
    origWaitUntil(
      (async function (): Promise<void> {
        if ('copy' in p) {
          p = p.copy();
        }
        try {
          await p;
        } finally {
          if ('destroy' in p) {
            p.destroy();
          }
        }
      })()
    );
  }
  return waitUntil;
}

function patchWaitUntil(ctx: {
  waitUntil: (p: Promise<void> | PyFuture<void>) => void;
}): void {
  let tag;
  try {
    tag = Object.prototype.toString.call(ctx);
  } catch (_e) {}
  if (tag !== '[object ExecutionContext]') {
    return;
  }
  if (waitUntilPatched.has(ctx)) {
    return;
  }
  ctx.waitUntil = getPatchedWaitUntil(ctx);
  waitUntilPatched.add(ctx);
}

export type PyodideEntrypointHelper = {
  doAnImport: (mod: string) => Promise<any>;
  cloudflareWorkersModule: { env: any };
  cloudflareSocketsModule: any;
  workerEntrypoint: any;
  patchWaitUntil: typeof patchWaitUntil;
  TEST_ONLY_THROW_PYTHON_WORKERS_INTERNAL_ERROR: (message: string) => never;
};

// Function to import JavaScript modules from Python
let _pyodide_entrypoint_helper: PyodideEntrypointHelper | null = null;

function get_pyodide_entrypoint_helper(): PyodideEntrypointHelper {
  if (!_pyodide_entrypoint_helper) {
    throw new PythonWorkersInternalError(
      'pyodide_entrypoint_helper is not initialized'
    );
  }
  return _pyodide_entrypoint_helper;
}

async function getCloudflareWorkersModule(
  doAnImport: (mod: string) => Promise<any>
): Promise<{ env: any }> {
  const cloudflareWorkersModule = await doAnImport('cloudflare:workers');
  const waitUntil = createImportProxy(
    'cloudflare:workers',
    getPatchedWaitUntil(cloudflareWorkersModule),
    ['waitUntil']
  );
  return new Proxy(cloudflareWorkersModule, {
    get(_target: any, prop: string | symbol): any {
      if (prop === 'waitUntil') {
        return waitUntil;
      }
      // @ts-expect-error untyped Reflect.get
      // eslint-disable-next-line prefer-rest-params
      return Reflect.get(...arguments);
    },
  });
}

async function setUpEntrypointHelper(
  importModule: (mod: string) => Promise<any>,
  workerEntrypoint: any
): Promise<void> {
  async function doAnImport(mod: string): Promise<any> {
    // If we are creating a snapshot, `createImportProxy` wraps imports in a proxy so
    // that snapshots can record and restore the references. Otherwise it returns module
    // unchanged.
    return createImportProxy(mod, await importModule(mod));
  }
  const cloudflareWorkersModule = await getCloudflareWorkersModule(doAnImport);
  _pyodide_entrypoint_helper = {
    doAnImport,
    cloudflareWorkersModule,
    cloudflareSocketsModule: await doAnImport('cloudflare:sockets'),
    workerEntrypoint,
    patchWaitUntil,
    TEST_ONLY_THROW_PYTHON_WORKERS_INTERNAL_ERROR(message: string): never {
      if (!COMPATIBILITY_FLAGS.experimental) {
        throw new Error(
          'TEST_ONLY_THROW_PYTHON_WORKERS_INTERNAL_ERROR requires the experimental compatibility flag'
        );
      }
      throw new PythonWorkersInternalError(message);
    },
  };
  await fillSnapshotJsModules(async (mod: string): Promise<any> => {
    if (mod === 'cloudflare:workers') {
      return cloudflareWorkersModule;
    }
    return await doAnImport(mod);
  });
}

function handleSrcImport(pyodide: Pyodide, e: any): never {
  // Users may be expecting to import local modules via the `src` directory, which for a default
  // project structure will fail. This code will add some extra info to the error message to help
  // them fix it.
  if (e.name === 'PythonError' && e.type === 'ModuleNotFoundError') {
    pyodide.runPython(`
      try:
        import sys
        exc = sys.last_value
        if exc.name == "src":
          exc.add_note(
            "If your main module is inside the 'src' directory then your import " +
            "statement shouldn't include a 'src.' prefix")
        raise exc
      finally:
        del exc
    `);
  }
  throw e;
}

async function pyimportMainModule(pyodide: Pyodide): Promise<PyModule> {
  if (!MAIN_MODULE_NAME.endsWith('.py')) {
    throw new PythonUserError(
      'Main module needs to end with a .py file extension'
    );
  }
  const mainModuleName = MAIN_MODULE_NAME.slice(0, -3);
  if (pyodide.version === PyodideVersion.V0_26_0a2) {
    return pyodide.pyimport(mainModuleName);
  } else {
    return await pyodide._module.API.pyodide_base.pyimport_impl.callPromising(
      mainModuleName
    );
  }
}

let pyodidePromise: Promise<Pyodide> | undefined;
async function getPyodide(): Promise<Pyodide> {
  return await enterJaegerSpan('get_pyodide', () => {
    if (pyodidePromise) {
      return pyodidePromise;
    }
    pyodidePromise = (async function (): Promise<Pyodide> {
      const pyodide = await loadPyodide({
        pyodide_entrypoint_helper: get_pyodide_entrypoint_helper(),
        cloudflare_compat_flags: COMPATIBILITY_FLAGS,
      });
      await setupPatches(pyodide);
      return pyodide;
    })();
    return pyodidePromise;
  });
}

/**
 * Write the contents of a Python data module to pyModName.py in the site_packages directory,
 * which is on the path.
 */
function injectSitePackagesModule(
  pyodide: Pyodide,
  source: ArrayBuffer,
  pyModName: string
): void {
  pyodide.FS.writeFile(
    `${pyodide.FS.sitePackages}/${pyModName}.py`,
    new Uint8Array(source),
    { canOwn: true }
  );
}

function injectWorkersApi(pyodide: Pyodide): void {
  if (EXTERNAL_SDK) {
    pyodide.FS.mkdir(`${pyodide.FS.sitePackages}/workers`);
    const template = [
      `err = ModuleNotFoundError("No module named '$MODNAME'", name="$MODNAME")`,
      `err.add_note("You need to update to workers-py >= 1.9 or to pass disable_python_external_sdk")`,
      `raise err`,
    ].join('\n');
    pyodide.FS.writeFile(
      `${pyodide.FS.sitePackages}/workers/__init__.py`,
      template.replaceAll('$MODNAME', 'workers')
    );
    pyodide.FS.writeFile(
      `${pyodide.FS.sitePackages}/asgi.py`,
      template.replaceAll('$MODNAME', 'asgi')
    );
    return;
  }

  const sitePackages = pyodide.FS.sitePackages;
  if (pyodide.version === PyodideVersion.V0_26_0a2) {
    // Inject at cloudflare.workers for backwards compatibility
    pyodide.FS.mkdirTree(`${sitePackages}/cloudflare/workers`);
    injectSitePackagesModule(
      pyodide,
      workersInitSource,
      'cloudflare/workers/__init__'
    );
    injectSitePackagesModule(
      pyodide,
      workersImplSource,
      'cloudflare/workers/_workers'
    );
  }
  // The SDK was moved from `cloudflare.workers` to just `workers`.
  // Create workers package structure with workflows submodule
  pyodide.FS.mkdir(`${sitePackages}/workers`);
  injectSitePackagesModule(pyodide, workersInitSource, 'workers/__init__');
  injectSitePackagesModule(pyodide, workersImplSource, 'workers/_workers');
  injectSitePackagesModule(pyodide, workflowsSource, 'workers/workflows');
  injectSitePackagesModule(pyodide, asgiSource, 'asgi');
}

function disabledLoadPackage(): never {
  throw new PythonWorkersInternalError('pyodide.loadPackage is disabled');
}

/**
 * Initialize socket operation for Pyodide.
 */
async function maybeInitializeNodeSockFS(pyodide: Pyodide): Promise<void> {
  if (!pyodide._api.initializeNodeSockFS) {
    // This API exists only in Pyodide 314.0.0 and later.
    return;
  }

  await pyodide._api.initializeNodeSockFS(
    get_pyodide_entrypoint_helper().cloudflareSocketsModule.connect
  );
}

async function setupPatches(pyodide: Pyodide): Promise<void> {
  await enterJaegerSpan('setup_patches', async () => {
    pyodide.loadPackage = disabledLoadPackage;

    // install any extra packages into the site-packages directory
    // Expose the doAnImport function and global modules to Python globals
    pyodide.registerJsModule(
      '_pyodide_entrypoint_helper',
      get_pyodide_entrypoint_helper()
    );

    pyodide.registerJsModule('_cloudflare_compat_flags', COMPATIBILITY_FLAGS);

    await maybeInitializeNodeSockFS(pyodide);

    // Inject modules that enable JS features to be used idiomatically from Python.
    injectWorkersApi(pyodide);
  });
}

let mainModulePromise: Promise<PyModule> | undefined;
function getMainModule(): Promise<PyModule> {
  return enterJaegerSpan('get_main_module', async () => {
    if (mainModulePromise) {
      return mainModulePromise;
    }
    mainModulePromise = (async function (): Promise<PyModule> {
      const pyodide = await getPyodide();
      Limiter.beginStartup();
      try {
        return await enterJaegerSpan('pyimport_main_module', () =>
          pyimportMainModule(pyodide)
        );
      } catch (e: any) {
        handleSrcImport(pyodide, e);
      } finally {
        Limiter.finishStartup(LOADED_SNAPSHOT_TYPE);
      }
    })();
    return mainModulePromise;
  });
}

async function preparePython(): Promise<PyModule> {
  try {
    const pyodide = await getPyodide();
    const mainModule = await getMainModule();
    beforeRequest(pyodide._module);
    return mainModule;
  } catch (e) {
    // In some embedders' test suites, without this we get the file name and line number of the
    // exception but no traceback. This gives us a full traceback.
    reportError(e as Error);
  }
}

async function doPyCallHelper(
  relaxed: boolean,
  pyfunc: PyCallable,
  args: any[]
): Promise<any> {
  const pyodide = await getPyodide();
  clearSignals(pyodide._module);
  try {
    if (pyfunc.callWithOptions) {
      return await pyfunc.callWithOptions(
        { relaxed, promising: true },
        ...args
      );
    }
    if (relaxed) {
      return await pyfunc.callRelaxed(...args);
    }
    return await pyfunc(...args);
  } catch (e: any) {
    const pyodide = await getPyodide();
    handleSrcImport(pyodide, e);
  }
}

function doPyCall(pyfunc: PyCallable, args: any[]): any {
  return doPyCallHelper(false, pyfunc, args);
}

function doRelaxedPyCall(pyfunc: PyCallable, args: any[]): any {
  return doPyCallHelper(true, pyfunc, args);
}

function makeHandler(pyHandlerName: string): Handler {
  if (
    pyHandlerName === 'test' &&
    SHOULD_SNAPSHOT_TO_DISK &&
    LEGACY_GLOBAL_HANDLERS
  ) {
    return async function () {
      await getPyodide();
      console.log('Stored snapshot to disk; quitting without running test');
    };
  }
  return async function (...args: any[]) {
    const mainModule = await enterJaegerSpan(
      'prep_python',
      async () => await preparePython()
    );
    const handler = mainModule[pyHandlerName];
    if (!handler) {
      throw new PythonUserError(
        `Python entrypoint "${MAIN_MODULE_NAME}" does not export a handler named "${pyHandlerName}"`
      );
    }
    const result = await enterJaegerSpan('python_code', () => {
      return doRelaxedPyCall(handler, args);
    });

    // Support returning a pyodide.ffi.FetchResponse.
    return result?.js_response ?? result;
  };
}

async function initPyInstance(
  className: string,
  args: any[]
): Promise<PyModule> {
  const mainModule = await preparePython();
  const pyClassConstructor = mainModule[className];
  if (typeof pyClassConstructor !== 'function') {
    throw new TypeError(
      `There is no '${className}' class defined in the Python Worker's main module`
    );
  }
  const res = await doPyCall(pyClassConstructor, args);
  return res as PyModule;
}

// https://developers.cloudflare.com/workers/runtime-apis/rpc/reserved-methods/
const SPECIAL_HANDLER_NAMES = ['fetch', 'connect'];
const SPECIAL_DO_HANDLER_NAMES = [
  'alarm',
  'webSocketMessage',
  'webSocketClose',
  'webSocketError',
];

function makeEntrypointProxyHandler(
  pyInstancePromise: Promise<PyModule>,
  className: string
): ProxyHandler<any> {
  return {
    get(target, prop, receiver): any {
      if (typeof prop !== 'string') {
        return Reflect.get(target, prop, receiver);
      }
      const isDurableObject = className === 'DurableObject';
      const isWorkflow = className === 'WorkflowEntrypoint';

      // Proxy calls to `fetch` to methods named `on_fetch` (and the same for other handlers.)
      const isKnownHandler = SPECIAL_HANDLER_NAMES.includes(prop);
      const isKnownDoHandler =
        isDurableObject && SPECIAL_DO_HANDLER_NAMES.includes(prop);
      const isFetch = prop === 'fetch';
      const isWorkflowHandler = isWorkflow && prop === 'run';
      if ((isKnownHandler || isKnownDoHandler) && LEGACY_GLOBAL_HANDLERS) {
        prop = 'on_' + prop;
      }

      if (
        !LEGACY_GLOBAL_HANDLERS &&
        prop === 'test' &&
        SHOULD_SNAPSHOT_TO_DISK
      ) {
        return async function () {
          await getPyodide();
          console.log('Stored snapshot to disk; quitting without running test');
        };
      }

      return async function (...args: any[]): Promise<any> {
        // Check if the requested method exists and if so, call it.
        const pyInstance = await pyInstancePromise;

        if (typeof pyInstance[prop] !== 'function') {
          throw new TypeError(`Method ${prop} does not exist`);
        }

        if ((isKnownHandler || isKnownDoHandler) && !isFetch) {
          return await doPyCallHelper(
            true,
            pyInstance[prop] as PyCallable,
            args
          );
        }

        if (WORKFLOWS_ENABLED && isWorkflowHandler) {
          // we're hiding this behind a compat flag for now
          return await doPyCallHelper(
            true,
            pyInstance[prop] as PyCallable,
            args
          );
        }

        const introspectionMod = await getIntrospectionMod();

        const isRelaxed = isFetch || prop === 'test';
        return await doPyCall(introspectionMod.wrapper_func, [
          isRelaxed,
          pyInstance,
          prop,
          ...args,
        ]);
      };
    },
  };
}

function makeEntrypointClass(
  className: string,
  classKind: AnyClass,
  methods: string[]
): any {
  const result = class EntrypointWrapper extends classKind {
    constructor(...args: any[]) {
      super(...args);
      // Initialise a Python instance of the class.
      const pyInstancePromise = initPyInstance(className, args);
      // We do not know the methods that are defined on the RPC class, so we need a proxy to
      // support any possible method name.
      return new Proxy(
        this,
        makeEntrypointProxyHandler(pyInstancePromise, classKind.name)
      );
    }
  };

  // Add dummy functions to the class so that the validator can detect them. These will never get
  // accessed because of the proxy at runtime.
  for (let method of methods) {
    if (
      SUPPORTED_HANDLER_NAMES.includes(method.slice(3)) &&
      LEGACY_GLOBAL_HANDLERS
    ) {
      // Remove the "on_" prefix.
      method = method.slice(3);
    }
    result.prototype[method] = function (): void {};
  }
  return result;
}

type IntrospectionMod = {
  collect_entrypoint_classes: (mod: PyModule) => PythonEntrypointClasses;
  wrapper_func: PyCallable;
};

let introspectionModPromise: Promise<IntrospectionMod> | null = null;
async function getIntrospectionMod(): Promise<IntrospectionMod> {
  if (introspectionModPromise === null) {
    introspectionModPromise = (async (): Promise<IntrospectionMod> => {
      const pyodide = await getPyodide();
      return pyodide.pyimport(
        INTROSPECTION_MODULE
      ) as unknown as IntrospectionMod;
    })();
  }

  return introspectionModPromise;
}

const SUPPORTED_HANDLER_NAMES = [
  'fetch',
  'alarm',
  'scheduled',
  'trace',
  'queue',
];

type ExporterClassInfo = {
  className: string;
  methodNames: string[];
};

type PythonEntrypointClasses = {
  durableObjects: ExporterClassInfo[];
  workerEntrypoints: ExporterClassInfo[];
  workflowEntrypoints: ExporterClassInfo[];
};

type Handlers = { [handlerName: string]: Handler };

type EntrypointBaseClasses = {
  [K in keyof PythonEntrypointClasses]: AnyClass;
};

type PythonInitOptions = {
  // Imports a module with the visibility of the worker bundle. It has to be defined in
  // python-entrypoint.js: an import() in this BUILTIN module could only see internal modules.
  importModule: (mod: string) => Promise<any>;
  // The cloudflare:workers base classes, which a BUILTIN module can't import.
  baseClasses: EntrypointBaseClasses;
};

type PythonInitResult = {
  // The worker's default export: the handlers object, or the `Default` WorkerEntrypoint class.
  defaultExport: any;
  // The JS classes for the entrypoint classes the Python main module defines, by class name.
  pythonEntrypoints: { [className: string]: AnyClass };
};

function handleDefaultClass(
  handlers: Handlers,
  workerEntrypoints: ExporterClassInfo[]
): void {
  const index = workerEntrypoints.findIndex(
    (cls) => cls.className === 'Default'
  );
  if (index === -1) {
    return;
  }
  const cls = workerEntrypoints[index]!;

  // Disallow defining a `Default` WorkerEntrypoint and other "default" top-level handlers.
  if (Object.keys(handlers).length > 0) {
    throw new TypeError('Cannot define multiple default entrypoints');
  }

  handlers['default'] = makeEntrypointClass(
    'Default',
    get_pyodide_entrypoint_helper().workerEntrypoint,
    cls.methodNames
  );
  // Remove the default entrypoint from the list of workerEntrypoints to avoid duplication.
  workerEntrypoints.splice(index, 1);
}

async function initPythonOnce(
  options: PythonInitOptions
): Promise<PythonInitResult> {
  await setUpEntrypointHelper(
    options.importModule,
    options.baseClasses.workerEntrypoints
  );

  const handlers: Handlers = {};

  let pythonEntrypointClasses: PythonEntrypointClasses = {
    durableObjects: [],
    workerEntrypoints: [],
    workflowEntrypoints: [],
  };

  const mainModule = await getMainModule();

  await enterJaegerSpan('python_introspection_and_handlers', async () => {
    // In order to get the entrypoint classes exported by the worker, we use a Python module
    // to introspect the user's main module. So we are effectively using Python to analyse the
    // classes exported by the user worker here. The class names are then exported from here and
    // used to create the equivalent JS classes via makeEntrypointClass.
    const introspectionMod = await enterJaegerSpan(
      'load_introspection_module',
      async () => getIntrospectionMod()
    );
    pythonEntrypointClasses = enterJaegerSpan(
      'collect_entrypoint_classes',
      () => introspectionMod.collect_entrypoint_classes(mainModule)
    );
    handleDefaultClass(handlers, pythonEntrypointClasses.workerEntrypoints);

    if (LEGACY_GLOBAL_HANDLERS) {
      // We add all handlers when running in workerd, so that we can handle the case where the
      // handler is not defined in our own code and throw a more helpful error. See
      // undefined-handler.wd-test.
      const addAllHandlers = IS_WORKERD && !handlers['default'];
      for (const handlerName of SUPPORTED_HANDLER_NAMES) {
        const pyHandlerName = 'on_' + handlerName;
        if (addAllHandlers || typeof mainModule[pyHandlerName] === 'function') {
          handlers[handlerName] = makeHandler(pyHandlerName);
        }
      }

      if (typeof mainModule.test === 'function') {
        handlers.test = makeHandler('test');
      }
    }
  });

  // Collect a dedicated snapshot at the very end.
  const pyodide = await getPyodide();
  const customSerializedObjects = {
    pyodide_entrypoint_helper: get_pyodide_entrypoint_helper(),
    cloudflare_compat_flags: COMPATIBILITY_FLAGS,
  };
  maybeCollectDedicatedSnapshot(pyodide._module, customSerializedObjects);

  const pythonEntrypoints = Object.fromEntries(
    (
      Object.keys(options.baseClasses) as (keyof EntrypointBaseClasses)[]
    ).flatMap((kind) =>
      pythonEntrypointClasses[kind].map(({ className, methodNames }) => [
        className,
        makeEntrypointClass(className, options.baseClasses[kind], methodNames),
      ])
    )
  );
  const defaultExport = 'default' in handlers ? handlers['default'] : handlers;
  return { defaultExport, pythonEntrypoints };
}

let initialized = false;
/**
 * Initializes Python and returns the worker's exports. python-entrypoint.js calls this once, at
 * the top level; a second call would replace the state that the first one set up.
 */
export async function initPython(
  options: PythonInitOptions
): Promise<PythonInitResult> {
  if (initialized) {
    throw new Error('initPython() can only be called once');
  }
  initialized = true;
  return await initPythonOnce(options);
}
