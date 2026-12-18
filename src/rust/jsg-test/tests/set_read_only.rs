// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! `Local<Object>::set_read_only`, the counterpart of C++ `JsObject::setReadOnly()`.

use jsg::ToJS;
use jsg::v8;

#[test]
fn set_read_only_defines_a_read_only_property() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        let object = lock.new_object();
        let value = 7.0.to_js(lock)?;
        object.set_read_only(lock, "answer", value)?;
        ctx.set_global(lock, "object", object);
        assert!(
            ctx.eval::<bool>(
                lock,
                "const d = Object.getOwnPropertyDescriptor(object, 'answer'); \
                 d.value === 7 && !d.writable && d.enumerable && !d.configurable"
            )
            .unwrap()
        );
        // A write is ignored outside strict mode and throws in it.
        assert!(
            ctx.eval::<bool>(lock, "object.answer = 8; object.answer === 7")
                .unwrap()
        );
        assert!(
            ctx.eval::<bool>(
                lock,
                "(() => { 'use strict'; try { object.answer = 8; return false; } \
                 catch (e) { return e instanceof TypeError; } })()"
            )
            .unwrap()
        );
        assert!(
            ctx.eval::<bool>(lock, "delete object.answer; object.answer === 7")
                .unwrap()
        );
        Ok(())
    });
}

#[test]
fn set_read_only_runs_no_setter_on_the_prototype() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        let object = v8::Local::<v8::Object>::try_from(
            ctx.eval_raw(
                lock,
                "globalThis.setterRan = false; \
                 Object.create({ set answer(v) { globalThis.setterRan = true; } })",
            )
            .unwrap(),
        )
        .unwrap();
        let value = 7.0.to_js(lock)?;
        object.set_read_only(lock, "answer", value)?;
        ctx.set_global(lock, "object", object);
        assert!(
            ctx.eval::<bool>(
                lock,
                "!globalThis.setterRan && Object.hasOwn(object, 'answer')"
            )
            .unwrap()
        );
        Ok(())
    });
}
