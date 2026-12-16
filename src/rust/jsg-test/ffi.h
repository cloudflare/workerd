// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/jsg/jsg.h>
#include <workerd/rust/jsg/ffi.h>
#include <workerd/rust/jsg/v8.rs.h>

#include <rust/cxx.h>
#include <v8-isolate.h>

#include <kj/function.h>
#include <kj/memory.h>

namespace workerd {
class TestIsolate;

namespace rust::jsg_test {

using v8::Isolate;

struct EvalResult;

class TestBootstrapModules;

class EvalContext {
 public:
  EvalContext(v8::Isolate* isolate, v8::Local<v8::Context> context);
  ~EvalContext() noexcept(false);

  EvalResult eval(::rust::Str code, kj::Maybe<::rust::Str> resourceName) const;
  // Catches an exception with a `v8::TryCatch` and then, without resetting it, evaluates `code`,
  // as C++ that runs JavaScript while its TryCatch holds a caught exception does.
  EvalResult eval_with_caught_exception(::rust::Str code) const;
  // Has `registerModules` add builtin modules, then calls the callback of the one named
  // `specifier`, as importing it does. Returns its exports, or the exception it threw.
  EvalResult call_builtin_module(
      ::rust::Fn<void(::workerd::rust::jsg::ModuleRegistry&)> registerModules,
      ::rust::Str specifier) const;
  void set_global(::rust::Str name, ::workerd::rust::jsg::Local value) const;
  // Makes `exports` the exports of the loaded bootstrap module named `specifier`, among which the
  // deserializer looks up classes implemented in JavaScript (jsg::BootstrapModules), until the
  // context's callback returns.
  void set_bootstrap_module(::rust::Str specifier, ::workerd::rust::jsg::Local exports) const;

  v8::Isolate* v8Isolate;
  v8::Global<v8::Context> v8Context;

 private:
  mutable kj::Maybe<kj::Own<TestBootstrapModules>> bootstrapModules;
};

// Forward-declared; defined by the CXX-generated lib.rs.h header.
enum class FastApi : uint8_t;

// Testing harness that provides a simple V8 isolate for Rust JSG testing
class TestHarness {
 public:
  // Use create_test_harness() instead - it ensures proper V8 stack scope
  TestHarness(::workerd::jsg::V8StackScope& stackScope,
      ::rust::Slice<const uint8_t> flags,
      FastApi fastApi);

  // Runs a callback within a proper V8 context and stack scope
  // The callback receives the data pointer, isolate and a context
  void run_in_context(size_t data, ::rust::Fn<void(size_t, Isolate*, EvalContext&)> callback) const;

  // Drops the realm, as the isolate's teardown does first, then calls the callback with the data
  // pointer and runs a full GC, all under the isolate lock. Nothing but the harness's destructor
  // may use the harness afterwards.
  void drop_realm_then_gc(size_t data, ::rust::Fn<void(size_t)> callback) const;

  // Takes the realm's cached templates and resets them, under the isolate lock, as the
  // PREPARE_SNAPSHOT pipeline does before CreateBlob().
  void take_realm_templates() const;

