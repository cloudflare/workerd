// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "bootstrap.h"

#include "loop-io.h"
#include "per-process.h"
#include "worker-factory.h"

#include <workerd/io/compatibility-date.capnp.h>
#include <workerd/io/compatibility-date.h>
#include <workerd/io/release-version.embed.h>
#include <workerd/server/json-logger.h>
#include <workerd/server/server/bridge.rs.h>
#include <workerd/util/autogate.h>

#include <kj-rs/kj-rs.h>
#include <v8-initialization.h>

#include <kj/encoding.h>
#include <kj/filesystem.h>
#include <kj/io.h>
#include <kj/miniposix.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>

#if !_WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

#if _WIN32
#include <windows.h>

#include <kj/win32-api-version.h>
#include <kj/windows-sanity.h>
#endif

// since kj installs their global signal handlers
// and exits with 1 Fuzzilli doesn't realize that an application crashed due to the signo.
// Therefore, we install a handler before and just raise the signo
#ifdef WORKERD_FUZZILLI

void signalHandler(int signo, siginfo_t* info, void* context) noexcept {
  // inform reprl - remove debug output for clean testing
  struct sigaction sa = {};
  sa.sa_handler = SIG_DFL;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  sigaction(signo, &sa, nullptr);
  raise(signo);
}

void initSignalHandlers() {
  struct sigaction action {};
  action.sa_flags = SA_SIGINFO;
  action.sa_sigaction = &signalHandler;

  for (auto signo: {SIGBUS, SIGFPE, SIGABRT, SIGILL, SIGTRAP, SIGSEGV}) {
    KJ_SYSCALL(sigaction(signo, &action, nullptr));
  }
}
#endif

using namespace kj_rs;

namespace workerd::server::cli {
namespace {

// =======================================================================================

// For ASan's leak sanitizer, suppress warnings about leaks with stacks that include "unknown
// modules". This suppression is adopted from the GN build and applies to addresses that LSan can't
// symbolize or even map to a binary – perhaps JIT or snapshot-generated code in V8's case?
// TODO(someday): Suppression is needed to get several python tests to pass under LSan. Investigate
// if this is an actual leak (perhaps a bug in V8 itself since it is suppressed there?) at a later
// time.
//
// glibc's resolver keeps per-thread state, including a 28-byte `sockaddr_in6` per name server
// that `__res_context_send` allocates, and frees it as the thread exits, after the thread's
// pthread key destructors. DNS lookups run on the blocking pool of a loop thread's tokio runtime,
// which kj-rs-tokio shuts down without joining (see `EnteredRuntime`). So the process can exit
// while a pool thread is exiting: ASan's key destructor has already removed it from the threads
// LSan scans, but glibc has not yet freed its resolver state, and LSan reports that as a leak.
#if __has_feature(address_sanitizer)
extern "C" __attribute__((no_sanitize("address"))) __attribute__((visibility("default")))
__attribute__((used)) const char*
__lsan_default_suppressions() {
  return "leak:<unknown module>\n"
         "leak:__res_context_send\n";
}
#endif

// =======================================================================================

// How the binary was built, for `workerd bench`'s report: a sanitizer's instrumentation and a
// debug build's checks make code slower than in a release build.
kj::StringPtr buildMode() {
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) ||                         \
    __has_feature(memory_sanitizer) || __has_feature(undefined_behavior_sanitizer)
  return "sanitizer"_kj;
#elifdef NDEBUG
  return "release"_kj;
#else
  return "debug"_kj;
#endif
}

kj::Maybe<kj::String> toKj(const kj::Maybe<::rust::String>& string) {
  return string.map([](const ::rust::String& string) { return kj::str(string); });
}

// The command line's factory options, applied to the factory's `options`. Paths resolve against
// `fs`'s working directory.
void applyFactoryOptions(
    WorkerFactory::Options& options, const FactoryOptions& from, kj::Filesystem& fs) {
  KJ_IF_SOME(frames, from.async_trace_stacks) {
    options.asyncTraceStackDepth = frames;
  }
  options.loggingOptions.consoleMode = from.console_mode == ConsoleMode::STDOUT
      ? Worker::ConsoleMode::STDOUT
      : Worker::ConsoleMode::INSPECTOR_ONLY;
  options.asyncTracePromises = from.async_trace_promises;
  options.experimental = from.experimental;
  auto& python = options.pythonConfig;
  KJ_IF_SOME(path, from.pyodide_bundle_disk_cache_dir) {
    // Resolved as kj resolves paths, so `..` is taken lexically (`file/..` names the file's
    // directory).
    auto dir = fs.getCurrentPath().eval(kj::str(path)).toNativeString(true);
    // The server takes the directory as UTF-8, which the working directory need not be.
    KJ_REQUIRE(!kj::encodeUtf16(dir).hadErrors,
        "--pyodide-bundle-disk-cache-dir does not resolve to a UTF-8 path", dir);
    options.pyodideBundleDiskCacheDir = kj::mv(dir);
  }
  python.createSnapshot = from.python_save_snapshot;
  python.createBaselineSnapshot = from.python_save_baseline_snapshot;
  python.loadSnapshotFromDisk = toKj(from.python_load_snapshot);
  KJ_IF_SOME(path, from.python_snapshot_dir) {
    python.snapshotDirectory =
        fs.getRoot().tryOpenSubdir(fs.getCurrentPath().eval(kj::str(path)), kj::WriteMode::MODIFY);
  }
  options.testCompatibilityDateOverride = toKj(from.compat_date_override);
  options.defaultCompatibilityDate = toKj(from.default_compat_date);
  options.syncStorage = from.sync_storage;
  options.tailWorkers = from.tail_workers;
  options.forceNewModuleRegistry = from.force_new_module_registry;
  options.startupSnapshots = from.startup_snapshots;
  options.pythonPreload = from.python_preload;
  options.multithreaded = from.multithreaded;
}

}  // namespace

