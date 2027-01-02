#!/usr/bin/env python3
"""
Runs a command, and kills it if it prints nothing for too long.

    stop_when_silent.py SECONDS COMMAND [ARG...]

With --config=ci, Bazel prints its progress every few seconds while it builds, so a build that has
gone quiet is stuck. A limit on the time a job takes can't tell the two apart quickly: a build with
a cold cache takes several times as long as a warm one. Bazel can also be quiet at the end of a
build, while it waits for uploads to the remote cache; a wait longer than the limit is cut short too.

Exits with the command's exit code, or with 1 if it was killed. Before killing it, prints the state
of the machine's network buffers and TCP connections: running out of buffers is what has hung
Bazel on macOS runners (see --remote_max_connections in ../workflows/_bazel.yml).
"""

import os
import queue
import signal
import subprocess
import sys
import threading

DIAGNOSTICS = [
    ["netstat", "-m"],
    ["netstat", "-s", "-p", "tcp"],
    ["netstat", "-an", "-p", "tcp"],
]


def diagnose():
    for command in DIAGNOSTICS:
        print(f"$ {' '.join(command)}", flush=True)
        try:
            result = subprocess.run(
                command,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                timeout=20,
            )
            print(result.stdout.decode(errors="replace"), flush=True)
        except (OSError, subprocess.TimeoutExpired) as e:
            print(e, flush=True)


def run(limit: float, command: "list[str]") -> int:
    process = subprocess.Popen(
        command,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        start_new_session=True,
    )
    chunks = queue.Queue()

    def read():
        while chunk := os.read(process.stdout.fileno(), 65536):
            chunks.put(chunk)
        chunks.put(None)

    threading.Thread(target=read, daemon=True).start()
    while True:
        try:
            chunk = chunks.get(timeout=limit)
        except queue.Empty:
            print(f"\nNo output for {limit:g} seconds.", flush=True)
            diagnose()
            # The whole process group, since `bazel` may be Bazelisk, which runs the real client as a
            # child.
            os.killpg(process.pid, signal.SIGKILL)
            process.wait()
            print(
                f"::error::Killed {command[0]}: it printed nothing for {limit:g} seconds",
                flush=True,
            )
            return 1
        if chunk is None:
            return process.wait()
        sys.stdout.buffer.write(chunk)
        sys.stdout.buffer.flush()


if __name__ == "__main__":
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    sys.exit(run(float(sys.argv[1]), sys.argv[2:]))
