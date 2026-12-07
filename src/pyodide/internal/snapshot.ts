// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { enterJaegerSpan } from 'pyodide-internal:jaeger';
import { default as ArtifactBundler } from 'pyodide-internal:artifacts';
import { default as UnsafeEval } from 'internal:unsafe-eval';
import { default as DiskCache } from 'pyodide-internal:disk_cache';
import { type FilePath, VIRTUALIZED_DIR } from 'pyodide-internal:setupPackages';
import {
  SHOULD_SNAPSHOT_TO_DISK,
  IS_CREATING_BASELINE_SNAPSHOT,
  MEMORY_SNAPSHOT_READER,
  IS_CREATING_SNAPSHOT,
  IS_EW_VALIDATING,
  IS_DYNAMIC_WORKER,
  IS_DEDICATED_SNAPSHOT_ENABLED,
  KEEP_DEDICATED_SNAPSHOT_IMPORT_CACHES,
  COMPATIBILITY_FLAGS,
  type CompatibilityFlags,
  IS_SECOND_VALIDATION_PHASE,
  PYODIDE_VERSION,
} from 'pyodide-internal:metadata';
import {
  invalidateCaches,
  PythonWorkersInternalError,
  PythonUserError,
  simpleRunPython,
  unreachable,
} from 'pyodide-internal:util';
import { default as MetadataReader } from 'pyodide-internal:runtime-generated/metadata';
import type { PyodideEntrypointHelper } from 'pyodide:python-entrypoint-helper';
import {
  entropyAfterSnapshot,
  getBadEntropyFlagAddr,
} from 'pyodide-internal:topLevelEntropy/lib';
import {
  deserializeJsModule,
  maybeSerializeJsModule,
  type SerializedJsModule,
} from 'pyodide-internal:serializeJsModule';
import {
  PyodideVersion,
  type PyodideVersionType,
} from 'pyodide-internal:const';

// A handle is the pointer into the linear memory returned by dlopen. Multiple dlopens will return
// multiple pointers.
type DsoHandles = {
  [name: string]: { handles: number[] };
};

type ClosureAllocEvent = {
  name: 'closureAlloc';
  closure: number;
  index: number;
};
type ClosureFreeEvent = { name: 'closureFree'; closure: number; index: number };
type ClosurePrepEvent = {
  name: 'closurePrep';
  closure: number;
  index: number;
  sig: string;
};
type LoadEvent =
  string | ClosureAllocEvent | ClosureFreeEvent | ClosurePrepEvent;

// This is the info about Dsos that we record in getMemoryPatched. Namely the load order and where
// their metadata is allocated. It would be natural to also have dsoHandles in here, but we don't
// need a global variable to calculate dsoHandles since it is calculable from the information that
// Emscripten stores in Module.LDSO (see recordDsoHandles).
type DsoLoadInfo = {
  readonly loadOrder: LoadEvent[];
  readonly soMemoryBases: { [name: string]: number };
  readonly soTableBases?: { [name: string]: number };
};

// This is the old wire format, where "settings" is mixed with the DsoHandles information and
// DsoLoadInfo is not present because we used to preload all dynamic libraries in a standard order.
// The "version" field is never present in the old wire format, but at runtime accessing it will
// give undefined. We need to include it here so that we can use the version field as the
// descriminator for `OldSnapshotMeta | SnapshotMeta`.
type OldSnapshotMeta = DsoHandles & {
  readonly settings?: { readonly baselineSnapshot?: boolean };
  readonly version?: undefined;
};

type Pyodide314X = (typeof PyodideVersion)['V314_0_4' | 'V314_0_6'];

type PerVersionSettings =
  | {
      pyodideVersion: Exclude<PyodideVersionType, Pyodide314X>;
    }
  | {
      pyodideVersion: Pyodide314X;
      // Whether a function table slot was reserved for the Python call trampoline before loading
      // dynamic libraries. See RESERVE_TRAMPOLINE_POINTER.
      reserveTrampolinePointer: boolean;
    };

// Old snapshots won't have added fields so we have to fill them in
// fillDefaultPerVersionSettings().
type WirePerVersionSettings = Partial<PerVersionSettings> & {
  pyodideVersion: PyodideVersionType;
};

type LoadedSnapshotSettings = {
  readonly snapshotType: ArtifactBundler.SnapshotType;
  readonly compatFlags: CompatibilityFlags;
  readonly perVersionSettings: PerVersionSettings;
};

type SnapshotSettings = {
  readonly baselineSnapshot?: boolean;
} & Partial<Omit<LoadedSnapshotSettings, 'perVersionSettings'>> & {
    perVersionSettings?: WirePerVersionSettings;
  };

// The new wire format, with additional information about the hiwire state, the order that dsos were
// loaded in, and their memory bases. We also moved settings out of the dsoHandles.
type SnapshotMeta = {
  readonly hiwire: SnapshotConfig | undefined;
  readonly dsoHandles: DsoHandles;
  readonly settings: SnapshotSettings;
  readonly version: 1;
  readonly jsModuleNames?: ReadonlyArray<string>;
  // Address of the flag that shouldAllowBadEntropy() in topLevelEntropy/lib.ts reads. Older
  // snapshots don't have it.
  readonly badEntropyFlagAddr?: number;
} & DsoLoadInfo;

