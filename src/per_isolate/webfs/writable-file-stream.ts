'use strict';

// FileSystemWritableFileStream - the File System Access API's writable file
// handle.
//
// The file semantics are done by a native context obtained from
// nativeOps('filesystem').createFileSystemWriteContext(); this module owns only
// the stream wiring. See FileSystemWriteContextHandle in
// src/workerd/api/filesystem.h.
//
// CONSTRUCTION
//
// Nothing constructs this from JavaScript: the class has no user-reachable
// constructor and instances come only from FileSystemFileHandle.createWritable().
// That method is a C++ JSG method, so the TypeScript version is installed over
// it on the prototype by main-post.ts, through webstreams/installer, and
// createWritable() below is what runs. The C++ createWritable() stays in place
// and is what runs when the TypeScript streams are off.
//
// WRITES BYPASS THE QUEUE
//
// write(), seek() and truncate() do not enqueue anything. They reach the native
// context directly, exactly as the C++ methods do, so a write is complete when
// its promise settles rather than when the queue drains. Chunks written through
// a writer (or by pipeTo) go through the sink instead, which lands in the same
// context.
//
// write() additionally acquires and immediately releases a writer. Acquiring
// is what makes a stream already locked to a writer fail, and it is the C++
// behavior being preserved. seek() and truncate() deliberately do not do this,
// so they succeed on a locked stream.
//
// FAILURES
//
// JSG rejects the promise of a method for a locked stream or an argument that
// does not convert, or throws without capture_async_api_throws. It throws for
// a foreign `this` either way. The methods here do the same, whatever
// spec_compliant_streams is. The native context's methods are JSG's, so the
// arguments passed on to them need nothing more.
//
// TRANSACTIONAL
//
// Writes land in a temporary file and the VFS lock is held from createWritable()
// until close() or abort(). close() replaces the original file's contents;
// abort() discards them. A stream that is never closed nor aborted leaves the
// lock held until the context is collected.

import type {
  UnderlyingSink,
  WritableStream as WritableStreamType,
  WritableStreamDefaultWriter as WritableStreamDefaultWriterType,
} from '../webstreams/types';
import type { CompatFlags } from '../webstreams/compat';
import type { RuntimeClassHelpers } from '../runtime-class';
import type { SerializationHelpers } from '../serialization';

const {
  DOMException,
  ObjectDefineProperties,
  PromiseReject,
  PromiseResolve,
  SymbolToStringTag,
  TypeError,
} = primordials;

const { createFileSystemWriteContext } = nativeOps('filesystem');

const {
  kNullProtoObject,
  kEnumerable,
  UnderlyingSinkRecord,
} = require('webstreams/common');
// main-post.ts loads this module, so the flags are known.
const { captureAsyncApiThrows } = require('webstreams/compat') as CompatFlags;
const { markAsInternalClass, removeToStringTagUnlessFlagged } =
  require('runtime-class') as RuntimeClassHelpers;
const { markUncloneable } = require('serialization') as SerializationHelpers;

const {
  WritableStream,
  internalsForPipe: { isWritableStreamLocked, acquireWriter, writerRelease },
} = require('webstreams/writable') as {
  WritableStream: typeof WritableStreamType;
  internalsForPipe: {
    isWritableStreamLocked(stream: unknown): boolean;
    acquireWriter(stream: unknown): WritableStreamDefaultWriterType<unknown>;
    writerRelease(writer: WritableStreamDefaultWriterType<unknown>): void;
  };
};

// Gates the constructor. createWritable() is the only holder, so `new
// FileSystemWritableFileStream()` from user code cannot produce an instance -
// matching `constructor() = delete` on the C++ class.
const kConstruct = {};

// Fails a promise-returning method as JSG does; see FAILURES above.
function failMethod(error: unknown): Promise<never> {
  if (captureAsyncApiThrows) return PromiseReject(error);
  throw error;
}

function isActualObject(value: unknown): boolean {
  return value != null && typeof value === 'object';
}

class FileSystemWritableFileStream extends WritableStream<unknown> {
  #context: FileSystemWriteContext;

