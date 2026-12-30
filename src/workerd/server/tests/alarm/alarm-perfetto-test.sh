#!/usr/bin/env bash

set -euo pipefail

# $1 -> workerd binary path
# $2 -> config whose test runs an actor's alarm
WORKERD_BINARY=$1
CONFIG=$2

# Runs the config with and without the autogates, among them RUST_ENTRYPOINT_ALARM, and checks the
# Perfetto spans of each run: both have the spans of WorkerEntrypoint::runAlarm() and
# runAlarmImpl(), and only the run with the autogates has the span of the Rust path, which shows
# that the gate took effect. Perfetto interns names, so each appears in the file as plain bytes.
# Decoding the structure needs trace_processor, which isn't available here.

# Whether the trace $2 has a span named exactly $1.
has_span() {
  local pattern
  pattern=$(printf '%s' "$1" | sed 's/[][\.*^$()+?{}|]/\\&/g')
  LC_ALL=C grep -q -a -E "${pattern}([^ ]|\$)" "$2"
}

STATUS=0
for gates in off on; do
  trace="$TEST_TMPDIR/$gates.pftrace"
  # Each run has storage of its own, so that no alarm is left over from the other.
  storage="$TEST_TMPDIR/$gates-storage"
  mkdir -p "$storage"
  # Setting WORKERD_ALL_AUTOGATES to anything, even 0, enables them.
  if [[ "$gates" == on ]]; then
    export WORKERD_ALL_AUTOGATES=1
  else
    unset WORKERD_ALL_AUTOGATES
  fi
  "$WORKERD_BINARY" test "$CONFIG" --experimental "--perfetto-trace=$trace=workerd" \
    "-dTEST_TMPDIR=$storage"

  for name in "WorkerEntrypoint::runAlarm()" "WorkerEntrypoint::runAlarmImpl()"; do
    if ! has_span "$name" "$trace"; then
      echo "autogates $gates: missing span: $name" >&2
      STATUS=1
    fi
  done

  # Case-sensitive, so that "WorkerEntrypoint::runAlarm()" doesn't match.
  rust=0
  grep -q -a -F "entrypoint::runAlarm()" "$trace" && rust=1
  if [[ "$gates" == on && "$rust" == 0 ]]; then
    echo "autogates on: the event was not delivered from Rust" >&2
    STATUS=1
  elif [[ "$gates" == off && "$rust" == 1 ]]; then
    echo "autogates off: the event was delivered from Rust" >&2
    STATUS=1
  fi
done
exit $STATUS