// MEMORY_SNAPSHOT_READER has type SnapshotReader | undefined
type SnapshotReader = {
  readMemorySnapshot: (offset: number, buf: Uint32Array | Uint8Array) => void;
  getMemorySnapshotSize: () => number;
  disposeMemorySnapshot: () => void;
};

// Extra info that isn't stored in the snapshot but is calculated at runtime: snapshotSize and
// snapshotOffset would be awkward to store in the snapshot. snapshotReader is equal to
// MEMORY_SNAPSHOT_READER, but typescript knows it is defined.
type LoadedSnapshotExtras = {
  snapshotSize: number;
  snapshotOffset: number;
  snapshotReader: SnapshotReader;
};

type LoadedSnapshotMeta = SnapshotMeta &
  LoadedSnapshotExtras & { readonly settings: LoadedSnapshotSettings };

/**
 * Constants
 */
// "\x00snp"
const SNAPSHOT_MAGIC = 0x706e7300;
const CREATE_SNAPSHOT_VERSION = 2;
const HEADER_SIZE = 4 * 4;

/**
 * Global variables for the memory snapshot.
 */
const LOADED_SNAPSHOT_META: LoadedSnapshotMeta | undefined = decodeSnapshot(
  MEMORY_SNAPSHOT_READER
);
let JS_MODULES: Record<string, any>;

export async function fillSnapshotJsModules(
  doAnImport: (mod: string) => Promise<any>
): Promise<void> {
  JS_MODULES = await importJsModulesFromSnapshot(
    doAnImport,
    LOADED_SNAPSHOT_META?.jsModuleNames
  );
}
const CREATED_SNAPSHOT_META: Required<DsoLoadInfo> = {
  soMemoryBases: {},
  soTableBases: {},
  loadOrder: [],
};
// Whether to reserve a function table slot for the Python call trampoline before loading dynamic
// libraries (see maybeReserveTrampolinePointer). This is only needed for Pyodide 0.28.2, but by
// mistake the existing 314.0.4 and 314.0.6 snapshots were made with the slot reserved, so when
// restoring one of them we must do the same or the function table layout won't match. Snapshots
// record whether they reserved it so that new ones don't have to.
const RESERVE_TRAMPOLINE_POINTER: boolean = ((): boolean => {
  if (PYODIDE_VERSION === PyodideVersion.V0_28_2) {
    return true;
  }
  const settings = LOADED_SNAPSHOT_META?.settings.perVersionSettings;
  if (
    settings?.pyodideVersion === PyodideVersion.V314_0_4 ||
    settings?.pyodideVersion === PyodideVersion.V314_0_6
  ) {
    return settings.reserveTrampolinePointer;
  }
  return false;
})();
if (LOADED_SNAPSHOT_META) {
  // Make sure we include the soMemoryBases and loadOrder from the baseline snapshot when we are
  // generating stacked snapshots.
  Object.assign(
    CREATED_SNAPSHOT_META.soMemoryBases,
    LOADED_SNAPSHOT_META.soMemoryBases
  );
  Object.assign(
    CREATED_SNAPSHOT_META.soTableBases,
    LOADED_SNAPSHOT_META.soTableBases
  );
  CREATED_SNAPSHOT_META.loadOrder.push(...LOADED_SNAPSHOT_META.loadOrder);
}
export const LOADED_SNAPSHOT_TYPE = LOADED_SNAPSHOT_META?.settings.snapshotType;
export const LOADED_BAD_ENTROPY_FLAG_ADDR =
  LOADED_SNAPSHOT_META?.badEntropyFlagAddr;

export const KEEP_RESTORED_IMPORT_CACHES =
  LOADED_SNAPSHOT_TYPE === 'dedicated' && KEEP_DEDICATED_SNAPSHOT_IMPORT_CACHES;

/**
 * Preload a dynamic library.
 *
 * Emscripten would usually figure out all of these details for us
 * automatically. These defaults work for shared libs that are configured as
 * standard Python extensions. This naive approach will not work for libraries
 * like scipy, shapely, geos...
 * TODO(someday) fix this.
 */
function loadDynlib(
  Module: Module,
  path: string,
  wasmModuleData: Uint8Array
): void {
  const wasmModule = UnsafeEval.newWasmModule(wasmModuleData);
  const dso = Module.newDSO(path, undefined, 'loading');
  // even though these are used via dlopen, we are allocating them in an arena
  // outside the heap and the memory cannot be reclaimed. So I don't think it
  // would help us to allow them to be dealloc'd.
  dso.refcount = Infinity;
  // Hopefully they are used with dlopen
  dso.global = false;
  const options = {};
  // Passing this empty object as dylibLocalScope fixes symbol lookup in dependent shared libraries
  // that are not loaded globally, thus fixing one of our problems with the upstream shift away from
  // RLTD_GLOBAL. Emscripten should probably be updated so that if dylibLocalScope is undefined it
  // will give the dynamic library a new empty loading scope.
  const dylibLocalScope = {};
  dso.exports = Module.loadWebAssemblyModule(
    wasmModule,
    options,
    path,
    dylibLocalScope
  );
  // "handles" are dlopen handles. There will be one entry in the `handles` list
  // for each dlopen handle that has not been dlclosed. We need to keep track of
  // these across
  const { handles } = LOADED_SNAPSHOT_META?.dsoHandles[path] || { handles: [] };
  for (const handle of handles) {
    Module.LDSO.loadedLibsByHandle[handle] = dso;
  }
  Module.LDSO.loadedLibsByName[path.split('/').at(-1)!] = dso;
}

