// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "ffi.h"

#include <workerd/rust/capnp-kj/ffi.rs.h>

#include <capnp/serialize.h>

namespace workerd::rust::capnp_kj {

namespace {

// A Rust message, read in place by C++.
class RustMessageReader {
 public:
  explicit RustMessageReader(const RustMessage& message);
  KJ_DISALLOW_COPY_AND_MOVE(RustMessageReader);

  capnp::AnyPointer::Reader getRoot();
  // Total words used across the Rust message's segments, including the root pointer.
  uint64_t wordCount() const;

 private:
  RustMessageReader(const RustMessage& message, RustSegments segs);

  kj::ArrayPtr<const capnp::word> firstSegment;
  // Every segment, when there are more than one.
  kj::Array<kj::ArrayPtr<const capnp::word>> allSegments;
  capnp::SegmentArrayMessageReader reader;
  capnp::ReaderCapabilityTable caps;
};

// For messages that need no limits: a copy of a message that was already valid, whose own limits
// applied when it was read, or a message built in this process.
capnp::ReaderOptions unlimitedReaderOptions() {
  capnp::ReaderOptions options;
  options.traversalLimitInWords = kj::maxValue;
  options.nestingLimit = kj::maxValue;
  return options;
}

kj::ArrayPtr<const capnp::word> asWords(::rust::Slice<const uint8_t> bytes) {
  KJ_REQUIRE(bytes.size() % sizeof(capnp::word) == 0);
  KJ_REQUIRE(reinterpret_cast<uintptr_t>(bytes.data()) % alignof(capnp::word) == 0);
  return kj::arrayPtr(
      reinterpret_cast<const capnp::word*>(bytes.data()), bytes.size() / sizeof(capnp::word));
}

// Converts multi-segment slices from `RustSegments::all`, or returns null for single-segment.
kj::Array<kj::ArrayPtr<const capnp::word>> convertMultiSegments(
    const ::rust::Vec<RustSegment>& segments) {
  if (segments.empty()) {
    return nullptr;
  }
  auto result = kj::heapArray<kj::ArrayPtr<const capnp::word>>(segments.size());
  for (auto i: kj::zeroTo(segments.size())) {
    result[i] = asWords(segments[i].bytes);
  }
  return result;
}

// New references to the capabilities of `message`.
kj::Array<kj::Maybe<kj::Rc<capnp::ClientHook>>> rustCaps(const RustMessage& message) {
  auto count = message.cap_count();
  // Most messages have no capabilities; an empty table needs no allocation.
  if (count == 0) {
    return nullptr;
  }
  auto builder = kj::heapArrayBuilder<kj::Maybe<kj::Rc<capnp::ClientHook>>>(count);
  for (auto i: kj::zeroTo(count)) {
    builder.add(message.get_cap(i));
  }
  return builder.finish();
}

RustMessageReader::RustMessageReader(const RustMessage& message)
    : RustMessageReader(message, message.segments()) {}

RustMessageReader::RustMessageReader(const RustMessage& message, RustSegments segs)
    : firstSegment(segs.all.empty() ? asWords(segs.first) : kj::ArrayPtr<const capnp::word>()),
      allSegments(convertMultiSegments(segs.all)),
      reader(allSegments == nullptr ? kj::arrayPtr(firstSegment) : allSegments.asPtr(),
          unlimitedReaderOptions()),
      caps(rustCaps(message)) {}

uint64_t RustMessageReader::wordCount() const {
  if (allSegments == nullptr) {
    return firstSegment.size();
  }
  uint64_t count = 0;
  for (const auto& segment: allSegments) {
    count += segment.size();
  }
  return count;
}

capnp::AnyPointer::Reader RustMessageReader::getRoot() {
  return caps.imbue(reader.getRoot<capnp::AnyPointer>());
}

// Copies a message Rust built into the builder `getDest(size)` returns, with new references to its
// capabilities. `size` is the Rust message's total segment word count (an upper bound on the copy
// size, exact unless the Rust builder orphaned data), passed as a size hint so KJ doesn't allocate
// and zero a default 1024-word segment for a small message.
template <typename GetDest>
void copyFromRust(const RustMessage& message, GetDest&& getDest) {
  RustMessageReader reader(message);
  capnp::AnyPointer::Builder dest = getDest(capnp::MessageSize{
    .wordCount = reader.wordCount(), .capCount = static_cast<capnp::uint>(message.cap_count())});
  dest.set(reader.getRoot());
}

capnp::ClientHook& mut(const capnp::ClientHook& hook) {
  // capnp's hooks are reference counted and their methods are not const; Rust holds them as
  // shared references.
  return const_cast<capnp::ClientHook&>(hook);
}

// A capnp server whose calls a Rust server handles.
class RustServerAdapter final: public CapabilityServer {
 public:
  RustServerAdapter(::rust::Box<RustServer> server, uint64_t interfaceId)
      : CapabilityServer(interfaceId),
        server(kj::mv(server)) {}

