// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! `jsg::Bytes`, the counterpart of C++ `kj::Array<kj::byte>` and `kj::Array<const kj::byte>`
//! parameters: it takes the bytes of any buffer source, read when Rust reads them as C++
//! `jsg::asBytes()` views them, and rejects anything else as C++ does.

use std::panic::AssertUnwindSafe;

use jsg::FromJS;
use jsg::ToJS;
use jsg_macros::jsg_method;
use jsg_macros::jsg_resource;
use jsg_macros::jsg_struct;

use super::panic_message;

#[jsg_struct]
struct Holder {
    pub data: jsg::Bytes,
}

#[jsg_resource]
struct Sink {}

/// The bytes, as a comma-separated list.
fn list(lock: &jsg::Lock<'_>, bytes: &jsg::Bytes) -> String {
    bytes
        .to_vec(lock)
        .iter()
        .map(u8::to_string)
        .collect::<Vec<_>>()
        .join(",")
}

#[jsg_resource]
impl Sink {
    /// The bytes it was given, as a comma-separated list.
    #[jsg_method]
    pub fn take(&self, lock: &mut jsg::Lock<'_>, bytes: jsg::Bytes) -> String {
        list(lock, &bytes)
    }

    /// The bytes it was given, read after `_count` converts.
    #[jsg_method]
    pub fn take_before(&self, lock: &mut jsg::Lock<'_>, bytes: jsg::Bytes, _count: u32) -> String {
        list(lock, &bytes)
    }

    /// The bytes of a struct's field.
    #[jsg_method]
    pub fn take_holder(&self, lock: &mut jsg::Lock<'_>, holder: Holder) -> String {
        list(lock, &holder.data)
    }

    /// The bytes it was given, returned.
    #[jsg_method]
    pub fn echo(&self, bytes: jsg::Bytes) -> jsg::Bytes {
        bytes
    }

    /// The bytes it was given, returned after `_count` converts.
    #[jsg_method]
    pub fn echo_after(&self, bytes: jsg::Bytes, _count: u32) -> jsg::Bytes {
        bytes
    }

    /// Bytes made in Rust.
    #[jsg_method]
    pub fn make(&self) -> jsg::Bytes {
        vec![1, 2].into()
    }
}

fn define(lock: &mut jsg::Lock<'_>, ctx: &crate::EvalContext<'_>) -> Result<(), jsg::Error> {
    let sink = jsg::Rc::new(lock, Sink {}).to_js(lock)?;
    ctx.set_global(lock, "sink", sink);
    Ok(())
}

#[test]
fn bytes_takes_every_buffer_source() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        define(lock, ctx)?;
        let cases = [
            ("sink.take(new Uint8Array([1, 2, 3]))", "1,2,3"),
            (
                "sink.take(new Uint8Array([0, 1, 2, 3, 4]).subarray(1, 3))",
                "1,2",
            ),
            ("sink.take(new Uint16Array([0x0201]))", "1,2"),
            (
                "sink.take(new DataView(new Uint8Array([5, 6, 7]).buffer, 1))",
                "6,7",
            ),
            ("sink.take(new Uint8Array([8, 9]).buffer)", "8,9"),
            ("sink.take(new ArrayBuffer(0))", ""),
            (
                "(() => { const s = new SharedArrayBuffer(2); new Uint8Array(s).set([3, 4]); \
                 return sink.take(s); })()",
                "3,4",
            ),
            ("sink.take(new SharedArrayBuffer(0))", ""),
            (
                "(() => { const s = new SharedArrayBuffer(2, { maxByteLength: 4 }); \
                 new Uint8Array(s).set([3, 4]); return sink.take(s); })()",
                "3,4",
            ),
            (
                "(() => { const s = new SharedArrayBuffer(3); new Uint8Array(s).set([3, 4, 5]); \
                 return sink.take(new Uint8Array(s, 1)); })()",
                "4,5",
            ),
            (
                "(() => { const s = new SharedArrayBuffer(3, { maxByteLength: 4 }); \
                 new Uint8Array(s).set([3, 4, 5]); return sink.take(new Uint8Array(s, 1)); })()",
                "4,5",
            ),
            ("sink.take(new Uint8Array(new ArrayBuffer(4), 2, 0))", ""),
            (
                "(() => { const b = new Uint8Array([1, 2]).buffer; b.transfer(); \
                 return sink.take(b); })()",
                "",
            ),
            (
                "(() => { const a = new Uint8Array([1, 2]); a.buffer.transfer(); \
                 return sink.take(a); })()",
                "",
            ),
            (
                "(() => { const b = new ArrayBuffer(4, { maxByteLength: 4 }); \
                 const a = new Uint8Array(b, 2, 2); b.resize(1); return sink.take(a); })()",
                "",
            ),
        ];
        for (code, expected) in cases {
            assert_eq!(ctx.eval::<String>(lock, code).unwrap(), expected, "{code}");
        }
        Ok(())
    });
}