::rust::Slice<const uint8_t> release_version() {
  return RELEASE_VERSION.asBytes().as<Rust>();
}

bool perfetto_supported() {
#ifdef WORKERD_USE_PERFETTO
  return true;
#else
  return false;
#endif
}

bool thread_sanitizer_build() {
#ifdef __SANITIZE_THREAD__
  return true;
#elifdef __has_feature
#if __has_feature(thread_sanitizer)
  return true;
#else
  return false;
#endif
#else
  return false;
#endif
}

bool fuzzilli_supported() {
#if defined(WORKERD_FUZZILLI) && defined(__linux__)
  return true;
#else
  return false;
#endif
}

int32_t with_process_context(const ProcessLogging& logging, ::rust::Box<PendingCommand> command) {
  kj::printStackTraceOnCrash();
#if defined(WORKERD_FUZZILLI) && defined(__linux__)
  initSignalHandlers();
#endif
  if (logging.verbose) {
    kj::_::Debug::setLogLevel(kj::LogSeverity::INFO);
  }
  kj::Maybe<JsonLogger> jsonLogger;
  if (logging.structured) {
    jsonLogger.emplace();
  }
  return run_pending_command(kj::mv(command));
}

::rust::Vec<::rust::String> autogate_keys() {
  ::rust::Vec<::rust::String> result;
  for (auto key: util::getAutogateKeys()) {
    auto name = kj::str(key);
    result.push_back(name.asPtr().as<RustCopyUncheckedUtf8>());
  }
  return result;
}

kj::Arc<ProcessState> process_start(const ProcessOptions& options) {
  auto strings = [](const ::rust::Vec<ConfigText>& texts) {
    return KJ_MAP(text, texts) {
      return kj::str(kj::arrayPtr(text.bytes.data(), text.bytes.size()).asChars());
    };
  };
  return ProcessState::start(ProcessState::Options{
    .perfettoTracePath = toKj(options.perfetto_trace_path),
    .perfettoTraceCategories = toKj(options.perfetto_trace_categories).orDefault(kj::String()),
    .asyncTracePath = toKj(options.async_trace_path),
    .autogates = strings(options.autogates),
    .v8Flags = strings(options.v8_flags),
    .allAutogates = options.all_autogates,
    .infoLogging = options.info_logging,
    .predictable = options.predictable,
    .gcStress = options.gc_stress,
    .benchMode = options.bench_mode,
    .v8BackgroundThreads = options.v8_background_threads,
  });
}

