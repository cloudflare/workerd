// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "json-logger.h"

#include <workerd/server/log-schema.capnp.h>

#include <capnp/compat/json.h>
#include <capnp/message.h>
#include <kj/debug.h>
#include <kj/io.h>
#include <kj/miniposix.h>
#include <kj/string.h>

#if !_WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace workerd::server {

log_schema::LogEntry::LogLevel severityToLogLevel(kj::LogSeverity severity) {
  switch (severity) {
    case kj::LogSeverity::INFO:
      return log_schema::LogEntry::LogLevel::INFO;
    case kj::LogSeverity::WARNING:
      return log_schema::LogEntry::LogLevel::WARNING;
    case kj::LogSeverity::ERROR:
      return log_schema::LogEntry::LogLevel::ERROR;
    case kj::LogSeverity::FATAL:
      return log_schema::LogEntry::LogLevel::FATAL;
    case kj::LogSeverity::DBG:
      return log_schema::LogEntry::LogLevel::DEBUG_;
  }
}

kj::String buildJsonLogMessage(
    kj::LogSeverity severity, const char* file, int line, int contextDepth, kj::StringPtr text) {
  capnp::MallocMessageBuilder message;
  auto logEntry = message.initRoot<log_schema::LogEntry>();

  logEntry.setTimestamp(
      (kj::systemPreciseCalendarClock().now() - kj::UNIX_EPOCH) / kj::MILLISECONDS);

  logEntry.setLevel(severityToLogLevel(severity));

  auto location = kj::str(file, ":", line);
  logEntry.setSource(location);

  logEntry.setMessage(text);

  if (contextDepth > 0) {
    logEntry.setContextDepth(static_cast<uint32_t>(contextDepth));
  }

  capnp::JsonCodec codec;
  codec.handleByAnnotation<log_schema::LogEntry>();
  codec.setPrettyPrint(false);  // Compact JSON for logs
  return codec.encode(logEntry);
}

namespace {

#if !_WIN32
// Whether stdout and stderr are one file, as with `2>&1`. Asked on every write, since descriptors
// can be redirected at any time.
bool stdoutIsStderr() {
  struct stat out, err;
  return fstat(STDOUT_FILENO, &out) == 0 && fstat(STDERR_FILENO, &err) == 0 &&
      out.st_dev == err.st_dev && out.st_ino == err.st_ino;
}
#endif

}  // namespace

void writeJsonLogLine(FILE* stream, kj::StringPtr json) {
  // A record larger than PIPE_BUF can reach a pipe in several write() calls; the stream's lock
  // keeps every other writer that goes through stdio out between them.
#if _WIN32
  _lock_file(stream);
  KJ_DEFER(_unlock_file(stream));
  // A line written through the stream may be partly in its buffer and partly on the descriptor.
  fflush(stream);
  kj::FdOutputStream(_fileno(stream)).write({json.asBytes(), "\n"_kj.asBytes()});
#else
  // When stdout and stderr are one file, a line written through the other stream must stay out
  // too, so this takes both locks, always stdout's first. Otherwise it takes only the stream's own,
  // so that a stdout that a slow reader has stalled does not hold up stderr.
  bool shared = stdoutIsStderr();
  FILE* first = shared ? stdout : stream;
  flockfile(first);
  KJ_DEFER(funlockfile(first));
  if (shared) flockfile(stderr);
  KJ_DEFER(if (shared) funlockfile(stderr));
  // A line written through a stream may be partly in its buffer and partly on the descriptor.
  if (shared) {
    fflush(stdout);
    fflush(stderr);
  } else {
    fflush(stream);
  }
  kj::FdOutputStream(fileno(stream)).write({json.asBytes(), "\n"_kj.asBytes()});
#endif
}

void JsonLogger::logMessage(
    kj::LogSeverity severity, const char* file, int line, int contextDepth, kj::String&& text) {
  // Prevent infinite recursion if logging code itself logs
  if (loggingInProgress) {
    return;
  }
  loggingInProgress = true;
  KJ_DEFER(loggingInProgress = false);

  auto json = buildJsonLogMessage(severity, file, line, contextDepth, text);
  writeJsonLogLine(stdout, json);
}

kj::Function<void(kj::Function<void()>)> JsonLogger::getThreadInitializer() {
  auto nextInit = next.getThreadInitializer();

  return [nextInit = kj::mv(nextInit)](kj::Function<void()> func) mutable {
    nextInit([&]() {
      JsonLogger logger;

      // Make sure func is destroyed before the context is destroyed.
      auto ownFunc = kj::mv(func);
      ownFunc();
    });
  };
}

}  // namespace workerd::server