#[test]
fn bytes_copies_what_it_takes() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        define(lock, ctx)?;
        let code = "const a = new Uint8Array([1]); const taken = sink.take(a); a[0] = 2; taken";
        assert_eq!(ctx.eval::<String>(lock, code).unwrap(), "1");
        Ok(())
    });
}

#[test]
fn try_to_vec_copies_as_to_vec_does() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        let sources = [
            "new Uint8Array([1, 2, 3]).subarray(1)",
            "new Uint8Array(new ArrayBuffer(2, { maxByteLength: 4 })).fill(7)",
            "new Uint8Array(new SharedArrayBuffer(2)).fill(9).buffer",
        ];
        for source in sources {
            let value = ctx.eval_raw(lock, source).unwrap();
            let bytes = jsg::Bytes::from_js(lock, value)?;
            let copy = bytes.to_vec(lock);
            assert_eq!(bytes.try_to_vec(lock)?, copy);
            assert_eq!(bytes.try_into_vec(lock)?, copy);
        }
        Ok(())
    });
}

#[test]
fn bytes_rejects_anything_else_as_cpp_does() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        define(lock, ctx)?;
        for value in ["'text'", "[1, 2]", "42", "undefined", "{}"] {
            let code = format!(
                "try {{ sink.take({value}); 'ok' }} catch (e) {{ `${{e.name}}: ${{e.message}}` }}"
            );
            assert_eq!(
                ctx.eval::<String>(lock, &code).unwrap(),
                "TypeError: Failed to execute 'take' on 'Sink': parameter 1 is not of type \
                 'ArrayBuffer or ArrayBufferView'.",
                "{value}"
            );
        }
        Ok(())
    });
}

#[test]
fn bytes_are_read_after_later_arguments_convert_as_cpp_views_them() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        define(lock, ctx)?;
        // A fixed-length buffer, whole, through a view or shared, is read when Rust reads it.
        let cases = [
            "const a = new Uint8Array([1, 2]); \
             return sink.takeBefore(a, { valueOf() { a[0] = 9; return 0; } })",
            "const a = new Uint8Array([1, 2]); \
             return sink.takeBefore(a.buffer, { valueOf() { a[0] = 9; return 0; } })",
            "const s = new SharedArrayBuffer(2); const a = new Uint8Array(s); a.set([1, 2]); \
             return sink.takeBefore(s, { valueOf() { a[0] = 9; return 0; } })",
        ];
        for code in cases {
            let code = format!("(() => {{ {code} }})()");
            assert_eq!(ctx.eval::<String>(lock, &code).unwrap(), "9,2", "{code}");
        }
        // The bytes are still read after the buffer is transferred, as the store stays alive.
        let code = "(() => { const a = new Uint8Array([1, 2]); \
                    return sink.takeBefore(a, { valueOf() { a.buffer.transfer(); return 0; } }); })()";
        assert_eq!(ctx.eval::<String>(lock, code).unwrap(), "1,2");
        // A resizable buffer's bytes are copied at conversion, as `asBytes()` copies them. So
        // are those of a view of shared WebAssembly memory made growable, whose backing store is
        // not resizable, since `asBytes()` asks the buffer; the growable buffer itself is
        // shared, as `asBytes()` shares a `SharedArrayBuffer`.
        let cases = [
            (
                "const b = new ArrayBuffer(2, { maxByteLength: 4 }); \
              const a = new Uint8Array(b); a.set([1, 2]); \
              return sink.takeBefore(a, { valueOf() { a[0] = 9; return 0; } })",
                "1,2",
            ),
            (
                "const b = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true }) \
              .toResizableBuffer(); const a = new Uint8Array(b, 0, 2); a.set([1, 2]); \
              return b.growable + ' ' + \
              sink.takeBefore(a, { valueOf() { a[0] = 9; return 0; } })",
                "true 1,2",
            ),
            (
                "const b = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true }) \
              .toResizableBuffer(); const a = new Uint8Array(b, 0, 2); a.set([1, 2]); \
              return sink.takeBefore(b, { valueOf() { a[0] = 9; return 0; } }) \
              .split(',').slice(0, 2).join()",
                "9,2",
            ),
        ];
        for (code, expected) in cases {
            let code = format!("(() => {{ {code} }})()");
            assert_eq!(ctx.eval::<String>(lock, &code).unwrap(), expected, "{code}");
        }
        Ok(())
    });
}

