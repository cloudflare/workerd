// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "repl.h"

#include "repl-environment.h"

#include <workerd/jsg/exception.h>
#include <workerd/server/cli/repl/bridge.rs.h>
#include <workerd/server/factory/loop-io.h>
#include <workerd/server/factory/per-process.h>
#include <workerd/util/autogate.h>

#include <kj-rs-tokio/tokio-event-port.h>
#include <kj-rs/kj-rs.h>

#include <cstring>

namespace workerd::server::repl {

namespace {

ReplEnvironmentOptions toEnvironmentOptions(const ReplOptions& options) {
  return {
    .compatibilityDate = options.compat_date.empty()
        ? kj::Maybe<kj::String>(kj::none)
        : kj::str(kj::from<kj_rs::Rust>(options.compat_date)),
    .compatibilityFlags =
        KJ_MAP(flag, options.compat_flags) { return kj::str(kj::from<kj_rs::Rust>(flag)); },
    .experimental = options.experimental,
    .colors = options.colors,
  };
}

kj::Array<kj::String> toStrings(const ::rust::Vec<::rust::String>& strings) {
  return KJ_MAP(string, strings) { return kj::str(kj::from<kj_rs::Rust>(string)); };
}

bool isAutogate(kj::StringPtr name) {
  for (auto key: util::getAutogateKeys()) {
    if (kj::str(key) == name) return true;
  }
  return false;
}

// The process's autogates, as `ProcessState::Options` takes them, for `names`, each a gate's
// kebab-case name. Throws if one names no gate, which the process would ignore.
kj::Array<kj::String> autogateNames(kj::ArrayPtr<const kj::String> names) {
  return KJ_MAP(name, names) {
    if (!isAutogate(name)) {
      auto known = KJ_MAP(key, util::getAutogateKeys()) { return kj::str(key); };
      kj::throwFatalException(KJ_EXCEPTION(FAILED,
          kj::str("No such autogate: ", name, ". The autogates are: ", kj::strArray(known, ", "))));
    }
    return kj::str("workerd-autogate-", name);
  };
}

bool sameStrings(kj::ArrayPtr<const kj::String> strings, const ::rust::Vec<::rust::String>& rust) {
  if (strings.size() != rust.size()) return false;
  for (auto i: kj::indices(strings)) {
    if (strings[i].asArray() != kj::from<kj_rs::Rust>(rust[i])) return false;
  }
  return true;
}

// Throws unless a session asks for the `what` the first session started the process with.
void requireSame(kj::StringPtr what,
    kj::ArrayPtr<const kj::String> first,
    const ::rust::Vec<::rust::String>& asked) {
  if (!sameStrings(first, asked)) {
    kj::throwFatalException(KJ_EXCEPTION(FAILED,
        kj::str("This REPL session asks for the ", what, " [",
            kj::strArray(toStrings(asked), ", "), "], but the process has the ", what,
            " its first session started it with, [", kj::strArray(first, ", "),
            "], and can't change them.")));
  }
}

// The process's state: its autogates and V8 (factory/per-process.h). V8 cannot start again once
// torn down, so the first session starts the process for the rest of it, and a later one, as in a
// test that opens many, must ask for the same autogates and V8 flags. The process exits with it.
class ReplProcess {
 public:
  ReplProcess(kj::Array<kj::String> autogatesParam, kj::Array<kj::String> v8FlagsParam)
      : autogates(kj::mv(autogatesParam)),
        v8Flags(kj::mv(v8FlagsParam)),
        state(ProcessState::start(ProcessState::Options{
          .perfettoTracePath = kj::none,
          .perfettoTraceCategories = kj::String(),
          .asyncTracePath = kj::none,
          .autogates = autogateNames(autogates),
          .v8Flags = KJ_MAP(flag, v8Flags) { return kj::str(flag); },
        })) {}

  const ProcessState& get(const ReplOptions& options) {
    requireSame("autogates", autogates, options.autogates);
    requireSame("V8 flags", v8Flags, options.v8_flags);
    return *state;
  }

 private:
  kj::Array<kj::String> autogates;
  kj::Array<kj::String> v8Flags;
  kj::Arc<ProcessState> state;
};

const ProcessState& replProcess(const ReplOptions& options) {
  // Never destroyed. A failure to start, such as an unknown autogate, leaves it to the next
  // session to try again.
  static ReplProcess* process =
      new ReplProcess(toStrings(options.autogates), toStrings(options.v8_flags));
  return process->get(options);
}

// The files a config was loaded from, watched by the CLI's watcher (cli/watch.rs).
class ConfigWatch final: public ReplConfigWatch {
 public:
  explicit ConfigWatch(::rust::Box<ReplWatch> watch): watch(kj::mv(watch)) {}

  kj::Promise<void> whenChanged() override {
    return watch->changed();
  }