/**
 * This function is used to ensure the order in which we load SO_FILES stays the same. It is only
 * used for 0.26.0a2, later we look at SNAPSHOT_META.loadOrder to decide what order to load libs.
 *
 * The sort always puts _lzma.so and _ssl.so first, because these SO_FILES are loaded first when
 * creating the baseline snapshot, so we keep them first here to preserve the load order. The rest
 * of the files are sorted alphabetically.
 *
 * The `filePaths` list is of the form [["folder", "file.so"], ["file.so"]], so each element in it
 * is effectively a file path.
 */
function sortSoFiles(filePaths: FilePath[]): FilePath[] {
  let result = [];
  let hasLzma = false;
  let hasSsl = false;
  const lzmaFile = '_lzma.so';
  const sslFile = '_ssl.so';
  for (const path of filePaths) {
    if (path.length == 1 && path[0] == lzmaFile) {
      hasLzma = true;
    } else if (path.length == 1 && path[0] == sslFile) {
      hasSsl = true;
    } else {
      result.push(path);
    }
  }

  // JS might handle sorting lists of lists fine, but I'd rather be explicit here and make it compare
  // strings.
  result = result
    .map((x) => x.join('/'))
    .sort()
    .map((x) => x.split('/'));
  if (hasSsl) {
    result.unshift([sslFile]);
  }
  if (hasLzma) {
    result.unshift([lzmaFile]);
  }

  return result;
}

/**
 * Used to ensure that the memoryBase of the dynamic library is stable when restoring snapshots.
 * If the dynamic library was loaded in a memory snapshot,
 */
function getMemoryPatched(
  Module: Module,
  libPath: string,
  size: number
): number {
  if (PYODIDE_VERSION === PyodideVersion.V0_26_0a2) {
    return Module.getMemory(size);
  }
  // Sometimes the module is loaded once by path and once by name, in either order. I'm not really
  // sure why. But let's check if we snapshoted a load of the library by name.
  const libName = libPath.split('/').at(-1)!;
  // 1. Is it loaded in the snapshot? Replay the memory base.
  {
    const { soMemoryBases, soTableBases } = LOADED_SNAPSHOT_META ?? {};
    // If we loaded this library before taking the snapshot, we already allocated the memory and the
    // allocator remembers because its state is in the linear memory. We just have to look it up.
    const tableBase = Module.wasmTable.length;
    const expectedTableBase =
      soTableBases?.[libPath] ?? soTableBases?.[libName];
    if (expectedTableBase && tableBase !== expectedTableBase) {
      // If this happens, we will segfault if we ever try to use this dynamic library.
      // Save ourselves some debugging pain by crashing early.
      throw new PythonWorkersInternalError(
        `Error loading ${libName}: Expected table base ${expectedTableBase} but got table base ${tableBase}`
      );
    }
    const memoryBase = soMemoryBases?.[libPath] ?? soMemoryBases?.[libName];
    if (memoryBase) {
      return memoryBase;
    }
  }
  // 2. It's not loaded in the snapshot. Record
  {
    const { loadOrder, soMemoryBases, soTableBases } = CREATED_SNAPSHOT_META;
    // Okay, we didn't load this before so we need to allocate new memory for it. Also record what we
    // did in case someone makes a snapshot from this run.
    loadOrder.push(libPath);
    const memoryBase = Module.getMemory(size);
    // Track both by full path and by name. That gives us a chance to resolve conflicts in name by the
    // full path.
    soMemoryBases[libPath] = memoryBase;
    soMemoryBases[libName] = memoryBase;
    soTableBases[libPath] = Module.wasmTable.length;
    soTableBases[libName] = Module.wasmTable.length;
    return memoryBase;
  }
}

function recordFfiClosureAlloc(closure: number, index: number): void {
  const { loadOrder } = CREATED_SNAPSHOT_META;
  loadOrder.push({ name: 'closureAlloc', closure, index });
}

function recordFfiClosureFree(closure: number, index: number): void {
  const { loadOrder } = CREATED_SNAPSHOT_META;
  loadOrder.push({ name: 'closureFree', closure, index });
}

function recordFfiPrepClosureLoc(
  closure: number,
  index: number,
  sig: string
): void {
  const { loadOrder } = CREATED_SNAPSHOT_META;
  loadOrder.push({ name: 'closurePrep', closure, index, sig });
}

function handleFfiClosureAlloc(
  Module: Module,
  { index }: ClosureAllocEvent
): void {
  const newIndex = Module.getEmptyTableSlot();
  if (newIndex !== index) {
    throw new PythonWorkersInternalError(
      `Error processing closure alloc: expected index ${index}, got index ${newIndex}`
    );
  }
}

function handleFfiClosureFree(
  Module: Module,
  { index }: ClosureFreeEvent
): void {
  Module.freeTableIndexes.push(index);
}

function handleFfiPrepClosureLoc(
  _Module: Module,
  _event: ClosurePrepEvent
): void {
  throw new PythonWorkersInternalError('Not implemented: ffi prep closure loc');
}