#[test]
fn bytes_name_the_type_in_a_struct_field_as_cpp_does() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        define(lock, ctx)?;
        assert_eq!(
            ctx.eval::<String>(lock, "sink.takeHolder({ data: new Uint8Array([1, 2]) })")
                .unwrap(),
            "1,2"
        );
        let code =
            "try { sink.takeHolder({ data: 'text' }); 'ok' } catch (e) { `${e.name}: ${e.message}` }";
        assert_eq!(
            ctx.eval::<String>(lock, code).unwrap(),
            "TypeError: Incorrect type for the 'data' field on 'Holder': the provided value is not \
             of type 'ArrayBuffer or ArrayBufferView'."
        );
        Ok(())
    });
}

#[test]
fn from_js_names_the_type() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        let text = ctx.eval_raw(lock, "'text'").unwrap();
        let Err(err) = jsg::Bytes::from_js(lock, text) else {
            panic!("a string is not bytes");
        };
        assert_eq!(
            err.message,
            "Expected ArrayBuffer or ArrayBufferView but got string"
        );
        Ok(())
    });
}

#[test]
fn returned_bytes_share_a_fixed_length_buffer_as_cpp_does() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        define(lock, ctx)?;
        // An ArrayBuffer over the same memory, both ways, even for a SharedArrayBuffer.
        let cases = [
            "const a = new Uint8Array([1, 2, 3]); const r = sink.echo(a.subarray(1)); \
             new Uint8Array(r)[0] = 9; a[2] = 8; \
             return [r.constructor.name, r.byteLength, a.join(), new Uint8Array(r).join()].join(' ')",
            "const a = new Uint8Array([1, 2, 3]); const r = sink.echo(a.buffer); \
             new Uint8Array(r)[1] = 9; a[2] = 8; \
             return [r.constructor.name, r.byteLength, a.join(), new Uint8Array(r).join()].join(' ')",
        ];
        let expected = [
            "ArrayBuffer 2 1,9,8 9,8",
            "ArrayBuffer 3 1,9,8 1,9,8",
        ];
        for (code, expected) in cases.iter().zip(expected) {
            let code = format!("(() => {{ {code} }})()");
            assert_eq!(ctx.eval::<String>(lock, &code).unwrap(), expected, "{code}");
        }
        let code = "(() => { const s = new SharedArrayBuffer(2); const a = new Uint8Array(s); \
                    const r = sink.echo(s); new Uint8Array(r)[0] = 9; \
                    return [r.constructor.name, a.join()].join(' '); })()";
        assert_eq!(ctx.eval::<String>(lock, code).unwrap(), "ArrayBuffer 9,0");
        // The source's memory stays alive with the returned buffer after a transfer.
        let code = "(() => { const a = new Uint8Array([1, 2]); const r = sink.echo(a); \
                    a.buffer.transfer(); return new Uint8Array(r).join(); })()";
        assert_eq!(ctx.eval::<String>(lock, code).unwrap(), "1,2");
        Ok(())
    });
}

