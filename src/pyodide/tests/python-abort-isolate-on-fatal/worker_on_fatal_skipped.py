# Copyright (c) 2026 Cloudflare, Inc.
# Licensed under the Apache 2.0 license found in the LICENSE file or at:
#     https://opensource.org/licenses/Apache-2.0

import js
import pyodide_js

from pyodide.ffi import to_js


async def test(ctrl, env, ctx):
    # On a fatal error, Pyodide redefines each of its JS API properties to throw before it calls on_fatal.
    # A non-configurable property makes that throw, so Pyodide skips on_fatal, and the isolate must still be aborted.
    descriptor = to_js(
        {"value": 1, "configurable": False}, dict_converter=js.Object.fromEntries
    )
    js.Object.defineProperty(pyodide_js, "nonConfigurableForTest", descriptor)

    from _pyodide_core import trigger_fatal_error

    trigger_fatal_error()