function loadDynlibFromTarFs(
  Module: Module,
  base: string,
  node: TarFSInfo | undefined,
  soFile: string[]
): void {
  for (const part of soFile) {
    node = node?.children?.get(part);
  }
  // Note: contentsOffset can legitimately be 0 (embedded package files are read from their own
  // per-file reader starting at offset 0), so compare against undefined rather than truthiness.
  if (node?.contentsOffset === undefined) {
    node = VIRTUALIZED_DIR.getDynlibRoot();
    for (const part of soFile) {
      node = node?.children?.get(part);
    }
  }
  if (node?.contentsOffset === undefined) {
    throw Error(`fs node could not be found for ${soFile.join('/')}`);
  }
  const { contentsOffset, size, reader } = node;
  if (!reader) {
    throw Error(`reader not defined for ${soFile.join('/')}`);
  }
  const wasmModuleData = new Uint8Array(size);
  reader.read(contentsOffset, wasmModuleData);
  const path = base + soFile.join('/');
  loadDynlib(Module, path, wasmModuleData);
}

function loadDynlibFromVendor(
  Module: Module,
  soFile: string[],
  userBundleNames: string[]
): void {
  const path = soFile.slice(3).join('/');
  const index = userBundleNames.indexOf(path);
  if (index == -1) {
    throw new PythonWorkersInternalError(
      `Could not find ${path} in user bundle, which is required by the snapshot.`
    );
  }
  // The MetadataReader holds the user bundle's contents.
  const buffer = new Uint8Array(MetadataReader.getSizes()[index]!);
  MetadataReader.read(index, 0, buffer);
  loadDynlib(Module, path, buffer);
}

/**
 * Preloading for the legacy 0.26 version. This loads all dynamic libraries
 * visible in the site-packages directory. They are loaded before the runtime is
 * initialized outside of the heap, using the same mechanism for DT_NEEDED libs
 * (i.e., the libs that are loaded before the program starts because you passed
 * them as linker args).
 */
function preloadDynamicLibs026(Module: Module): void {
  const sitePackages = Module.FS.sessionSitePackages + '/';
  const sitePackagesRoot = VIRTUALIZED_DIR.getSitePackagesRoot();
  const loadedBaselineSnapshot =
    LOADED_SNAPSHOT_META?.settings?.baselineSnapshot;
  let SO_FILES_TO_LOAD: string[][];
  if (IS_CREATING_BASELINE_SNAPSHOT || loadedBaselineSnapshot) {
    SO_FILES_TO_LOAD = [['_lzma.so'], ['_ssl.so']];
  } else {
    SO_FILES_TO_LOAD = sortSoFiles(VIRTUALIZED_DIR.getSoFilesToLoad());
  }
  for (const soFile of SO_FILES_TO_LOAD) {
    loadDynlibFromTarFs(Module, sitePackages, sitePackagesRoot, soFile);
  }
}

/**
 * If we're restoring from a snapshot, we need to preload dynamic libraries so that any function
 * pointers that point into the dylib symbols work correctly.
 * Load the dynamic libraries in loadOrder. Mostly logic dealing with paths.
 */
function preloadDynamicLibsMain(
  Module: Module,
  loadOrder: LoadEvent[] | undefined
): void {
  if (!loadOrder) {
    return;
  }
  const sitePackages = Module.FS.sessionSitePackages + '/';
  const sitePackagesRoot = VIRTUALIZED_DIR.getSitePackagesRoot();
  const dynlibRoot = VIRTUALIZED_DIR.getDynlibRoot();
  const dynlibPath = '/usr/lib/';
  const userBundleNames = MetadataReader.getNames();
  for (let path of loadOrder) {
    if (typeof path === 'object') {
      switch (path.name) {
        case 'closureAlloc':
          handleFfiClosureAlloc(Module, path);
          continue;
        case 'closureFree':
          handleFfiClosureFree(Module, path);
          continue;
        case 'closurePrep':
          handleFfiPrepClosureLoc(Module, path);
          continue;
      }
    }
    let root = sitePackagesRoot;
    let base = '';
    if (path.startsWith(sitePackages)) {
      path = path.slice(sitePackages.length);
      base = sitePackages;
    } else if (path.startsWith(dynlibPath)) {
      path = path.slice(dynlibPath.length);
      root = dynlibRoot;
      base = dynlibPath;
    }

    const pathSplit = Module.PATH.normalizeArray(path.split('/'), true);
    if (pathSplit[0] == '') {
      // This is a file path beginning with `/`, like /session/metadata/vendor/pkg/lib.so. So we
      // are loading the vendored package's dynlibs here.
      //
      // TODO(EW-9508): support .so's in user bundle outside vendor dir.
      loadDynlibFromVendor(Module, pathSplit, userBundleNames);
    } else {
      // This is a file path relative to the site-packages directory, like pkg/lib.so. So we are
      // loading the built-in package's dynlibs here.
      loadDynlibFromTarFs(Module, base, root, pathSplit);
    }
  }
}