#[test]
fn returned_bytes_copy_what_conversion_copied_as_cpp_does() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        define(lock, ctx)?;
        // A resizable buffer's bytes, copied at conversion, are copied into a new fixed-length
        // buffer.
        let code = "(() => { const b = new ArrayBuffer(2, { maxByteLength: 4 }); \
                    const a = new Uint8Array(b); a.set([1, 2]); const r = sink.echo(a); \
                    new Uint8Array(r)[0] = 9; \
                    return [r.resizable, a.join(), new Uint8Array(r).join()].join(' '); })()";
        assert_eq!(ctx.eval::<String>(lock, code).unwrap(), "false 1,2 9,2");
        assert_eq!(
            ctx.eval::<String>(lock, "new Uint8Array(sink.make()).join()")
                .unwrap(),
            "1,2"
        );
        // So are an immutable buffer's, whole or through a view, as `asBytes()` copies them.
        let cases = [
            (
                "const b = new Uint8Array([1, 2]).buffer.transferToImmutable(); \
              const r = sink.echo(b); new Uint8Array(r)[0] = 9; \
              return [new Uint8Array(b).join(), new Uint8Array(r).join()].join(' ')",
                "1,2 9,2",
            ),
            (
                "const b = new Uint8Array([1, 2, 3]).buffer.transferToImmutable(); \
              const r = sink.echo(new Uint8Array(b, 1)); new Uint8Array(r)[0] = 9; \
              return [new Uint8Array(b).join(), new Uint8Array(r).join()].join(' ')",
                "1,2,3 9,3",
            ),
        ];
        for (code, expected) in cases {
            let code = format!("(() => {{ {code} }})()");
            assert_eq!(ctx.eval::<String>(lock, &code).unwrap(), expected, "{code}");
        }
        for code in [
            "sink.echo(new ArrayBuffer(0)).byteLength",
            "(() => { const b = new ArrayBuffer(2); b.transfer(); \
             return sink.echo(b).byteLength; })()",
        ] {
            assert_eq!(ctx.eval::<u32>(lock, code).unwrap(), 0, "{code}");
        }
        Ok(())
    });
}

#[test]
fn returned_bytes_copy_memory_made_immutable_after_conversion() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        define(lock, ctx)?;
        // `transferToImmutable()` keeps the memory, which C++ would share with the returned
        // buffer, so that JavaScript could write an immutable buffer.
        let code = "(() => { const a = new Uint8Array([1, 2]); let b; \
                    const r = sink.echoAfter(a, \
                      { valueOf() { b = a.buffer.transferToImmutable(); return 0; } }); \
                    new Uint8Array(r)[0] = 9; \
                    return [b.immutable, new Uint8Array(b).join(), new Uint8Array(r).join()] \
                      .join(' '); })()";
        assert_eq!(ctx.eval::<String>(lock, code).unwrap(), "true 1,2 9,2");
        Ok(())
    });
}

/// Reading bytes under the lock of an isolate other than the one they were converted in panics,
/// returning them is an internal error, and they still work in their own isolate.
#[test]
fn bytes_of_another_isolate_are_refused() {
    const MESSAGE: &str =
        "attempt to use a jsg::Bytes in an isolate other than the one it was created in";
    let a = crate::Harness::new();
    let b = crate::Harness::new();
    let mut taken = Vec::new();
    a.run_in_context(|lock, ctx| {
        for _ in 0..2 {
            let value = ctx.eval_raw(lock, "new Uint8Array([1, 2])").unwrap();
            taken.push(jsg::Bytes::from_js(lock, value)?);
        }
        Ok(())
    });
    let returned = taken.pop().expect("converted in A");
    let read = taken.pop().expect("converted in A");

    let result = std::panic::catch_unwind(AssertUnwindSafe(|| {
        b.run_in_context(|lock, _ctx| {
            let _bytes = read.to_vec(lock);
            Ok(())
        });
    }));
    let payload = result.expect_err("reading A's bytes in B must panic");
    assert_eq!(panic_message(&*payload), MESSAGE);

    b.run_in_context(|lock, _ctx| {
        let Err(err) = returned.to_js(lock) else {
            panic!("returning A's bytes in B must fail");
        };
        assert_eq!(err.name, jsg::ExceptionType::Error);
        assert_eq!(err.message, MESSAGE);
        Ok(())
    });

    a.run_in_context(|lock, _ctx| {
        assert_eq!(read.into_vec(lock), [1, 2]);
        Ok(())
    });
}