  DispatchCallResult dispatchCall(uint64_t interfaceId,
      uint16_t methodId,
      capnp::CallContext<capnp::AnyPointer, capnp::AnyPointer> context) override {
    auto& hook = capnp::CallContextHook::from(context);
    bool allowCancellation = false;
    KJ_IF_SOME(exception, kj::runCatchingExceptions([&]() {
      // capnpc-rust does not see `$Cxx.allowCancellation`; the Rust server stated it instead.
      allowCancellation = server->allows_cancellation(interfaceId, methodId);
    })) {
      // Per `Cancellation::PerMethod`, a panic fails the call before the server sees it, so do
      // not probe `is_streaming_method()` (which invokes generated dispatch).
      return {kj::mv(exception), false, allowCancellation};
    }

    // The params stay with the call until it completes, as a C++ server's do unless it calls
    // releaseParams(). The Rust server drops its copy when its future completes, before the
    // result reaches the caller, so without them a capability in the params could be released
    // first: a caller that watches a capability it passed would see it go before the result.
    kj::Maybe<kj::Own<CxxMessage>> params;
    KJ_IF_SOME(exception,
        kj::runCatchingExceptions([&]() { params = CxxMessage::copy(hook.getParams()); })) {
      // Copying params failed (e.g. traversal limit or corrupt wire pointer). Ask the generated
      // dispatch whether this method is `-> stream` so a failed stream call still breaks the
      // capability instead of letting queued calls continue.
      bool isStreaming = server->is_streaming_method(interfaceId, methodId);
      return {kj::mv(exception), isStreaming, allowCancellation};
    }

    Dispatched dispatched{};
    KJ_IF_SOME(exception, kj::runCatchingExceptions([&]() {
      dispatched = dispatch_call(
          *server, interfaceId, methodId, kj::mv(KJ_ASSERT_NONNULL(params)), hook.addRef());
    })) {
      // dispatch_call() panicked outside the server's code: in a C++ shim that threw, or in its
      // check that no call was pending. What the server's code does, including panicking before
      // its method returns a future, arrives in take_pending_call()'s promise.
      return {kj::mv(exception), false, allowCancellation};
    }
    // Most Rust servers succeed when dispatched, and their calls need no promise of a Rust
    // future.
    kj::Promise<void> promise = dispatched.complete ? kj::READY_NOW : take_pending_call(*server);
    return {kj::mv(promise), dispatched.is_streaming, allowCancellation};
  }