 private:
  mutable kj::Own<TestIsolate> isolate;
  mutable v8::Locker locker;
  mutable v8::Isolate::Scope isolateScope;
  mutable kj::Maybe<::rust::Box<::workerd::rust::jsg::Realm>> realm;
};

// `flags` is a canonical `CompatibilityFlags` message. It sets the Rust realm's flags and, as
// `Worker::Isolate` does, the isolate-level JSG switches derived from them.
kj::Own<TestHarness> create_test_harness(::rust::Slice<const uint8_t> flags, FastApi fast_api);

// Has `registerTypes` register types, describes them in an RTTI context whose compatibility flags
// are `flags`, as the RTTI encoder does, and returns the context's encoded structure groups.
::rust::Vec<uint8_t> describe_registered_types(::rust::Slice<const uint8_t> flags,
    ::rust::Fn<void(::workerd::rust::jsg::ModuleRegistry&)> registerTypes);

// Builds a startup snapshot the way a Worker's zygote does and starts an isolate from it. Calls
// `topLevel` in a context of the zygote, with its Rust realm created from `flags`, and then, if the
// snapshot was created, `restored` in the context of a new isolate started from it. Returns why the
// zygote failed, or an empty string if it did not.
::rust::String snapshot_round_trip(::rust::Slice<const uint8_t> flags,
    size_t topLevelData,
    ::rust::Fn<void(size_t, Isolate*, EvalContext&)> topLevel,
    size_t restoredData,
    ::rust::Fn<void(size_t, Isolate*, EvalContext&)> restored);

// Forward-declared; defined by the CXX-generated lib.rs.h header.
enum class GcType : uint8_t;

// Triggers garbage collection for testing purposes.
void request_gc(Isolate* isolate, GcType gc_type);

// Requests a termination and runs JavaScript until V8 delivers it. On return the termination
// exception is pending and `isolate->IsExecutionTerminating()` is true, as after a script that
// was terminated.
void terminate_and_deliver(Isolate* isolate);

// Runs the isolate's pending microtasks, as the event loop does after each task.
void run_microtasks(Isolate* isolate);

// Calls `callback` with the isolate unlocked, then locks it again.
void run_unlocked(Isolate* isolate, size_t data, ::rust::Fn<void(size_t)> callback);

// Calls `callback` with KJ logging at every severity, from INFO up, and returns what it logged on
// this thread, each as "<severity>: <text>", without writing it to stderr. Logging is restored to
// its previous severity afterwards.
::rust::Vec<::rust::String> capture_kj_logs(size_t data, ::rust::Fn<void(size_t)> callback);

// Throws a FAILED kj::Exception with `description`.
void fail_with_kj_exception(::rust::Str description);

// v8::HeapStatistics::used_global_handles_size() of the isolate.
size_t used_global_handles_size(Isolate* isolate);

// v8::HandleScope::NumberOfHandles() of the isolate.
int number_of_handles(Isolate* isolate);

// The external memory that embedders have attributed to the isolate: the total V8 keeps of
// AdjustAmountOfExternalAllocatedMemory() calls, which v8::HeapStatistics does not report.
int64_t external_memory(Isolate* isolate);

// Takes a heap snapshot of the isolate and returns it serialized as JSON.
::rust::String take_heap_snapshot(Isolate* isolate);

// sizeof(::workerd::rust::jsg::Wrappable).
size_t rust_wrappable_size();

// Creates the wrapper of a C++ Wrappable: an opaque wrapper (jsg::wrapOpaque()), whose CppHeap
// pointer has a C++ tag. Used to test that Rust unwrap rejects the wrappers of C++ objects.
::workerd::rust::jsg::Local create_cpp_wrapped_object(Isolate* isolate);

// Calls a function that C++ JSG wrapped (Lock::wrapReturningFunction()), whose data is also an
// opaque wrapper, and returns whether rust::jsg::fci_get_data_wrappable() finds a Rust Wrappable
// in it.
bool cpp_wrapped_function_data_is_rust_wrappable(Isolate* isolate);

// Returns an empty v8::MaybeLocal, to test how it reaches Rust.
::workerd::rust::jsg::MaybeLocal empty_maybe_local();

// Returns whether `value` is empty as a v8::MaybeLocal, to test what Rust passes for `None`.
bool cpp_sees_empty_maybe_local(::workerd::rust::jsg::MaybeLocal value);

// Serializes `value` into `result` with C++ JSG's jsg::Serializer, for comparison with Rust JSG's.
// Returns false if serialization throws, leaving the exception pending.
bool cpp_serialize(
    Isolate* isolate, ::workerd::rust::jsg::Local value, ::rust::Vec<uint8_t>& result);
// Serializes `value` as cpp_serialize() does, but with an ExternalHandler that serializes every
// function and Proxy as an external, as the RPC ExternalHandler does. Returns false if
// serialization throws, leaving the exception pending.
bool cpp_serialize_with_external_handler(
    Isolate* isolate, ::workerd::rust::jsg::Local value, ::rust::Vec<uint8_t>& result);
// Deserializes `data` with C++ JSG's jsg::Deserializer. Returns none if deserialization throws,
// leaving the exception pending: a KJ exception becomes a JavaScript one, as a JSG method's glue
// makes it one.
::workerd::rust::jsg::MaybeLocal cpp_deserialize(
    Isolate* isolate, ::rust::Slice<const uint8_t> data);
// The serialization tags that C++ JSG reads itself, as rpc::SerializationTag (worker-interface.capnp)
// numbers them: invalid, nativeError, jsSerializable, domExceptionV3 and quotaExceededError.
::rust::Vec<uint32_t> cpp_reserved_serialization_tags();
// Throws the KJ exception C++ JSG's jsg::Lock::exceptionToKj() creates for `value`, for
// comparison with Rust JSG's. Returns false if creating it threw, leaving the exception pending.
bool cpp_exception_to_kj(Isolate* isolate, ::workerd::rust::jsg::Local value);

// Converts `exception` to a kj::Exception and back, as C++ JSG does. Returns none if converting it
// threw, leaving that exception pending.
::workerd::rust::jsg::MaybeLocal cpp_tunnel_exception(
    Isolate* isolate, ::workerd::rust::jsg::Local exception);

// The key of the V8 private property `name`, as the per-isolate bootstrap's
// nativeOps('util').getPrivateSymbol() gives it to JavaScript.
::workerd::rust::jsg::Local private_symbol(Isolate* isolate, ::rust::Str name);

// Disallows JavaScript execution, as jsg::DisallowJavaScriptScope does for JSG code, without V8's
// own guard, or allows it again.
void set_javascript_execution_disallowed(Isolate* isolate, bool disallowed);

// A KJ async object (kj::AsyncObject), as KJ I/O objects are, whose destruction
// kj::DisallowAsyncDestructorsScope makes fatal.
struct TestAsyncObject: kj::AsyncObject {};

kj::Own<TestAsyncObject> new_test_async_object();

// Installs KJ's crash and std::terminate() handlers so an unhandled kj::Exception prints its
// description to stderr before exiting, even when the C++ runtime's default terminate handler is
// silent (MSVC, libc++abi built with LIBCXXABI_SILENT_TERMINATE).
void print_stack_trace_on_crash();

// Allows or disallows eval() and WebAssembly compilation, as jsg::Lock::setAllowEval() does.
void set_allow_eval(Isolate* isolate, bool allow);

// Makes a WebAssembly.Module from `module` without recompiling it, as C++ code that Rust hands a
// compiled module to does. Throws a KJ exception if V8 creates none.
::workerd::rust::jsg::Local wasm_module_object_from_compiled_module(
    Isolate* isolate, kj::Own<::workerd::rust::jsg::CompiledWasmModule> module);

// Returns whether `a` and `b` belong to the same v8::IsolateGroup.
bool isolates_share_group(Isolate* a, Isolate* b);

// Configures the process's autogates to exactly `names`, each without the `workerd-autogate-`
// prefix, ignoring WORKERD_ALL_AUTOGATES.
void set_autogates_for_test(::rust::Slice<const ::rust::Str> names);
// Deinitializes the autogate configuration, so that the gates follow WORKERD_ALL_AUTOGATES again.
void deinit_autogates_for_test();

// Holds a value the way C++ code holds one that Rust created: calls `create`, keeps its result
// only in a v8::Global while a full GC runs, and calls `check` with it. Then resets the Global
// and runs a full GC again. Neither call's handles outlive the call.
void hold_across_gc(Isolate* isolate,
    ::rust::Fn<::workerd::rust::jsg::MaybeLocal(Isolate*)> create,
    ::rust::Fn<void(Isolate*, ::workerd::rust::jsg::Local)> check);

// Calls `callback` in a new C++ jsg::AsyncContextFrame that stores `value` under the tests'
// storage key, as AsyncLocalStorage.run() does, then makes the previous frame current again.
void run_in_async_context(Isolate* isolate,
    ::workerd::rust::jsg::Local value,
    size_t data,
    ::rust::Fn<void(size_t)> callback);

// The value the current async context frame stores under the tests' storage key, or empty in the
// root frame or a frame that stores none.
::workerd::rust::jsg::MaybeLocal async_context_value(Isolate* isolate);

// Returns whether C++ jsg::AsyncContextFrame::current() finds no frame, i.e. sees the root frame.
bool cpp_sees_root_frame(Isolate* isolate);

// C++ JSG's functions for the description of a failure (jsg/exception.h and jsg/util.h), which
// Rust JSG reimplements: jsg-test checks that both agree.
bool cpp_is_tunneled_exception(::rust::Slice<const uint8_t> description);
::rust::Vec<uint8_t> cpp_strip_remote_exception_prefix(::rust::Slice<const uint8_t> description);
bool cpp_is_exception_from_input_gate_broken(::rust::Slice<const uint8_t> description);
kj::Exception cpp_add_remote_exception_prefix_if_tunneled(kj::Exception exception);
// jsg::maybeAddDurableObjectId() of `exception`, with `durableObjectId` if `hasId`, else none.
kj::Exception cpp_maybe_add_durable_object_id(
    kj::Exception exception, bool hasId, ::rust::Str durableObjectId);
// jsg::getDurableObjectId() of `exception`, or an empty string if it has none. Throws if the id
// isn't UTF-8.
::rust::String cpp_durable_object_id(kj::Exception exception);

// Sets `buffer`'s V8 detach key to `key`, so detaching it without a matching key fails.
void set_array_buffer_detach_key(
    ::workerd::rust::jsg::Local buffer, ::workerd::rust::jsg::Local key);

}  // namespace rust::jsg_test

}  // namespace workerd
