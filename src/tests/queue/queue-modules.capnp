@0xd4b0c56a8f1e3b27;

using Workerd = import "/workerd/workerd.capnp";

# Modules and flags of queue-cpp.wd-test, which runs them against the C++
# WorkerQueue. Each worker's QUEUE binding sends to the worker itself, whose
# fetch() (backend.js) records each request and answers it.

const modules :List(Workerd.Worker.Module) = [
  (name = "main", esModule = embed "main.js"),
  (name = "backend", esModule = embed "backend.js"),
  (name = "api-surface", esModule = embed "api-surface.js"),
  (name = "sequence", esModule = embed "sequence.js"),
  (name = "calls", esModule = embed "calls.js"),
  (name = "jsg-messages", esModule = embed "jsg-messages.js"),
];

# Date-gated flags that change what the binding does, pinned on here and off
# in legacyFlags, so that the `@` and `@all-compat-flags` variants agree:
#   capture_async_api_throws: send() and sendBatch() reject, rather than
#     throw, when an argument fails to convert or a message to serialize;
#   set_tostring_tag: the prototype has a Symbol.toStringTag;
#   queues_json_messages: a message without a content type is JSON, not V8;
#   queue_expose_error_codes: a failed send or batch reports the error cause
#     and code headers rather than the status text;
#   enable_fast_jsg_struct: a resolved value has an own undefined
#     oldestMessageTimestamp when there is none, rather than no such key.
# All three lists turn spec_compliant_property_attributes off, which changes
# method lengths, so that prototypeShape does not change when that flag gets
# a date; specAttributesFlags turns it on.
const flags :List(Text) = [
  "nodejs_compat",
  "capture_async_api_throws",
  "set_tostring_tag",
  "queues_json_messages",
  "queue_expose_error_codes",
  "enable_fast_jsg_struct",
  "no_spec_compliant_property_attributes",
];

const legacyFlags :List(Text) = [
  "nodejs_compat",
  "do_not_capture_async_api_throws",
  "do_not_set_tostring_tag",
  "no_queues_json_messages",
  "no_queue_expose_error_codes",
  "disable_fast_jsg_struct",
  "no_spec_compliant_property_attributes",
];

# The Queue flags of a Worker dated from 2024-03-18 to 2026-03-11, which has
# queues_json_messages but not queue_expose_error_codes, so that a failed send
# reports its status text while a message without a content type is JSON.
# Only the two Queue flags follow that range. The other date-gated flags are
# pinned on, as in `flags`, although set_tostring_tag (2024-09-26) and
# enable_fast_jsg_struct (2025-12-03) turn on only partway through it.
const noErrorCodesFlags :List(Text) = [
  "nodejs_compat",
  "capture_async_api_throws",
  "set_tostring_tag",
  "queues_json_messages",
  "no_queue_expose_error_codes",
  "enable_fast_jsg_struct",
  "no_spec_compliant_property_attributes",
];

# The binding under spec_compliant_property_attributes, which changes method
# lengths. "experimental" is there for as long as that flag is marked
# $experimental in compatibility-date.capnp.
const specAttributesModules :List(Workerd.Worker.Module) = [
  (name = "spec-attributes", esModule = embed "spec-attributes.js"),
];

const specAttributesFlags :List(Text) = [
  "nodejs_compat",
  "experimental",
  "spec_compliant_property_attributes",
];

# Makes the queue calls whose spans spansTailWorker checks, sending to
# spansBackendWorker. spansTailWorker calls its entrypoints.
const spansWorker :Workerd.Worker = (
  modules = [(name = "spans", esModule = embed "spans.js")],
  compatibilityFlags = ["nodejs_compat", "experimental"],
  bindings = [(name = "QUEUE", queue = "queue-spans-backend")],
  streamingTails = ["queue-spans-tail"],
);

const spansBackendWorker :Workerd.Worker = (
  modules = [
    (name = "spans-backend", esModule = embed "spans-backend.js"),
    (name = "backend", esModule = embed "backend.js"),
  ],
  compatibilityFlags = ["nodejs_compat"],
);

const spansTailWorker :Workerd.Worker = (
  modules = [(name = "spans-tail", esModule = embed "spans-tail.js")],
  compatibilityFlags = ["nodejs_compat", "experimental"],
  bindings = [
    (name = "SPAN_SEND", service = (name = "queue-spans", entrypoint = "spanSend")),
    (name = "SPAN_SEND_BATCH", service = (name = "queue-spans", entrypoint = "spanSendBatch")),
    (name = "SPAN_METRICS", service = (name = "queue-spans", entrypoint = "spanMetrics")),
    (name = "SPAN_SEND_FAILED", service = (name = "queue-spans", entrypoint = "spanSendFailed")),
    (name = "SPAN_SEND_BATCH_FAILED",
      service = (name = "queue-spans", entrypoint = "spanSendBatchFailed")),
    (name = "SPAN_SEND_INVALID",
      service = (name = "queue-spans", entrypoint = "spanSendInvalid")),
  ],
);