  // A rest parameter, so that the constructor's length is 0, as WebIDL gives an
  // interface without a constructor operation.
  constructor(...args: [marker?: unknown, context?: FileSystemWriteContext]) {
    if (args[0] !== kConstruct) {
      throw new TypeError('Illegal constructor');
    }
    // The sink closures capture the context rather than `this`, which is in its
    // temporal dead zone until super() returns.
    const ctx = args[1] as FileSystemWriteContext;
    // A record, as the webstreams' own sinks are: the stream is the runtime's,
    // which a worker without streams_enable_constructors can make, as in C++.
    const sink = new UnderlyingSinkRecord(
      (): void => {
        ctx.discard();
      }, // abort
      (): Promise<void> => ctx.commit(), // close
      undefined, // start
      undefined, // type
      (chunk: unknown): Promise<void> => ctx.write(chunk as ArrayBuffer) // write
    ) as UnderlyingSink<unknown>;
    super(sink);
    // Without spec_compliant_streams, a WritableStream's mark carries C++'s
    // message for one cloned outside RPC. In C++ this class is a type of its
    // own, with no serializer, so an instance has the default message.
    markUncloneable(this);
    this.#context = ctx;
  }

  #getContext(): FileSystemWriteContext {
    if (!isActualObject(this) || !(#context in this)) {
      throw new TypeError('Illegal invocation');
    }
    return this.#context;
  }

  write(data: unknown): Promise<void> {
    const context = this.#getContext();
    // Acquiring the writer is what rejects a stream that is already locked. The
    // message says "reader" because that is what C++ says; it is preserved so
    // both implementations report the same thing.
    if (isWritableStreamLocked(this)) {
      return failMethod(
        new TypeError('Cannot write to a stream that is locked to a reader')
      );
    }
    const writer = acquireWriter(this);
    try {
      return context.write(data as ArrayBuffer);
    } finally {
      // Released before the returned promise settles, as the C++ KJ_DEFER does.
      writerRelease(writer);
    }
  }

  seek(position: unknown): Promise<void> {
    return this.#getContext().seek(position as number);
  }

  truncate(size: unknown): Promise<void> {
    return this.#getContext().truncate(size as number);
  }
}

// JSG sets the tag only under set_tostring_tag; without the flag, it is
// removed below.
ObjectDefineProperties(FileSystemWritableFileStream.prototype, {
  __proto__: kNullProtoObject,
  write: kEnumerable,
  seek: kEnumerable,
  truncate: kEnumerable,
  [SymbolToStringTag]: {
    __proto__: kNullProtoObject,
    value: 'FileSystemWritableFileStream',
    writable: false,
    enumerable: false,
    configurable: true,
  },
});
// JSG's mark, which the C++ FileSystemWritableFileStream carries; see
// markAsRuntimeClass().
markAsInternalClass(FileSystemWritableFileStream.prototype);
removeToStringTagUnlessFlagged(FileSystemWritableFileStream.prototype);

// Mirrors how JSG unwraps `jsg::Optional<FileSystemCreateWritableOptions>`:
// undefined and null give an empty bag, any object has its field read with
// ToBoolean, and a primitive is a TypeError. Arrays and functions are objects
// here, as they are to v8::Value::IsObject(), so they are accepted and simply
// have no field. The message reproduces the one JSG generates.
function readKeepExistingData(options: unknown): boolean {
  if (options === undefined || options === null) return false;
  if (typeof options !== 'object' && typeof options !== 'function') {
    throw new TypeError(
      "Failed to execute 'createWritable' on 'FileSystemFileHandle': " +
        "parameter 1 is not of type 'FileSystemCreateWritableOptions'."
    );
  }
  // A user-provided bag, so ordinary property access and ToBoolean are correct.
  return !!(options as { keepExistingData?: unknown }).keepExistingData;
}

// Installed over FileSystemFileHandle.prototype.createWritable by main-post.ts.
//
// Deliberately not an async function. A file that cannot be opened is always a
// rejection, a foreign receiver always a synchronous throw, and a bad option bag
// one or the other (see FAILURES above). An async function would reject for all
// three.
//
// The option bag is read before the receiver is checked, the opposite of JSG's
// order. A call that is wrong in both ways fails for the bag, where C++ throws
// for the receiver.
function createWritable(
  this: unknown,
  options?: unknown
): Promise<FileSystemWritableFileStream> {
  let keepExistingData: boolean;
  try {
    keepExistingData = readKeepExistingData(options);
  } catch (err) {
    return failMethod(err);
  }
  try {
    const context = createFileSystemWriteContext(
      this as object,
      keepExistingData
    );
    return PromiseResolve(
      new FileSystemWritableFileStream(kConstruct, context)
    );
  } catch (err) {
    // A DOMException means the file could not be opened, which createWritable
    // reports by rejecting. Anything else is the receiver check failing, which
    // V8 does before JSG's code runs, and so throws.
    if (err instanceof DOMException) {
      return PromiseReject(err);
    }
    throw err;
  }
}

module.exports = {
  FileSystemWritableFileStream,
  createWritable,
};
