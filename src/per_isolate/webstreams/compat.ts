'use strict';

// The compatibility flags that select how closely the TypeScript streams
// follow the WHATWG Streams spec, read once as this module loads. Bootstrap
// modules evaluate once per context, from main-post.ts or later, where the
// flags are known, so each member holds the flag of the context's worker.
// A leaf module: requires nothing.

const flags = nativeOps('bootstrap').getCompatFlags();

function isSet(name: string): boolean {
  return flags[name] === true;
}

const compatFlags = {
  // True for a worker without spec_compliant_streams. The TypeScript
  // implementation then reproduces the C++ implementation's behaviors,
  // including where those depart from the spec. Each branch this selects is
  // tagged `cpp-compat (<ID>)`, naming the divergence it reproduces (see
  // AGENTS.md for what the IDs refer to).
  cppCompat: !isSet('spec_compliant_streams'),

  // Whether the worker has pedantic_wpt. With cppCompat, the implementation
  // consults it where the C++ implementation does.
  pedanticWpt: isSet('pedantic_wpt'),

  // Whether the worker has streams_no_default_auto_allocate_chunk_size. With
  // cppCompat, the implementation consults it where the C++ implementation
  // does.
  noAutoAllocateChunkSize: isSet('streams_no_default_auto_allocate_chunk_size'),

  // Whether the worker has internal_writable_stream_abort_clears_queue. With
  // cppCompat, an identity stream's abort waits for the write in flight
  // without it, as the C++ implementation's does.
  abortClearsQueue: isSet('internal_writable_stream_abort_clears_queue'),

  // Whether the worker has fixup-transform-stream-backpressure. With
  // cppCompat, a TransformStream's enqueue() sets backpressure only with it,
  // as the C++ implementation's does.
  fixupTransformBackpressure: isSet('fixup-transform-stream-backpressure'),

  // Whether the worker has encoder_stream_spec_compliant_backpressure. With
  // cppCompat, the encoders' readable side has a high-water mark of 1 without
  // it, as the C++ implementation's does.
  encoderSpecBackpressure: isSet('encoder_stream_spec_compliant_backpressure'),

  // Whether the worker has writable_stream_spec_compliant_writer. With
  // cppCompat, the writer of a standard writable keeps the C++
  // implementation's acquire, write and release behaviors without it.
  specCompliantWriter: isSet('writable_stream_spec_compliant_writer'),

  // Whether the worker has pipe_to_backward_propagation. With cppCompat, a
  // pipe into a JavaScript-backed writable that errors or closes settles as
  // the C++ implementation's did without it.
  pipeToBackwardPropagation: isSet('pipe_to_backward_propagation'),

  // Whether the worker has capture_async_api_throws. With cppCompat, where
  // the C++ implementation throws from inside a promise-returning method, the
  // throw escapes synchronously without it, as jsg lets it.
  captureAsyncApiThrows: isSet('capture_async_api_throws'),

  // Whether the worker has workers_api_getters_setters_on_prototype. With
  // cppCompat, the stream classes' attributes are own properties of each
  // instance without it, as JSG makes them (see legacyInstanceProperties in
  // common.ts).
  gettersSettersOnPrototype: isSet('workers_api_getters_setters_on_prototype'),

  // Whether the worker has streams_enable_constructors, which gates the
  // public ReadableStream and WritableStream constructors and, with
  // cppCompat, the controller and BYOB request globals.
  streamsEnableConstructors: isSet('streams_enable_constructors'),

  // Whether the worker has transformstream_enable_standard_constructor,
  // without which `new TransformStream()` makes an identity transform.
  standardTransformConstructor: isSet(
    'transformstream_enable_standard_constructor'
  ),

  // Whether the worker has internal_stream_byob_return_view. With cppCompat, a
  // done read(view) of a stream C++ implements as an internal one has its
  // empty view only with it, as the C++ implementation's does.
  byobReturnView: isSet('internal_stream_byob_return_view'),

  // Whether the worker has streams_byob_reader_detaches_buffer. With cppCompat,
  // a read(view) of a stream C++ implements as an internal one leaves the
  // caller's buffer attached without it, as the C++ implementation's does.
  byobDetachesBuffer: isSet('streams_byob_reader_detaches_buffer'),

  // Whether the worker has set_tostring_tag.
  setToStringTag: isSet('set_tostring_tag'),

  // Whether the worker has enable_fast_jsg_struct. With cppCompat, an object
  // JSG would build from a C++ struct consults it: with the flag, JSG sets an
  // absent optional field to undefined rather than leaving it out.
  fastJsgStruct: isSet('enable_fast_jsg_struct'),

  // Whether the worker has spec_compliant_property_attributes. With
  // cppCompat, a constructor whose length the C++ implementation's JSG
  // declares as 0 without it has its required-argument count with it.
  specCompliantPropertyAttributes: isSet('spec_compliant_property_attributes'),
};

export type CompatFlags = typeof compatFlags;

module.exports = compatFlags;
