// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! `jsg::BufferSource`, the counterpart of C++ `jsg::JsBufferSource`: an `ArrayBuffer` or a view,
//! borrowed in place.

use jsg::FromJS;

fn convert<'s>(
    lock: &mut jsg::Lock<'s>,
    ctx: &crate::EvalContext<'_>,
    code: &str,
) -> jsg::Result<jsg::BufferSource<'s>> {
    let value = ctx.eval_raw(lock, code).unwrap();
    jsg::BufferSource::from_js(lock, value)
}

#[test]
fn buffer_source_borrows_buffers_and_views() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        for (code, expected) in [
            ("new Uint8Array([1, 2, 3]).buffer", &[1u8, 2, 3][..]),
            ("new Uint8Array([1, 2, 3, 4]).subarray(1, 3)", &[2, 3][..]),
            ("new DataView(new Uint8Array([5, 6]).buffer)", &[5, 6][..]),
            ("new Uint8Array(new SharedArrayBuffer(2))", &[0, 0][..]),
        ] {
            let source = convert(lock, ctx, code)?;
            source.with_bytes(lock, |bytes| assert_eq!(bytes, expected, "{code}"))?;
            assert_eq!(source.as_raw_slice().len(), expected.len(), "{code}");
        }
        Ok(())
    });
}

#[test]
fn buffer_source_reports_shared_memory() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        assert!(!convert(lock, ctx, "new ArrayBuffer(4)")?.is_shared());
        assert!(!convert(lock, ctx, "new Uint8Array(4)")?.is_shared());
        assert!(convert(lock, ctx, "new Uint8Array(new SharedArrayBuffer(4))")?.is_shared());
        Ok(())
    });
}

#[test]
fn buffer_source_reports_immutable_memory() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        for (code, expected) in [
            ("new ArrayBuffer(4)", false),
            ("new Uint8Array(4)", false),
            ("new Uint8Array(new SharedArrayBuffer(4))", false),
            ("new ArrayBuffer(4).transferToImmutable()", true),
            (
                "new Uint8Array(new ArrayBuffer(4).transferToImmutable(), 1)",
                true,
            ),
        ] {
            assert_eq!(
                convert(lock, ctx, code)?.is_immutable(lock),
                expected,
                "{code}"
            );
        }
        Ok(())
    });
}

#[test]
fn buffer_source_rejects_other_values_as_cpp_does() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        for (code, type_of) in [
            ("'abc'", "string"),
            ("[1, 2]", "object"),
            ("new SharedArrayBuffer(4)", "object"),
        ] {
            let Err(error) = convert(lock, ctx, code) else {
                panic!("{code} converted");
            };
            assert_eq!(
                error.message,
                format!("Expected BufferSource but got {type_of}"),
                "{code}"
            );
        }
        Ok(())
    });
}
