# EventSource

An informal specification of EventSource as implemented in workerd,
derived from, and kept in lockstep with, the test suite in this directory.
**The tests are the normative artifact.** The implementation is
`src/per_isolate/eventsource/eventsource.ts`, whose class subclasses the C++
EventTarget through the seam in
`src/per_isolate/events/event-target-internals.ts` and does its I/O through
`RequestIo` (`src/workerd/api/request-io.{h,c++}`).

## Interface

```webidl
[Exposed=Worker]
interface EventSource : EventTarget {
  constructor(USVString url, optional EventSourceInit eventSourceInitDict = {});
  static EventSource from(ReadableStream stream);  // Workers extension

  readonly attribute USVString url;
  readonly attribute boolean withCredentials;  // always false

  const unsigned short CONNECTING = 0;
  const unsigned short OPEN = 1;
  const unsigned short CLOSED = 2;
  readonly attribute unsigned short readyState;

  attribute EventHandler onopen;
  attribute EventHandler onmessage;
  attribute EventHandler onerror;
  undefined close();
};

dictionary EventSourceInit {
  boolean withCredentials = false;  // a truthy value throws NotSupportedError
  Fetcher fetcher;                  // Workers extension
};
```

- EventSource is always a global, with no compatibility flag.
- An EventSource can only be created within a request:
  `NotSupportedError`, from the constructor and from() alike.
- The URL must be absolute (`SyntaxError`); it is normalized as the URL
  parser does. Both arguments are converted, init's members in order,
  before anything is checked.
- `EventSource.from()` takes a ReadableStream that is neither locked nor
  disturbed, needs no receiver, and returns an EventSource that is
  already OPEN, with `url` `''`.
- `[Symbol.dispose]` is a function of its own that calls close().
- Every member is brand-checked and throws JSG's illegal-invocation
  TypeError for any other receiver. Members are enumerable, like every JSG
  member; names, lengths and constants' configurability follow
  `spec_compliant_property_attributes`.
- Where the class does not look like JSG's: its constructor inherits from
  EventTarget's, as WebIDL requires; its `prototype` is non-writable
  whatever `immutable_api_prototypes` says; and calling it without `new`
  throws the language's TypeError.

## Core semantics

- **Request:** a GET through the init's `fetcher`, else the global
  fetch(), with `Accept: text/event-stream`, `Cache-Control: no-cache`, and
  `Last-Event-ID` on a reconnection that has one: the last dispatched
  event's ID, with HTTP whitespace trimmed, as Headers trims any value.
- **Response:** a status other than 200, or a content type other than
  `text/event-stream` (parameters allowed), fails the EventSource for good
  with an `AbortError`. A redirect moves `url` and the messages' `origin`.
  A response without a body is retried once, as an end of the stream; a
  second in a row fails the EventSource. A rejected fetch() closes it
  without reconnecting.
- **Reconnection:** the end of a connected EventSource's stream fires an
  'error' (`The server disconnected.`) in CONNECTING and reconnects after
  the reconnection time, 2 seconds unless a `retry` field of ASCII digits
  set it, clamped to 1 to 10 seconds (not pinned: observable only through
  reconnection timing). The end of an EventSource.from() stream closes it.
- **Parsing** follows the HTML standard, where an empty `event` field
  dispatches a 'message', a BOM is stripped however the first chunks split
  it, an `id` containing U+0000 is ignored, a `data` field with an empty
  value dispatches empty data, and a CRLF split across chunks ends one
  line. The stream is decoded as UTF-8 with replacement. A string chunk
  from a from() stream is read as its UTF-8 bytes, any buffer or view as
  its bytes; anything else fails the EventSource with the TypeError the
  streams implementation's byte reads throw.
- **Events:** a trusted OpenEvent (whose class is not a global), trusted
  MessageEvents carrying `lastEventId` and the URL's origin (null for a
  from() source), and trusted ErrorEvents whose `error` says why. None
  bubbles or is cancelable. Messages are dispatched from the reaction to
  the read that produced them, held back by a Durable Object's input gate
  (not pinned: no cheap observable).
- **Event handlers:** onopen, onmessage and onerror are HTML event handler
  attributes, positioned at first assignment and kept across reassignment;
  any other `on<type>` property is called as EventTarget calls it.
- **close()** is idempotent and fires nothing. A listener that closes the
  EventSource drops the rest of the messages read with that one. Closing
  an EventSource.from() source cancels its stream, as does an error that
  closes it. Callbacks resumed by another request do nothing, and close()
  from another request throws.
- **Listener exceptions** under `spec_compliant_dispatch_exceptions`: a
  throwing 'open' or 'message' listener's exception is reported, the
  remaining listeners run, then the EventSource errors out with it and the
  rest of the messages are dropped. A throwing 'error' listener's exception
  is only reported. Without the flag the first throwing 'message' listener
  ends the dispatch, unreported, and errors the EventSource out.