function maybeReserveTrampolinePointer(Module: Module): Disposable {
  if (!RESERVE_TRAMPOLINE_POINTER) {
    return { [Symbol.dispose](): void {} };
  }
  // In Pyodide 0.28 we switched from using top level EM_JS to initialize the CountArgs function
  // pointer to using an initializer to work around a regression in Emscripten 4.0.3 and 4.0.4. We
  // could drop this patch because we are now on Emscripten 4.0.9.
  // https://github.com/pyodide/pyodide/blob/main/cpython/patches/0008-Fix-Emscripten-call-trampoline-compatibility-with-Em.patch
  //
  // Unfortunately, this initializer allocates a function table slot and is called before dynamic
  // loading when taking the snapshot but after when restoring the snapshot. Thus, when restoring a
  // snapshot, before loading dynamic libraries we reserve a function pointer for the
  // CountArgsPointer and after loading dynamic libraries, we put it in the free list so it will be
  // used at the right moment.
  const PyEMCountArgsPtr = Module.getEmptyTableSlot();
  return {
    [Symbol.dispose](): void {
      Module.freeTableIndexes.push(PyEMCountArgsPtr);
    },
  };
}

function preloadDynamicLibs(Module: Module): void {
  if (PYODIDE_VERSION === PyodideVersion.V0_26_0a2) {
    // In 0.26.0a2 we need to preload dynamic libraries even if we aren't restoring a snapshot.
    preloadDynamicLibs026(Module);
    return;
  }
  using _reserved = maybeReserveTrampolinePointer(Module);
  preloadDynamicLibsMain(Module, LOADED_SNAPSHOT_META?.loadOrder);
}

/**
 * This records which dynamic libraries have open handles (handed out by dlopen,
 * not yet dlclosed). We'll need to track this information so that we don't
 * crash if we dlsym the handle after restoring from the snapshot
 */
function recordDsoHandles(Module: Module): DsoHandles {
  const dylinkInfo: DsoHandles = {};
  for (const [h, { name }] of Object.entries(Module.LDSO.loadedLibsByHandle)) {
    const handle = Number(h);
    if (handle === 0) {
      continue;
    }
    dylinkInfo[name] ??= { handles: [] };
    dylinkInfo[name].handles.push(handle);
  }
  return dylinkInfo;
}

/**
 * Python modules do a lot of work the first time they are imported. The memory
 * snapshot will save more time the more of this work is included. However, we
 * can't snapshot the JS runtime state so we have no ffi. Thus some imports from
 * user code will fail.
 *
 * We import everything from baselineSnapshotImports. These will all succeed.
 *
 * All of this is being done in the __main__ global scope, so be careful not to
 * pollute it with extra included-by-default names (user code is executed in its
 * own separate module scope though so it's not _that_ important).
 */
function memorySnapshotDoImports(Module: Module): void {
  const baselineSnapshotImports =
    MetadataReader.constructor.getBaselineSnapshotImports();
  const toImport = baselineSnapshotImports.join(',');
  const toDelete = Array.from(
    new Set(baselineSnapshotImports.map((x) => x.split('.', 1)[0]))
  ).join(',');

  simpleRunPython(Module, `import ${toImport}`);
  simpleRunPython(Module, 'sysconfig.get_config_vars()');
  // Delete to avoid polluting globals
  simpleRunPython(Module, `del ${toDelete}`);
}

function describeValue(val: any): string {
  try {
    const out = [];

    const type = typeof val;
    const isObject = type === 'object';
    out.push(`Value: ${val}`);
    out.push(`Type: ${type}`);
    try {
      const constructorName = val?.constructor?.name; // eslint-disable-line
      if (constructorName) {
        out.push(`Constructor name: ${constructorName}`);
      }
    } catch {
      // Ignore errors when getting keys
    }

    if (val && isObject) {
      try {
        out.push(
          `Keys: ${Object.keys(val as Record<string, unknown>)
            .slice(0, 10)
            .join(', ')}`
        );
      } catch {
        // Ignore errors when getting keys
      }
    }

    try {
      if (val && isObject && typeof (val as Error).stack === 'string') {
        out.push(`Stack:\n${(val as Error).stack}`);
      }
    } catch {
      // Ignore errors when getting stack
    }

    try {
      out.push(`toStringTag: ${Object.prototype.toString.call(val)}`);
    } catch {
      // Ignore errors when getting object type
    }

    try {
      const contents = JSON.stringify(val);
      if (contents?.length > 100) {
        out.push(`Contents: ${contents.slice(0, 100)}...`);
      } else if (contents) {
        out.push(`Contents: ${contents}`);
      }
    } catch {
      // Ignore JSON stringify errors
    }

    return out.join('\n');
  } catch (err) {
    return `Error describing value: ${err}`;
  }
}

/**
 * When we create a dedicated memory snapshot, we capture all the globals in the user's top-level
 * scope. If those globals refer to JS objects, then we may fail to serialise them. This function
 * creates a user error to inform the user of this issue.
 *
 * It's important that we give the user as much information about this as possible, so they can
 * understand what they need to change in order to resolve the problem on their end.
 */
function createUnserializableObjectError(obj: any): PythonUserError {
  // TODO: Create docs for this and link them here.
  const error = `Can't serialize top-level variable.
Please review any global variables you or your imported modules create at the top-level of your code, and consider deleting them.

Description of the value:
${describeValue(obj)}
`;
  return new PythonUserError(error);
}