kj::Rc<LoopIo> loop_io_new(kj_rs_tokio::TokioAsyncIoContext& loop) {
  return LoopIo::start(loop);
}

::rust::Vec<MultithreadObstacle> config_refusals_for_multithreaded(
    ::rust::Slice<const uint64_t> config, bool experimental) {
  return configRefusalsForMultithreaded(asWords(config.as<Kj>()), AllowExperimental(experimental));
}

kj::Own<WorkerFactory> factory_new(const ProcessState& process,
    kj::Rc<LoopIo> io,
    kj::Arc<EncodedConfig> config,
    const FactoryOptions& factoryOptions) {
  auto options = kj::heap<WorkerFactory::Options>();
  applyFactoryOptions(*options, factoryOptions, io->get().fs);
  if (factoryOptions.share_process_state) {
    options->channelTokenKey = process.getChannelTokenKey();
    options->memoryCacheProvider = process.getMemoryCacheProvider();
    options->bundledProcessState = process.getBundledProcessState();
    options->pythonConfig.sharedPyodideBundleManager = process.getPyodideBundleManager();
  }
  return newWorkerFactory(process, kj::mv(io), kj::mv(options), kj::mv(config));
}

kj::Own<WorkerFactory> factory_new_hosted(const ProcessState& process,
    kj::Rc<LoopIo> io,
    kj::Arc<EncodedConfig> config,
    const FactoryOptions& factoryOptions,
    ::rust::Box<HostFactory> host) {
  auto options = kj::heap<WorkerFactory::Options>();
  applyFactoryOptions(*options, factoryOptions, io->get().fs);
  options->hostHeaderTable = host_factory_header_table(*host);
  // The factory refers to the host's header table, so the host is destroyed after it.
  return newWorkerFactory(process, kj::mv(io), kj::mv(options), kj::mv(config))
      .attach(kj::mv(host));
}

BuildInfo build_info() {
  return BuildInfo{
    .workerd_version = RELEASE_VERSION.as<RustCopyUncheckedUtf8>(),
    .build_mode = buildMode().as<RustCopyUncheckedUtf8>(),
    .v8_version = kj::StringPtr(v8::V8::GetVersion()).as<RustCopyUncheckedUtf8>(),
  };
}

::rust::String newest_compat_date() {
  return newestCompatDateStr().as<RustCopyUncheckedUtf8>();
}

void cli_exit(int32_t code) {
  _exit(code);
}

void kj_log(uint8_t severity, ::rust::Str file, uint32_t line, ::rust::Str message) {
  auto kjSeverity = static_cast<kj::LogSeverity>(severity);
  if (!kj::_::Debug::shouldLog(kjSeverity)) return;
  // The file name is kept alive for the call only; KJ formats the line synchronously.
  auto fileStr = kj::str(file);
  kj::_::Debug::log(fileStr.cStr(), static_cast<int>(line), kjSeverity, "", kj::str(message));
}

kj::Own<ThreadLogger> thread_logger() {
  return kj::heap<ThreadLogger>(kj::getExceptionCallback().getThreadInitializer());
}

void run_with_logger(kj::Own<ThreadLogger> logger, ::rust::Box<ThreadBody> body) {
  logger->initializer([&body]() { thread_body_run(kj::mv(body)); });
}

void json_log_to_stderr(uint8_t severity, ::rust::Str file, uint32_t line, ::rust::Str message) {
  auto json = buildJsonLogMessage(static_cast<kj::LogSeverity>(severity), kj::str(file).cStr(),
      static_cast<int>(line), 0, kj::str(message));
  writeJsonLogLine(stderr, json);
}

void write_stderr_nonblocking(::rust::Str text) {
#if !_WIN32
  int flags = fcntl(STDERR_FILENO, F_GETFL);
  if (flags < 0 || fcntl(STDERR_FILENO, F_SETFL, flags | O_NONBLOCK) < 0) return;
  [[maybe_unused]] auto written = write(STDERR_FILENO, text.data(), text.size());
  // The open file description may be shared with other processes, such as the supervisor's
  // terminal or pipe, which expect it to block.
  fcntl(STDERR_FILENO, F_SETFL, flags);
#endif
}

}  // namespace workerd::server::cli