- **Lifetime:** a pending read retains its EventSource; once the stream has
  ended, nothing does, nor once a from() source is closed and its read
  cancelled (not pinned). An event wrapped before dispatch keeps its target
  alive until the event is swept, so the EventSource can outlive its
  stream's end by a major GC; `gc.js` allows three.
- **Prototype pollution:** built-ins are reached only through primordials,
  and captured before any user code runs, so a Worker that replaces them
  before it first touches EventSource still gets the originals.

## Compatibility flags

| Flag (enable date) | Selects | Unflagged behavior tested by |
| --- | --- | --- |
| `set_tostring_tag` (2024-09-26) | `[object EventSource]` branding | `legacyToStringTag` |
| `spec_compliant_dispatch_exceptions` (2026-09-15) | reporting listener exceptions | `legacyThrowingMessageListener` |
| `spec_compliant_property_attributes` (dateless) | accessor names; lengths; non-configurable constants; the global as an own property | the main cells (the `-opt-in` cell enables it) |
| `immutable_api_prototypes` (dateless) | nothing: the constructor's `prototype` is non-writable regardless | `constructorAttributes` (the `-opt-in` cell enables it) |

The main cells pin the two dated flags on; the legacy cell pins them off
by their disable names, so every cell keeps its `@all-compat-flags`
variant. The main cells also pin `nodejs_compat` (`node:assert`,
`node:util`), `enable_weak_ref` and `rpc` (for `gc.js`), and
`streams_enable_constructors`.

The `-ts-streams` cell reads the TypeScript streams, which the
`TS_WEB_STREAMS` autogate selects for the whole process, with
`spec_compliant_streams`. The `-ts-streams-compat` cell reads them with
the flag off (`legacy_streams`), where they reproduce the C++ behaviors.
`flags.js` learns which streams a cell reads from the cell's
`USING_TS_IMPL` binding. The
other cells' `@all-autogates` variants leave that autogate out
(`all_autogates_variant_excludes` in `BUILD.bazel`).

## Assertion catalogue

| Module | Asserts |
| --- | --- |
| `api-surface.js` | static and prototype members, attributes, names and lengths; key order; prototype chains; constructor attributes; runtime class marks; toStringTag branding; dispose member; no own instance properties; the global |
| `inspect.js` | `util.inspect()` of an EventSource and of `EventSource.prototype` |
| `construction.js` | `new` required; URL conversion and errors; absolute URLs; init, `withCredentials` and `fetcher` checks; conversion order; initial state; module scope refused |
| `illegal-invocation.js` | every member brand-checked against every non-EventSource receiver |
| `from.js` | argument checks; locked and disturbed streams; no receiver; synchronous open; reading to the end; chunk kinds; string chunks; non-byte chunks |
| `parser.js` | data joining; ignored lines; leading space; line endings, split CRLFs included; unterminated events; BOMs, split ones included; UTF-8; named and empty event fields; last event ID, `id` with U+0000 included; empty data; WPT format cases |
| `request.js` | request headers; a rejected fetch() closes |
| `response.js` | status; content type; redirects; responses without a body |
| `reconnection.js` | end of stream reconnects; Last-Event-ID, its whitespace, and the last dispatched event's ID; `retry` |
| `event-shapes.js` | OpenEvent, MessageEvent and ErrorEvent shapes |
| `handlers.js` | default null; positional ordering; `on<type>` for a named event |
| `close.js` | idempotent and silent; dispose, which ignores a patched close(); closing from a listener; cancelling a from() stream |
| `listener-exceptions.js` | throwing 'message', 'open' and 'error' listeners |
| `context.js` | cross-request callbacks and close(), with and without `handle_cross_request_promise_resolution`; close during reconnection; same-request delivery |
| `gc.js` | pending reads retain, ended streams release, for native and JavaScript sources and in a Durable Object |
| `pollution.js` | from() and connected delivery under patched built-ins |
| `first-touch-worker.js` | a Worker of its own (`events-eventsource-first-touch`, in the main cells), which replaces built-ins at its top level before it first touches EventSource: from() and a connection use none of them |
| `legacy-shape.js` | `[object Object]` |
| `legacy-listener-exceptions.js` | the first throwing listener ends the dispatch, unreported |
| `server.js` | the event streams connected EventSources fetch, through `subrequest` |
| `context-worker.js` | `context.js`'s fixture services |
| `flags.js` | the flags the suite branches on |
| `helpers.js` | descriptor attribute strings; streams; event waiting and recording |

## Web Platform Tests

`src/wpt` runs the eventsource WPTs, but most need a base URL to resolve
relative URLs, which workerd lacks, or browser features (workers, CORS,
credentials). The format cases are adapted here instead, through
EventSource.from() or `server.js`: `format-bom-2`,
`format-data-before-final-empty-line`, `format-field-data`,
`format-field-event-empty`, `format-field-parsing`,
`format-leading-space`, `format-newlines` and `format-null-character`.

## Tests that live elsewhere (by design)

- `eventSourceLegacyError` in
  `src/workerd/api/tests/legacy-dispatch-exceptions-test.js`, which pins
  the legacy dispatch policy across several APIs at once.
