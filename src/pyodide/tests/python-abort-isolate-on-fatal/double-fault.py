# Copyright (c) 2026 Cloudflare, Inc.
# Licensed under the Apache 2.0 license found in the LICENSE file or at:
#     https://opensource.org/licenses/Apache-2.0


async def test(ctrl, env, ctx):
    # Pyodide's fatal error handler replaces every public API property before it calls on_fatal.
    # A non-configurable property makes Object.defineProperty throw there, so Pyodide logs
    # "Another error occurred while handling the fatal error" and skips on_fatal. This is the
    # double fault seen in production when the traceback dump runs on corrupted memory. The
    # isolate must still be aborted.
    import pyodide_js
    from _pyodide_core import trigger_fatal_error
    from js import Object
    from pyodide.ffi import to_js

    Object.defineProperty(
        pyodide_js,
        "nonConfigurableForTest",
        to_js({"value": 1, "configurable": False}, dict_converter=Object.fromEntries),
    )
    trigger_fatal_error()
