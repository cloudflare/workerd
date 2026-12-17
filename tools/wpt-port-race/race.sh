#!/bin/bash
# Runs N wptserve-backed "tests" through the sidecar supervisor, P at a time, each holding
# its sidecar for HOLD seconds, and counts the ones whose wptserve failed to bind a port.
# Usage: race.sh P N HOLD [label]. Env: SUPERVISOR, RANDOMIZE_IP (default false, as in the
# macOS release build where CI is unset).
set -u
P=$1 N=$2 HOLD=$3 LABEL=${4:-run}
here=$(cd "$(dirname "$0")" && pwd)
root=$(git -C "$here" rev-parse --show-toplevel)
export SUPERVISOR=${SUPERVISOR:-$root/src/workerd/api/node/tests/sidecar-supervisor.mjs}
export RANDOMIZE_IP=${RANDOMIZE_IP:-false} HOLD here
export PORTS_TO_ASSIGN=HTTP_PORT,HTTPS_PORT,HTTP_PORT_2,HTTPS_PORT_2,HTTP_PUBLIC_PORT,HTTPS_PUBLIC_PORT,HTTP_LOCAL_PORT,HTTPS_LOCAL_PORT,WSS_PORT,WS_PORT
export SIDECAR_PORT_MODE=preallocate SIDECAR_COMMAND="bash $here/start.sh"
export CI=${RACE_CI:-false}
logs=$here/logs/$LABEL; rm -rf "$logs"; mkdir -p "$logs"; export logs
one() {
  # Own process group, killed afterwards, as Bazel's process-wrapper does at test end.
  perl -e 'setpgrp(0,0); exec @ARGV' node "$SUPERVISOR" sleep "$HOLD" >> "$logs/$1.log" 2>&1 &
  local pid=$!; wait $pid; echo "exit=$?" >> "$logs/$1.log"; kill -TERM -- -$pid 2>/dev/null
}
export -f one
start=$(date +%s)
seq 1 "$N" | xargs -P "$P" -I{} bash -c 'one {}'
bad=$(rg -l "Address already in use|Failed to start" "$logs" | wc -l | tr -d ' ')
echo "$LABEL: P=$P N=$N HOLD=${HOLD}s RANDOMIZE_IP=$RANDOMIZE_IP CI=$CI: $bad/$N bind failures, $(( $(date +%s) - start ))s"