async function importJsModulesFromSnapshot(
  doAnImport: (mod: string) => Promise<any>,
  jsModuleNames: ReadonlyArray<string> | undefined
): Promise<Record<string, any>> {
  if (jsModuleNames === undefined) {
    return {};
  }
  async function doImport(x: string): Promise<any> {
    if (x === 'global this') {
      return globalThis;
    }
    return await doAnImport(x);
  }
  return Object.fromEntries(
    await Promise.all(
      jsModuleNames.map(async (x): Promise<[string, any]> => [
        x,
        await doImport(x),
      ])
    )
  );
}

type CustomSerialized =
  | { pyodide_entrypoint_helper: true }
  | { cloudflare_compat_flags: true }
  | SerializedJsModule;
/**
 * Global objects that need a custom serializer
 */
export type CustomSerializedObjects = {
  pyodide_entrypoint_helper: PyodideEntrypointHelper;
  cloudflare_compat_flags: CompatibilityFlags;
};

function getHiwireSerializer(
  globalObj: CustomSerializedObjects,
  modules: Set<string>
): (obj: any) => CustomSerialized {
  return function serializer(obj: any): CustomSerialized {
    if (obj === globalObj.pyodide_entrypoint_helper) {
      return { pyodide_entrypoint_helper: true };
    } else if (obj === globalObj.cloudflare_compat_flags) {
      return { cloudflare_compat_flags: true };
    }
    const serializedModule = maybeSerializeJsModule(obj, modules);
    if (serializedModule) {
      return serializedModule;
    }
    throw createUnserializableObjectError(obj);
  };
}

function getHiwireDeserializer(
  globalObj: CustomSerializedObjects
): (obj: CustomSerialized) => any {
  return function deserializer(obj) {
    if ('pyodide_entrypoint_helper' in obj) {
      return globalObj.pyodide_entrypoint_helper;
    } else if ('cloudflare_compat_flags' in obj) {
      return globalObj.cloudflare_compat_flags;
    }
    if ('jsModule' in obj) {
      return deserializeJsModule(obj, JS_MODULES);
    }
    unreachable(obj, `Can't deserialize ${obj}`);
  };
}

/**
 * Create memory snapshot by importing SNAPSHOT_IMPORTS to ensure these packages
 * are initialized in the linear memory snapshot and then saving a copy of the
 * linear memory into MEMORY.
 */
function makeLinearMemorySnapshot(
  Module: Module,
  customSerializedObjects: CustomSerializedObjects,
  snapshotType: ArtifactBundler.SnapshotType
): Uint8Array {
  const dsoHandles = recordDsoHandles(Module);
  let hiwire: SnapshotConfig | undefined;
  const jsModuleNames: Set<string> = new Set();
  const pyodideVersion = PYODIDE_VERSION;
  if (pyodideVersion !== PyodideVersion.V0_26_0a2) {
    hiwire = Module.API.serializeHiwireState(
      getHiwireSerializer(customSerializedObjects, jsModuleNames)
    );
  }
  let perVersionSettings: PerVersionSettings;
  if (
    pyodideVersion === PyodideVersion.V314_0_4 ||
    pyodideVersion === PyodideVersion.V314_0_6
  ) {
    perVersionSettings = {
      pyodideVersion,
      reserveTrampolinePointer: RESERVE_TRAMPOLINE_POINTER,
    };
  } else {
    perVersionSettings = { pyodideVersion };
  }
  const settings: SnapshotSettings = {
    baselineSnapshot: snapshotType === 'baseline',
    snapshotType,
    compatFlags: COMPATIBILITY_FLAGS,
    perVersionSettings,
  };
  return encodeSnapshot(Module.HEAP8, {
    version: 1,
    dsoHandles,
    hiwire,
    jsModuleNames: Array.from(jsModuleNames),
    settings,
    badEntropyFlagAddr: getBadEntropyFlagAddr(),
    ...CREATED_SNAPSHOT_META,
  });
}

/**
 * Encode heap and dsoJSON into the memory snapshot artifact that we'll upload
 */
function encodeSnapshot(heap: Uint8Array, meta: SnapshotMeta): Uint8Array {
  const json = JSON.stringify(meta);
  let snapshotOffset = HEADER_SIZE + 2 * json.length;
  // align to 8 bytes
  snapshotOffset = Math.ceil(snapshotOffset / 8) * 8;
  const toUpload = new Uint8Array(snapshotOffset + heap.length);
  const encoder = new TextEncoder();
  const { written: jsonByteLength } = encoder.encodeInto(
    json,
    toUpload.subarray(HEADER_SIZE)
  );
  const header = new Uint32Array(toUpload.buffer);
  header[0] = SNAPSHOT_MAGIC;
  header[1] = CREATE_SNAPSHOT_VERSION;
  header[2] = snapshotOffset;
  header[3] = jsonByteLength;
  toUpload.subarray(snapshotOffset).set(heap);
  return toUpload;
}

function getFallbackPerVersionSettings(): PerVersionSettings {
  if (
    PYODIDE_VERSION !== '0.26.0a2' &&
    PYODIDE_VERSION !== '0.28.2' &&
    PYODIDE_VERSION !== '314.0.4' &&
    PYODIDE_VERSION !== '314.0.6'
  ) {
    throw new PythonWorkersInternalError(
      'New snapshots should always have PerVersionSettings'
    );
  }
  if (PYODIDE_VERSION === '314.0.4' || PYODIDE_VERSION === '314.0.6') {
    return {
      pyodideVersion: PYODIDE_VERSION,
      // Old 3.14.x snapshots reserveTrampolinePointer, new ones don't.
      reserveTrampolinePointer: true,
    };
  }
  return { pyodideVersion: PYODIDE_VERSION };
}

