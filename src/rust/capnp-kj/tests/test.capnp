# Copyright (c) 2026 Cloudflare, Inc.
# Licensed under the Apache 2.0 license found in the LICENSE file or at:
#     https://opensource.org/licenses/Apache-2.0

@0xd6a2c5f1e8b94a37;

using Cxx = import "/capnp/c++.capnp";

# The interface capnp-kj's tests serve and call in both directions.

const testDetailId :UInt64 = 0xfb6af114adefc40d;
# The id of the exception detail that `fail()` attaches.

interface TestEcho {
  echo @0 (text :Text) -> (text :Text);
  # Returns `text`, with the server's prefix.

  fail @1 (description :Text) -> ();
  # Fails with `description`, and a `testDetailId` detail that holds `description`.

  child @2 (prefix :Text) -> (child :TestEcho);
  # Returns a server whose prefix is this server's prefix followed by `prefix`. For returned
  # capabilities and pipelining.

  callBack @3 (callee :TestEcho, text :Text) -> (text :Text);
  # Returns `callee.echo(text)`. For capabilities in params.

  write @4 (data :Data) -> stream;
  # Appends `data` to what `written()` returns. Writing "hang" never completes, like `hang()`, so
  # that calls queue behind it.

  written @5 () -> (data :Data);
  # Returns everything written so far.

  hang @6 () -> ();
  # Never completes. For cancellation.

  noop @7 () -> ();
  # Writes no results.

  tailEcho @8 (callee :TestEcho, text :Text) -> (text :Text);
  # Returns `callee.echo(text)`. The C++ server answers with a tail call; the Rust server leaves
  # the method unimplemented.

  forwardFail @9 (callee :TestEcho, description :Text) -> ();
  # Calls `callee.fail(description)` and fails with its error. Only the Rust server implements it.

  hangCancelable @10 () -> () $Cxx.allowCancellation;
  # Like `hang()`, but canceling the call cancels the C++ server's method. Only the C++ server
  # implements it.

  bounce @11 (data :Data) -> (data :Data);
  # Returns `data`. For benchmarks: no work besides moving the bytes each way.
}

interface TestOther {}
# An interface no test server serves, for checks that refuse a server of the wrong interface.

interface TestGeneric(T) {
  get @0 () -> (value :T);
}
# A generic interface, which RevocableRustServer refuses at compile time: every brand of it has
# the same id.

struct TestGenericScope(T) {
  value @0 :T;

  interface Nested {}
  # Generic as well, since it is nested in a generic struct.
}
