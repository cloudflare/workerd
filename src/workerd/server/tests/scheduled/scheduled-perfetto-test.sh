#!/usr/bin/env bash

set -euo pipefail

# $1 -> workerd binary path
# $2 -> config that sends the scheduled events
WORKERD_BINARY=$1
CONFIG=$2

# Checks the Perfetto spans of WorkerEntrypoint::runScheduled(), among them the span of its Rust
# half. Perfetto interns names, so each appears in the file as plain bytes. Decoding the structure
# needs trace_processor, which isn't available here.

# Whether the trace $2 has a span named exactly $1.
has_span() {
  local pattern
  pattern=$(printf '%s' "$1" | sed 's/[][\.*^$()+?{}|]/\\&/g')
  LC_ALL=C grep -q -a -E "${pattern}([^ ]|\$)" "$2"
}

trace="$TEST_TMPDIR/trace.pftrace"
"$WORKERD_BINARY" test "$CONFIG" --experimental "--perfetto-trace=$trace=workerd"

STATUS=0
# A span's name must not be followed by a space, or "WorkerEntrypoint::runScheduled()" would also
# match the longer names that start with it.
for name in "WorkerEntrypoint::runScheduled()" "WorkerEntrypoint::runScheduled() run" \
  "WorkerEntrypoint::runScheduled() waitForFinished()" "entrypoint::runScheduled()"; do
  if ! has_span "$name" "$trace"; then
    echo "missing span: $name" >&2
    STATUS=1
  fi
done
exit $STATUS