function fillDefaultPerVersionSettings(
  settings: WirePerVersionSettings
): PerVersionSettings {
  if (
    settings.pyodideVersion === '314.0.4' ||
    settings.pyodideVersion === '314.0.6'
  ) {
    return {
      pyodideVersion: settings.pyodideVersion,
      reserveTrampolinePointer: settings.reserveTrampolinePointer ?? true,
    };
  } else {
    return {
      pyodideVersion: settings.pyodideVersion,
    };
  }
}

/**
 * Decode heap and dsoJSON from the memory snapshot reader
 */
function decodeSnapshot(
  reader: SnapshotReader | undefined
): LoadedSnapshotMeta | undefined {
  if (!reader) {
    return undefined;
  }
  if (reader.getMemorySnapshotSize() === 0) {
    throw new PythonWorkersInternalError(
      `SnapshotReader returned memory snapshot size of 0`
    );
  }
  const header = new Uint32Array(4);
  reader.readMemorySnapshot(0, header);
  if (header[0] !== SNAPSHOT_MAGIC) {
    throw new PythonWorkersInternalError(
      `Invalid magic number ${header[0]}, expected ${SNAPSHOT_MAGIC}`
    );
  }
  // buf[1] is SNAPSHOT_VERSION (unused currently)
  const snapshotOffset = header[2]!;
  const jsonByteLength = header[3]!;

  const snapshotSize = reader.getMemorySnapshotSize() - snapshotOffset;
  const jsonBuf = new Uint8Array(jsonByteLength);
  const offset = header.byteLength; // the json starts after the header
  reader.readMemorySnapshot(offset, jsonBuf);
  const json = new TextDecoder().decode(jsonBuf);
  const meta = JSON.parse(json) as OldSnapshotMeta | SnapshotMeta;
  const extras: LoadedSnapshotExtras = {
    snapshotSize,
    snapshotOffset,
    snapshotReader: reader,
  };
  if (!meta?.version) {
    return {
      version: 1,
      dsoHandles: meta,
      hiwire: undefined,
      loadOrder: [],
      soMemoryBases: {},
      settings: {
        snapshotType: 'baseline',
        compatFlags: {},
        ...meta.settings,
        perVersionSettings: getFallbackPerVersionSettings(),
      },
      jsModuleNames: [],
      ...extras,
    };
  }
  return {
    ...meta,
    ...extras,
    settings: {
      ...meta.settings,
      snapshotType: meta.settings.snapshotType ?? 'baseline',
      compatFlags: meta.settings.compatFlags ?? {},
      perVersionSettings: meta.settings.perVersionSettings
        ? fillDefaultPerVersionSettings(meta.settings.perVersionSettings)
        : getFallbackPerVersionSettings(),
    },
  };
}

export function isRestoringSnapshot(): boolean {
  return !!LOADED_SNAPSHOT_META;
}

function checkSnapshotType(snapshotType: string): void {
  if (SHOULD_SNAPSHOT_TO_DISK) {
    return;
  }
  // Dynamic workers don't yet support dedicated snapshots, so they will receive a baseline
  // snapshot from GCS even when the dedicated snapshot compat flag is enabled. Skip the
  // snapshot type validation in this case.
  if (IS_DYNAMIC_WORKER) {
    return;
  }
  if (
    !IS_EW_VALIDATING &&
    snapshotType === 'dedicated' &&
    !IS_DEDICATED_SNAPSHOT_ENABLED
  ) {
    throw new PythonWorkersInternalError(
      'Received dedicated snapshot but compat flag for dedicated snapshots is not enabled'
    );
  }

  if (
    !IS_EW_VALIDATING &&
    snapshotType !== 'dedicated' &&
    IS_DEDICATED_SNAPSHOT_ENABLED
  ) {
    throw new PythonWorkersInternalError(
      'Received non-dedicated snapshot but compat flag for dedicated snapshots is enabled'
    );
  }

  // If we have a snapshot in the bundle and the dedicated snapshot flag is enabled, then we
  // should verify that the snapshot in the bundle is a dedicated snapshot. If it is not
  // we should fail with an error.
  if (snapshotType !== 'dedicated' && IS_SECOND_VALIDATION_PHASE) {
    throw new PythonWorkersInternalError(
      'The second validation phase should receive a dedicated snapshot, got ' +
        snapshotType
    );
  }
}