  ReplWatch& getRust() {
    return *watch;
  }

 private:
  ::rust::Box<ReplWatch> watch;
};

kj::Array<ReplEnvironment::Candidate> toCandidates(::rust::Vec<ReplCandidate> candidates) {
  return KJ_MAP(candidate, candidates) {
    return ReplEnvironment::Candidate{
      .source = kj::str(kj::from<kj_rs::Rust>(candidate.source)),
      .awaited = candidate.awaited,
      .parenthesized = candidate.parenthesized,
    };
  };
}

// Compiles input as the console does (cli/repl/input.rs).
class CandidateSource final: public ReplEnvironment::CandidateSource {
 public:
  kj::Array<ReplEnvironment::Candidate> candidates(kj::StringPtr input) override {
    return toCandidates(repl_candidates(input.as<kj_rs::RustUncheckedUtf8>()));
  }
};

// Loads configs as `workerd serve` does (cli/repl/session.rs), with the session's `features`.
class ConfigLoader final: public ReplConfigLoader {
 public:
  explicit ConfigLoader(Features features): features(features) {}

  kj::Array<capnp::word> load(kj::StringPtr path,
      kj::Maybe<kj::StringPtr> constName,
      kj::Maybe<ReplConfigWatch&> watch) override {
    auto rustPath = path.as<kj_rs::RustUncheckedUtf8>();
    auto rustConstName = constName.orDefault(""_kj).as<kj_rs::RustUncheckedUtf8>();
    ::rust::Vec<uint64_t> words;
    KJ_IF_SOME(e, kj::runCatchingExceptions([&]() {
      KJ_IF_SOME(w, watch) {
        // Every watch this loader is given came from its newWatch().
        words =
            kj::downcast<ConfigWatch>(w).getRust().load_config(rustPath, rustConstName, features);
      } else {
        words = repl_load_config(rustPath, rustConstName, features);
      }
    })) {
      JSG_FAIL_REQUIRE(Error, e.getDescription());
    }
    auto config = kj::heapArray<capnp::word>(words.size());
    memcpy(config.begin(), words.data(), words.size() * sizeof(uint64_t));
    return config;
  }

  kj::Own<ReplConfigWatch> newWatch() override {
    return kj::heap<ConfigWatch>(repl_watch_new());
  }

 private:
  Features features;
};

}  // namespace

// What a session sets up, in construction order.
class ReplSession::Impl {
 public:
  Impl(kj_rs_tokio::TokioAsyncIoContext& loop, const ReplOptions& options)
      : loopIo(LoopIo::start(loop)),
        configLoader(options.experimental ? Features::Experimental : Features::Stable),
        environment(
            ReplServerResources{
              .process = replProcess(options),
              .loopIo = loopIo,
              .claims = serverClaims,
            },
            configLoader,
            candidateSource,
            toEnvironmentOptions(options)) {}

  ReplEnvironment& getEnvironment() {
    return environment;
  }

 private:
  // The I/O of the session's event loop, which its worker and the factories of the configs it
  // loads run on. Outlives the environment.
  kj::Rc<LoopIo> loopIo;
  ConfigLoader configLoader;
  CandidateSource candidateSource;
  ReplServerClaims serverClaims;
  ReplEnvironment environment;
};

ReplSession::ReplSession(kj::Own<Impl> impl): impl(kj::mv(impl)) {}
ReplSession::~ReplSession() noexcept(false) {}

kj::Own<ReplSession> repl_session_new(
    kj_rs_tokio::TokioAsyncIoContext& loop, const ReplOptions& options) {
  return kj::heap<ReplSession>(kj::heap<ReplSession::Impl>(loop, options));
}

kj::Promise<ReplEvaluation> repl_evaluate(
    ReplSession& session, ::rust::Vec<ReplCandidate> candidates) {
  auto evaluation =
      co_await session.getImpl().getEnvironment().evaluate(toCandidates(kj::mv(candidates)));
  co_return ReplEvaluation{
    // Rendered from JavaScript strings, which convert to valid UTF-8.
    .text = evaluation.text.as<kj_rs::RustUncheckedUtf8>(),
    .threw = evaluation.threw,
  };
}

kj::Promise<::rust::Vec<::rust::String>> repl_property_names(
    ReplSession& session, ::rust::String base) {
  auto names = co_await session.getImpl().getEnvironment().propertyNames(
      kj::str(kj::from<kj_rs::Rust>(base)));
  ::rust::Vec<::rust::String> result;
  result.reserve(names.size());
  for (auto& name: names) {
    result.push_back(name.as<kj_rs::RustUncheckedUtf8>());
  }
  co_return result;
}

kj::Promise<bool> repl_drain(ReplSession& session) {
  return session.getImpl().getEnvironment().drain();
}

}  // namespace workerd::server::repl