 private:
  ::rust::Box<RustServer> server;
};

// Unlike AnyPointer::Reader::targetSize(), StructReader::totalSize() and ListReader::totalSize()
// refund their traversal against the message's ReadLimiter, so sizing before copying doesn't
// charge the traversal limit twice.
uint64_t targetWordCount(capnp::AnyPointer::Reader root) {
  switch (root.getPointerType()) {
    case capnp::PointerType::STRUCT:
      return root.getAs<capnp::AnyStruct>().totalSize().wordCount;
    case capnp::PointerType::LIST:
      return root.getAs<capnp::AnyList>().totalSize().wordCount;
    case capnp::PointerType::NULL_:
    case capnp::PointerType::CAPABILITY:
      return 0;
  }
  KJ_UNREACHABLE;
}

}  // namespace

CxxMessage::CxxMessage(capnp::AnyPointer::Reader root, kj::ArrayPtr<capnp::word> segment)
    : builder(segment) {
  caps.imbue(builder.getRoot<capnp::AnyPointer>()).set(root);
  auto segments = builder.getSegmentsForOutput();
  KJ_ASSERT(segments.size() == 1);
  this->segment = segments[0];
}

// Destroys a CxxMessage and frees the allocation that holds it and its first segment.
class CxxMessage::Disposer final: public kj::Disposer {
 public:
  void disposeImpl(void* pointer) const override {
    static_cast<CxxMessage*>(pointer)->~CxxMessage();
    ::operator delete(pointer);
  }
};

// The segment is sized to the copy. MallocMessageBuilder's default first segment is 1024 zeroed
// words, which costs as much as the copy itself for a small message.
kj::Own<CxxMessage> CxxMessage::copy(capnp::AnyPointer::Reader root) {
  static_assert(sizeof(CxxMessage) % sizeof(capnp::word) == 0);
  static_assert(alignof(CxxMessage) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__);
  static const Disposer disposer;
  constexpr uint64_t maxSegmentWords = capnp::unbound(capnp::MAX_SEGMENT_WORDS / capnp::WORDS);
  auto targetWords = targetWordCount(root);
  KJ_REQUIRE(targetWords < maxSegmentWords, "capnp-kj: message exceeds single-segment word limit",
      targetWords, maxSegmentWords);
  auto words = static_cast<size_t>(targetWords + 1);
  auto bytes = sizeof(CxxMessage) + words * sizeof(capnp::word);
  // operator new's alignment covers both the message and a word.
  auto* memory = static_cast<kj::byte*>(::operator new(bytes));
  auto* segment = reinterpret_cast<capnp::word*>(memory + sizeof(CxxMessage));
  auto segmentWords = kj::arrayPtr(segment, words);
  segmentWords.asBytes().fill(0);
  KJ_ON_SCOPE_FAILURE(::operator delete(memory));
  auto* message = new (memory) CxxMessage(root, segmentWords);
  return kj::Own<CxxMessage>(message, disposer);
}

kj::Maybe<kj::Rc<capnp::ClientHook>> CxxMessage::getCap(size_t index) {
  auto table = caps.getTable();
  // The Rust caller checks `index`, so a bad one is a bug in the bridge, which ArrayPtr's own
  // bounds check also catches in every build.
  KJ_DASSERT(index < table.size());
  return table[index].map([](kj::Rc<capnp::ClientHook>& cap) { return cap.addRef(); });
}

size_t client_ptr(const capnp::ClientHook& hook) {
  return reinterpret_cast<size_t>(&hook);
}

kj::Maybe<kj::Rc<capnp::ClientHook>> client_get_resolved(const capnp::ClientHook& hook) {
  return mut(hook).getResolved().map([](capnp::ClientHook& resolved) { return resolved.addRef(); });
}

kj::Maybe<kj::Own<CxxResolve>> client_when_more_resolved(const capnp::ClientHook& hook) {
  auto& mutableHook = mut(hook);
  return mutableHook.whenMoreResolved().map([&](kj::Promise<kj::Rc<capnp::ClientHook>> promise) {
    return kj::heap<CxxResolve>(CxxResolve{
      .resolved = promise.attach(mutableHook.addRef()),
    });
  });
}

kj::Promise<kj::Rc<capnp::ClientHook>> resolve_wait(kj::Own<CxxResolve> resolve) {
  return kj::mv(resolve->resolved);
}

kj::Promise<void> client_when_resolved(kj::Rc<capnp::ClientHook> hook) {
  // Rust's async declaration can't take a synchronous throw, which would panic, so evalNow() puts
  // one in the promise.
  return kj::evalNow([&]() {
    auto promise = hook->whenResolved();
    return promise.attach(kj::mv(hook));
  });
}

kj::Rc<capnp::ClientHook> new_broken_cap(kj::Exception exception) {
  return capnp::newBrokenCap(kj::mv(exception));
}

namespace {

capnp::Request<capnp::AnyPointer, capnp::AnyPointer> newRequest(
    capnp::ClientHook& hook, uint64_t interfaceId, uint16_t methodId, const RustMessage& params) {
  capnp::Capability::Client client(hook.addRef());
  kj::Maybe<capnp::Request<capnp::AnyPointer, capnp::AnyPointer>> request;
  copyFromRust(params, [&](capnp::MessageSize size) -> capnp::AnyPointer::Builder {
    return request.emplace(client.typelessRequest(interfaceId, methodId, size, {}));
  });
  return KJ_ASSERT_NONNULL(kj::mv(request));
}

}  // namespace

SentCall client_send(const capnp::ClientHook& hook,
    uint64_t interfaceId,
    uint16_t methodId,
    const RustMessage& params) {
  auto remote = newRequest(mut(hook), interfaceId, methodId, params).send();
  auto pipeline = kj::mv(static_cast<capnp::AnyPointer::Pipeline&>(remote));
  auto response = kj::mv(static_cast<kj::Promise<capnp::Response<capnp::AnyPointer>>&>(remote));
  return SentCall{
    // A continuation rather than a coroutine in call_response(): KJ can place it in the response
    // promise's arena, where a coroutine frame is an allocation of its own.
    .call = kj::heap<CxxCall>(CxxCall{
      .response = response.then(
          [](capnp::Response<capnp::AnyPointer>&& response) { return CxxMessage::copy(response); }),
    }),
    .pipeline = pipeline.releasePipelineHook(),
  };
}

kj::Promise<void> client_send_streaming(kj::Rc<capnp::ClientHook> hook,
    uint64_t interfaceId,
    uint16_t methodId,
    ::rust::Box<RustMessage> params) {
  // Not a coroutine, so that the params and the client are freed here rather than when the call
  // completes: the request is a copy, sent before this returns, and the promise holds what the
  // call needs, as capnp's StreamingRequest::send() assumes when it drops the request. Rust's
  // async declaration can't take a synchronous throw, which would panic, so evalNow() puts one,
  // such as a membrane refusing the call, in the promise.
  return kj::evalNow([&]() {
    return capnp::RequestHook::from(newRequest(*hook, interfaceId, methodId, *params))
        ->sendStreaming();
  });
}

kj::Promise<kj::Own<CxxMessage>> call_response(kj::Own<CxxCall> call) {
  return kj::mv(call->response);
}

kj::Rc<capnp::ClientHook> pipeline_get_cap(
    const capnp::PipelineHook& pipeline, ::rust::Slice<const uint16_t> pointerIndices) {
  auto ops = kj::heapArray<capnp::PipelineOp>(pointerIndices.size());
  for (auto i: kj::indices(ops)) {
    ops[i].type = capnp::PipelineOp::GET_POINTER_FIELD;
    ops[i].pointerIndex = pointerIndices[i];
  }
  return const_cast<capnp::PipelineHook&>(pipeline).getPipelinedCap(kj::mv(ops));
}

::rust::Slice<const uint8_t> message_segment(const CxxMessage& message) {
  auto segment = message.getSegment().asBytes();
  return ::rust::Slice<const uint8_t>(segment.begin(), segment.size());
}

size_t message_cap_count(const CxxMessage& message) {
  return message.getCapCount();
}

kj::Maybe<kj::Rc<capnp::ClientHook>> message_get_cap(CxxMessage& message, size_t index) {
  return message.getCap(index);
}

kj::Own<CapabilityServer> new_rust_server(::rust::Box<RustServer> server, uint64_t interfaceId) {
  return kj::heap<RustServerAdapter>(kj::mv(server), interfaceId);
}

kj::Rc<capnp::ClientHook> server_into_client(kj::Own<CapabilityServer> server) {
  return capnp::ClientHook::from(capnp::Capability::Client(kj::mv(server)));
}

void context_set_results(const capnp::CallContextHook& context, const RustMessage& results) {
  auto& mutableContext = const_cast<capnp::CallContextHook&>(context);
  copyFromRust(results, [&](capnp::MessageSize size) { return mutableContext.getResults(size); });
}

}  // namespace workerd::rust::capnp_kj