export function maybeRestoreSnapshot(Module: Module): void {
  Module.noInitialRun = isRestoringSnapshot();
  Module.getMemoryPatched = getMemoryPatched;
  Module.recordFfiClosureAlloc = recordFfiClosureAlloc;
  Module.recordFfiClosureFree = recordFfiClosureFree;
  Module.recordFfiPrepClosureLoc = recordFfiPrepClosureLoc;
  // Make sure memory is large enough
  Module.growMemory(LOADED_SNAPSHOT_META?.snapshotSize ?? 0);
  enterJaegerSpan('preload_dynamic_libs', () => {
    preloadDynamicLibs(Module);
  });
  // TODO: Remove the jaeger span here
  enterJaegerSpan('remove_run_dependency', () => {
    Module.removeRunDependency('dynlibs');
  });
  if (!LOADED_SNAPSHOT_META) {
    return;
  }
  const { snapshotSize, snapshotOffset, snapshotReader, settings } =
    LOADED_SNAPSHOT_META;
  checkSnapshotType(settings.snapshotType);
  if (settings.perVersionSettings.pyodideVersion !== PYODIDE_VERSION) {
    throw new PythonWorkersInternalError(
      `Received snapshot for version ${settings.perVersionSettings.pyodideVersion}, expected version ${PYODIDE_VERSION}`
    );
  }

  enterJaegerSpan(
    'restore_wasm_linear_memory',
    () => {
      Module.growMemory(snapshotSize);
      snapshotReader.readMemorySnapshot(snapshotOffset, Module.HEAP8);
      snapshotReader.disposeMemorySnapshot();
    },
    () => ({ snapshot_type: settings.snapshotType })
  );
  // The contents of site-packages may have changed since the snapshot was collected.
  if (!KEEP_RESTORED_IMPORT_CACHES) {
    enterJaegerSpan('invalidate_caches', () => {
      invalidateCaches(Module);
    });
  }
}

function collectSnapshot(
  Module: Module,
  customSerializedObjects: CustomSerializedObjects,
  snapshotType: ArtifactBundler.SnapshotType
): void {
  if (!IS_EW_VALIDATING && !SHOULD_SNAPSHOT_TO_DISK) {
    throw new PythonWorkersInternalError(
      "Attempted to collect snapshot outside of context where it's supported."
    );
  }
  const snapshot = makeLinearMemorySnapshot(
    Module,
    customSerializedObjects,
    snapshotType
  );
  // A baseline snapshot is collected before the top level runs, so the top level still needs the
  // entropy patches that this removes.
  if (snapshotType === 'dedicated') {
    entropyAfterSnapshot(Module);
  }
  if (IS_EW_VALIDATING) {
    ArtifactBundler.storeMemorySnapshot({
      snapshot,
      // This field is no longer used but is still required by the C++
      // MemorySnapshotResult struct consumed by the validator.
      importedModulesList: [],
      snapshotType,
    });
  } else if (SHOULD_SNAPSHOT_TO_DISK) {
    DiskCache.putSnapshot('snapshot.bin', snapshot);
  } else {
    throw new PythonWorkersInternalError('Unreachable');
  }
}

/**
 * Collects a dedicated snapshot. This is only called after the top-level of the worker has been
 * run.
 */
export function maybeCollectDedicatedSnapshot(
  Module: Module,
  customSerializedObjects: CustomSerializedObjects | null
): void {
  if (!IS_CREATING_SNAPSHOT || !IS_DEDICATED_SNAPSHOT_ENABLED) {
    return;
  }

  if (PYODIDE_VERSION == PyodideVersion.V0_26_0a2) {
    // 0.26.0a2 does not support serialisation of the hiwire state, so it cannot support dedicated
    // snapshots.
    throw new PythonWorkersInternalError(
      'Dedicated snapshot is not supported for Python runtime version 0.26.0a2'
    );
  }

  if (!customSerializedObjects) {
    throw new PythonWorkersInternalError(
      'customSerializedObjects is required for dedicated snapshot'
    );
  }
  collectSnapshot(Module, customSerializedObjects, 'dedicated');
}

/**
 * Collects a baseline snapshot if appropriate. This is called prior to running
 * the top-level of the worker and crucially before the worker files are
 * mounted.
 *
 * Dedicated snapshots are collected in `maybeCollectDedicatedSnapshot`.
 */
export function maybeCollectBaselineSnapshot(
  Module: Module,
  customSerializedObjects: CustomSerializedObjects
): void {
  // In order to surface any problems that occur in `memorySnapshotDoImports` to
  // users in local development, always call it even if we aren't actually
  memorySnapshotDoImports(Module);
  if (IS_CREATING_SNAPSHOT && !IS_DEDICATED_SNAPSHOT_ENABLED) {
    collectSnapshot(Module, customSerializedObjects, 'baseline');
  }
}

export function finalizeBootstrap(
  Module: Module,
  customSerializedObjects: CustomSerializedObjects
): void {
  Module.API.config._makeSnapshot =
    IS_CREATING_SNAPSHOT &&
    PYODIDE_VERSION !== PyodideVersion.V0_26_0a2 &&
    PYODIDE_VERSION !== PyodideVersion.V0_28_2;
  enterJaegerSpan('finalize_bootstrap', () => {
    Module.API.finalizeBootstrap(
      LOADED_SNAPSHOT_META?.hiwire,
      getHiwireDeserializer(customSerializedObjects)
    );
  });
  // finalizeBootstrap overrides LD_LIBRARY_PATH. Restore it.
  simpleRunPython(
    Module,
    `import os; os.environ["LD_LIBRARY_PATH"] += ":/session/metadata/python_modules/lib/"; del os`
  );
  if (IS_CREATING_SNAPSHOT) {
    return;
  }
  Module.API.public_api.registerJsModule('_cf_internal_snapshot_info', {
    loadedSnapshot: !!LOADED_SNAPSHOT_META,
    loadedBaselineSnapshot: LOADED_SNAPSHOT_META?.settings.baselineSnapshot,
  });
}
