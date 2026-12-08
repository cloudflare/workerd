// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "repl.h"

#include "repl-environment.h"

#include <workerd/jsg/exception.h>
#include <workerd/server/cli/repl/bridge.rs.h>
#include <workerd/server/factory/loop-io.h>
#include <workerd/server/factory/per-process.h>

#include <kj-rs-tokio/tokio-event-port.h>
#include <kj-rs/kj-rs.h>

using namespace kj_rs;

namespace workerd::server::repl {

namespace {

ReplEnvironmentOptions toEnvironmentOptions(const ReplOptions& options) {
  return {
    .compatibilityDate = options.compat_date.empty() ? kj::Maybe<kj::String>(kj::none)
                                                     : options.compat_date.as<KjCopy>(),
    .compatibilityFlags = options.compat_flags.as<KjCopy>(),
    .experimental = options.experimental,
    .colors = options.colors,
  };
}

kj::Array<ReplEnvironment::Candidate> toCandidates(::rust::Vec<ReplCandidate> candidates) {
  return KJ_MAP(candidate, candidates) {
    return ReplEnvironment::Candidate{
      .source = candidate.source.as<KjCopy>(),
      .awaited = candidate.awaited,
      .parenthesized = candidate.parenthesized,
    };
  };
}

// Compiles input as the console does (cli/repl/input.rs).
class CandidateSource final: public ReplEnvironment::CandidateSource {
 public:
  kj::Array<ReplEnvironment::Candidate> candidates(kj::StringPtr input) override {
    return toCandidates(repl_candidates(input.as<RustUncheckedUtf8>()));
  }
};

}  // namespace

// What a session sets up, in construction order.
class ReplSession::Impl {
 public:
  Impl(kj_rs_tokio::TokioAsyncIoContext& loop,
      kj::Arc<ProcessState> processParam,
      const ReplOptions& options,
      ::rust::Box<ServerRegistry> registryParam)
      : process(kj::mv(processParam)),
        loopIo(LoopIo::start(loop)),
        registry(kj::mv(registryParam)),
        environment(
            ReplServerResources{
              .process = *process,
              .loopIo = loopIo,
            },
            *registry,
            candidateSource,
            toEnvironmentOptions(options)) {}

  ReplEnvironment& getEnvironment() {
    return environment;
  }

 private:
  // The process's state, which the worker and the factories of the configs refer to.
  kj::Arc<ProcessState> process;
  // The I/O of the session's event loop, which its worker and the factories of the configs it
  // loads run on. Outlives the environment.
  kj::Rc<LoopIo> loopIo;
  ::rust::Box<ServerRegistry> registry;
  CandidateSource candidateSource;
  ReplEnvironment environment;
};

ReplSession::ReplSession(kj::Own<Impl> impl): impl(kj::mv(impl)) {}
ReplSession::~ReplSession() noexcept(false) {}

kj::Own<ReplSession> repl_session_new(kj_rs_tokio::TokioAsyncIoContext& loop,
    kj::Arc<ProcessState> process,
    const ReplOptions& options,
    ::rust::Box<ServerRegistry> registry) {
  return kj::heap<ReplSession>(
      kj::heap<ReplSession::Impl>(loop, kj::mv(process), options, kj::mv(registry)));
}

kj::Promise<ReplEvaluation> repl_evaluate(
    ReplSession& session, ::rust::Vec<ReplCandidate> candidates) {
  auto evaluation =
      co_await session.getImpl().getEnvironment().evaluate(toCandidates(kj::mv(candidates)));
  co_return ReplEvaluation{
    // Rendered from JavaScript strings, which convert to valid UTF-8.
    .text = evaluation.text.as<RustUncheckedUtf8>(),
    .threw = evaluation.threw,
  };
}

kj::Promise<::rust::Vec<::rust::String>> repl_property_names(
    ReplSession& session, ::rust::String base) {
  auto names = co_await session.getImpl().getEnvironment().propertyNames(base.as<KjCopy>());
  ::rust::Vec<::rust::String> result;
  result.reserve(names.size());
  for (auto& name: names) {
    result.push_back(name.as<RustUncheckedUtf8>());
  }
  co_return result;
}

kj::Promise<bool> repl_drain(ReplSession& session) {
  return session.getImpl().getEnvironment().drain();
}

}  // namespace workerd::server::repl
