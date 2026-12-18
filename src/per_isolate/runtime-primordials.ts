'use strict';

// References to the runtime's own classes and their methods, immune to
// prototype pollution, as primordials.ts captures the language's built-ins.
// They are captured from GlobalNestedTypes (api/global-scope.h), not from the
// global.
//
// main-post.ts loads this module first, before it installs any class on the
// global and before any user code runs, so nothing user code does can change
// what it captures. A script that loads later finds it in the require() cache.
// It cannot load in the main phase (main.ts and the scripts it loads), where
// nativeOps('globals').getGlobalNestedTypes() throws: how a class registered
// with JSG_RESOURCE_TYPE is built depends on the compatibility flags, such as
// whether captureJsgGetter() finds a readonly property's getter on the
// prototype or reads an own property of the instance.

// TODO(soon): Remove each class from here as it moves to TypeScript.

const { ObjectFreeze, ObjectGetPrototypeOf, captureJsgGetter, uncurryThis } =
  primordials;

const globalNestedTypes = nativeOps('globals').getGlobalNestedTypes();

const AbortControllerCtor = globalNestedTypes.AbortController;
const AbortControllerAbort = uncurryThis(
  AbortControllerCtor.prototype.abort
) as (controller: AbortController, reason?: unknown) => void;
const AbortControllerSignalGet = captureJsgGetter<
  (controller: AbortController) => AbortSignal
>(AbortControllerCtor.prototype, 'signal');

const AbortSignalCtor = globalNestedTypes.AbortSignal;
const AbortSignalAbortedGet = captureJsgGetter<
  (signal: AbortSignal) => boolean
>(AbortSignalCtor.prototype, 'aborted');
const AbortSignalReasonGet = captureJsgGetter<(signal: AbortSignal) => unknown>(
  AbortSignalCtor.prototype,
  'reason'
);

const EventTargetCtor = globalNestedTypes.EventTarget;
const EventTargetPrototype = EventTargetCtor.prototype;
const EventTargetAddEventListener = uncurryThis(
  EventTargetCtor.prototype.addEventListener
) as (target: object, type: string, listener: () => void) => void;
const EventTargetRemoveEventListener = uncurryThis(
  EventTargetCtor.prototype.removeEventListener
) as (target: object, type: string, listener: () => void) => void;

// Throws for any receiver but a Blob (a File included): a brand check.
const BlobPrototypeSlice = uncurryThis(
  globalNestedTypes.Blob.prototype.slice
) as (blob: Blob, start?: number, end?: number) => Blob;

const TextDecoderCtor = globalNestedTypes.TextDecoder;

const TextDecoderDecode = uncurryThis(TextDecoderCtor.prototype.decode) as (
  decoder: TextDecoder,
  input?: BufferSource,
  options?: { stream?: boolean }
) => string;

// TextDecoder readonly properties use the JSG layout trap: prototype
// accessors under modern compat, own data properties under old dates.
const TextDecoderEncodingGet = captureJsgGetter<
  (decoder: TextDecoder) => string
>(TextDecoderCtor.prototype, 'encoding');
const TextDecoderFatalGet = captureJsgGetter<(decoder: TextDecoder) => boolean>(
  TextDecoderCtor.prototype,
  'fatal'
);
const TextDecoderIgnoreBOMGet = captureJsgGetter<
  (decoder: TextDecoder) => boolean
>(TextDecoderCtor.prototype, 'ignoreBOM');

// Response's readonly properties use the same JSG layout. Each is captured
// from the prototype that defines it: `body` is Body's, which
// Response.prototype inherits.
const ResponsePrototype = globalNestedTypes.Response.prototype;
const BodyPrototype = ObjectGetPrototypeOf(ResponsePrototype) as object;
const ResponseOkGet = captureJsgGetter<(response: Response) => boolean>(
  ResponsePrototype,
  'ok'
);
const ResponseStatusGet = captureJsgGetter<(response: Response) => number>(
  ResponsePrototype,
  'status'
);
const ResponseHeadersGet = captureJsgGetter<(response: Response) => Headers>(
  ResponsePrototype,
  'headers'
);
const ResponseRedirectedGet = captureJsgGetter<(response: Response) => boolean>(
  ResponsePrototype,
  'redirected'
);
const ResponseUrlGet = captureJsgGetter<(response: Response) => string>(
  ResponsePrototype,
  'url'
);
const ResponseBodyGet = captureJsgGetter<
  (response: Response) => ReadableStream | null
>(BodyPrototype, 'body');

const runtimePrimordials = {
  // AbortController and AbortSignal
  AbortController: AbortControllerCtor,
  AbortControllerAbort,
  AbortControllerSignalGet,
  AbortSignal: AbortSignalCtor,
  AbortSignalAbortedGet,
  AbortSignalReasonGet,

  // EventTarget
  EventTarget: EventTargetCtor,
  EventTargetPrototype,
  EventTargetAddEventListener,
  EventTargetRemoveEventListener,

  // Blob
  BlobPrototypeSlice,

  // TextDecoder
  TextDecoder: TextDecoderCtor,
  TextDecoderDecode,
  TextDecoderEncodingGet,
  TextDecoderFatalGet,
  TextDecoderIgnoreBOMGet,

  // Response
  ResponseOkGet,
  ResponseStatusGet,
  ResponseHeadersGet,
  ResponseRedirectedGet,
  ResponseUrlGet,
  ResponseBodyGet,
};

export type RuntimePrimordials = Readonly<typeof runtimePrimordials>;

module.exports = ObjectFreeze(runtimePrimordials);
