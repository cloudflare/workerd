// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Compiling JavaScript and WebAssembly from Rust: `v8::Script`, `v8::Function::compile` and
//! `v8::WasmModuleObject::compile`, and the isolate's eval setting.

use std::cell::Cell;

use jsg::FromJS;
use jsg::v8;
use jsg_macros::jsg_method;
use jsg_macros::jsg_resource;

use crate::Harness;

/// `(module (func (export "answer") (result i32) i32.const 42))`.
const ANSWER_MODULE: &[u8] = &[
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, // magic and version
    0x01, 0x05, 0x01, 0x60, 0x00, 0x01, 0x7f, // type section: () -> i32
    0x03, 0x02, 0x01, 0x00, // function section: one function of type 0
    0x07, 0x0a, 0x01, 0x06, b'a', b'n', b's', b'w', b'e', b'r', 0x00, 0x00, // export "answer"
    0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x2a, 0x0b, // code section: i32.const 42
];

/// `(module (import "wasm:js-string" "length" (func (param externref) (result i32)))
/// (export "length" (func 0)))`.
const JS_STRING_LENGTH_MODULE: &[u8] = &[
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, // magic and version
    0x01, 0x06, 0x01, 0x60, 0x01, 0x6f, 0x01, 0x7f, // type section: (externref) -> i32
    0x02, 0x19, 0x01, // import section: one import
    0x0e, b'w', b'a', b's', b'm', b':', b'j', b's', b'-', b's', b't', b'r', b'i', b'n', b'g', 0x06,
    b'l', b'e', b'n', b'g', b't', b'h', 0x00, 0x00, // "length", a function of type 0
    0x07, 0x0a, 0x01, 0x06, b'l', b'e', b'n', b'g', b't', b'h', 0x00, 0x00, // export "length"
];

/// `(module (import "wasm:js/string-constants" "hello" (global externref))
/// (export "hello" (global 0)))`.
const STRING_CONSTANT_MODULE: &[u8] = &[
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, // magic and version
    0x02, 0x23, 0x01, // import section: one import
    0x18, b'w', b'a', b's', b'm', b':', b'j', b's', b'/', b's', b't', b'r', b'i', b'n', b'g', b'-',
    b'c', b'o', b'n', b's', b't', b'a', b'n', b't', b's', //
    0x05, b'h', b'e', b'l', b'l', b'o', 0x03, 0x6f, 0x00, // "hello", an immutable externref
    0x07, 0x09, 0x01, 0x05, b'h', b'e', b'l', b'l', b'o', 0x03, 0x00, // export "hello"
];

/// `(module (func (export "trap") unreachable))`.
const TRAP_MODULE: &[u8] = &[
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, // magic and version
    0x01, 0x04, 0x01, 0x60, 0x00, 0x00, // type section: () -> ()
    0x03, 0x02, 0x01, 0x00, // function section: one function of type 0
    0x07, 0x08, 0x01, 0x04, b't', b'r', b'a', b'p', 0x00, 0x00, // export "trap"
    0x0a, 0x05, 0x01, 0x03, 0x00, 0x00, 0x0b, // code section: unreachable
];

fn string<'s>(lock: &mut jsg::Lock<'s>, value: &str) -> v8::Local<'s, v8::String> {
    v8::String::new_from_utf8(lock, value.as_bytes()).unwrap()
}

/// The message of the error `value`, as `String(value)` makes it.
fn message<'s>(lock: &mut jsg::Lock<'s>, value: v8::Local<'s, v8::Value>) -> String {
    String::from_js(lock, value).unwrap()
}

#[test]
fn a_script_runs_in_the_global_scope_and_returns_its_completion_value() {
    Harness::new().run_in_context(|lock, ctx| {
        assert!(!lock.is_eval_allowed());
        ctx.eval_raw(lock, "globalThis.base = 40;").unwrap();
        let source = string(lock, "const local = 2; base + local");
        let name = string(lock, "answer.js");
        let script = v8::Script::compile(lock, source, name)?;
        let result = script.run(lock)?;
        assert_eq!(u32::from_js(lock, result)?, 42);
        Ok(())
    });
}

#[test]
fn a_script_that_does_not_compile_leaves_a_syntax_error_pending() {
    Harness::new().run_in_context(|lock, _ctx| {
        let caught = lock.try_catch(|lock| {
            let source = string(lock, "(");
            let name = string(lock, "broken.js");
            v8::Script::compile(lock, source, name).map(|_| ())
        })?;
        let exception = caught.expect_err("the script must not compile");
        assert!(message(lock, exception).starts_with("SyntaxError"));
        Ok(())
    });
}

#[test]
fn what_a_script_throws_stays_pending() {
    Harness::new().run_in_context(|lock, _ctx| {
        let caught = lock.try_catch(|lock| {
            let source = string(lock, "throw new RangeError('thrown')");
            let name = string(lock, "throws.js");
            let script = v8::Script::compile(lock, source, name)?;
            script.run(lock).map(|_| ())
        })?;
        let exception = caught.expect_err("the script must throw");
        assert_eq!(message(lock, exception), "RangeError: thrown");
        Ok(())
    });
}

#[test]
fn a_compiled_function_takes_its_parameters_and_the_name_it_is_given() {
    Harness::new().run_in_context(|lock, ctx| {
        assert!(!lock.is_eval_allowed());
        let source = string(lock, "return a * b;");
        let name = string(lock, "multiply");
        let params = [string(lock, "a"), string(lock, "b")];
        let function = v8::Function::compile(lock, source, name, &params)?;
        function.set_name(name);
        assert!(!v8::Local::<v8::Value>::from(function).is_async_function());
        ctx.set_global(lock, "multiply", v8::Local::<v8::Value>::from(function));
        assert_eq!(ctx.eval::<u32>(lock, "multiply(6, 7)").unwrap(), 42);
        assert_eq!(
            ctx.eval::<String>(lock, "multiply.name").unwrap(),
            "multiply"
        );
        assert_eq!(ctx.eval::<u32>(lock, "multiply.length").unwrap(), 2);
        Ok(())
    });
}

#[test]
fn a_function_body_that_does_not_compile_leaves_a_syntax_error_pending() {
    Harness::new().run_in_context(|lock, _ctx| {
        let caught = lock.try_catch(|lock| {
            let source = string(lock, "return (;");
            let name = string(lock, "broken");
            v8::Function::compile(lock, source, name, &[]).map(|_| ())
        })?;
        let exception = caught.expect_err("the function must not compile");
        assert!(message(lock, exception).starts_with("SyntaxError"));
        Ok(())
    });
}

/// While an exception is pending, compiling and running do nothing and return a pending error,
/// and the exception reaches the `try_catch` unchanged.
#[test]
fn nothing_compiles_or_runs_while_an_exception_is_pending() {
    Harness::new().run_in_context(|lock, ctx| {
        ctx.eval_raw(lock, "globalThis.ran = false;").unwrap();
        let source = string(lock, "globalThis.ran = true;");
        let name = string(lock, "runs.js");
        let script = v8::Script::compile(lock, source, name)?;
        let caught = lock
            .try_catch(|lock| {
                lock.throw_error("already pending");
                let source = string(lock, "1");
                let name = string(lock, "pending.js");
                let err = v8::Script::compile(lock, source, name).expect_err("compiled a script");
                assert!(err.is_pending(), "not pending: {err}");
                let err = script.run(lock).expect_err("ran the script");
                assert!(err.is_pending(), "not pending: {err}");
                let err = v8::Function::compile(lock, source, name, &[])
                    .expect_err("compiled a function");
                assert!(err.is_pending(), "not pending: {err}");
                let err = v8::WasmModuleObject::compile(
                    lock,
                    ANSWER_MODULE,
                    &v8::WasmCompileOptions::default(),
                )
                .expect_err("compiled a wasm module");
                assert!(err.is_pending(), "not pending: {err}");
                Err::<(), _>(err)
            })
            .expect("execution should not be terminating")
            .expect_err("should have caught an exception");
        assert_eq!(message(lock, caught), "Error: already pending");
        assert!(!ctx.eval::<bool>(lock, "ran").unwrap());
        Ok(())
    });
}

#[jsg_resource]
struct Terminator {
    /// Whether every call failed with the termination still pending.
    saw_pending: Cell<bool>,
}

#[jsg_resource]
impl Terminator {
    /// Compiles a script, is terminated, then compiles and runs, which must do nothing and leave
    /// the termination pending.
    #[jsg_method]
    fn compile_while_terminating<'s>(&self, lock: &mut jsg::Lock<'s>) -> Result<(), jsg::Error> {
        let source = string(lock, "globalThis.ran = true;");
        let name = string(lock, "runs.js");
        let script = v8::Script::compile(lock, source, name)?;
        Harness::terminate_and_deliver(lock);
        let errors = [
            v8::Script::compile(lock, source, name).map(|_| ()),
            script.run(lock).map(|_| ()),
            v8::Function::compile(lock, source, name, &[]).map(|_| ()),
            v8::WasmModuleObject::compile(lock, ANSWER_MODULE, &v8::WasmCompileOptions::default())
                .map(|_| ()),
        ]
        .map(|result| result.expect_err("compiled or ran while terminating"));
        self.saw_pending
            .set(errors.iter().all(jsg::Error::is_pending) && lock.is_execution_terminating());
        let [.., err] = errors;
        Err(err)
    }
}

/// While execution is terminating, compiling and running do nothing and return a pending error,
/// and returning it keeps the termination: JavaScript cannot catch it or run on.
#[test]
fn nothing_compiles_or_runs_while_execution_is_terminating() {
    Harness::new().run_in_context(|lock, ctx| {
        let terminator = jsg::Rc::new(
            lock,
            Terminator {
                saw_pending: Cell::new(false),
            },
        );
        ctx.set_global(lock, "terminator", terminator.clone(lock));
        let result = ctx.eval_raw(
            lock,
            "globalThis.ran = false; globalThis.caught = false; globalThis.after = false;
             try { terminator.compileWhileTerminating(); }
             catch (e) { globalThis.caught = true; }
             globalThis.after = true;",
        );
        assert!(result.is_err(), "the script was not terminated");
        assert!(terminator.get(lock).saw_pending.get());
        assert!(!ctx.eval::<bool>(lock, "globalThis.ran").unwrap());
        assert!(!ctx.eval::<bool>(lock, "globalThis.caught").unwrap());
        assert!(!ctx.eval::<bool>(lock, "globalThis.after").unwrap());
        Ok(())
    });
}

#[test]
fn is_async_function_tells_async_functions_apart() {
    Harness::new().run_in_context(|lock, ctx| {
        let async_function = ctx.eval_raw(lock, "(async function () {})").unwrap();
        let function = ctx.eval_raw(lock, "(function () {})").unwrap();
        let object = ctx.eval_raw(lock, "({})").unwrap();
        assert!(async_function.is_async_function());
        assert!(!function.is_async_function());
        assert!(!object.is_async_function());
        Ok(())
    });
}

#[test]
fn a_wasm_module_compiles_from_its_bytes_while_eval_is_disallowed() {
    Harness::new().run_in_context(|lock, ctx| {
        assert!(!lock.is_eval_allowed());
        let module =
            v8::WasmModuleObject::compile(lock, ANSWER_MODULE, &v8::WasmCompileOptions::default())?;
        ctx.set_global(lock, "answerModule", v8::Local::<v8::Value>::from(module));
        assert_eq!(
            ctx.eval::<u32>(
                lock,
                "new WebAssembly.Instance(answerModule).exports.answer()"
            )
            .unwrap(),
            42
        );
        Ok(())
    });
}

/// Instantiates `module`, a global, without imports, and returns what `then` evaluates to with
/// the instance as `instance`, or the string of what instantiating throws.
fn instantiate_then<'s>(
    lock: &mut jsg::Lock<'s>,
    ctx: &crate::EvalContext<'_>,
    module: v8::Local<'s, v8::WasmModuleObject>,
    then: &str,
) -> String {
    ctx.set_global(lock, "module", v8::Local::<v8::Value>::from(module));
    ctx.eval::<String>(
        lock,
        &format!(
            "try {{ const instance = new WebAssembly.Instance(module); String({then}); }}
             catch (e) {{ String(e); }}"
        ),
    )
    .unwrap()
}

#[test]
fn js_string_builtins_are_imported_only_when_asked_for() {
    Harness::new().run_in_context(|lock, ctx| {
        let options = v8::WasmCompileOptions {
            builtins: v8::WasmBuiltins::JS_STRING,
            ..Default::default()
        };
        let module = v8::WasmModuleObject::compile(lock, JS_STRING_LENGTH_MODULE, &options)?;
        let length = "instance.exports.length('abc')";
        assert_eq!(instantiate_then(lock, ctx, module, length), "3");

        let options = v8::WasmCompileOptions::default();
        let module = v8::WasmModuleObject::compile(lock, JS_STRING_LENGTH_MODULE, &options)?;
        assert!(instantiate_then(lock, ctx, module, length).starts_with("TypeError"));
        Ok(())
    });
}

#[test]
fn imported_string_constants_come_from_the_module_named() {
    Harness::new().run_in_context(|lock, ctx| {
        let options = v8::WasmCompileOptions {
            imported_string_constants_module: Some("wasm:js/string-constants"),
            ..Default::default()
        };
        let module = v8::WasmModuleObject::compile(lock, STRING_CONSTANT_MODULE, &options)?;
        let hello = "instance.exports.hello.value";
        assert_eq!(instantiate_then(lock, ctx, module, hello), "hello");

        let options = v8::WasmCompileOptions::default();
        let module = v8::WasmModuleObject::compile(lock, STRING_CONSTANT_MODULE, &options)?;
        assert!(instantiate_then(lock, ctx, module, hello).starts_with("TypeError"));
        Ok(())
    });
}

#[test]
fn stack_traces_show_the_source_url() {
    Harness::new().run_in_context(|lock, ctx| {
        let stack = "(() => { try { instance.exports.trap(); } catch (e) { return e.stack; } })()";
        let options = v8::WasmCompileOptions {
            source_url: Some("https://example.com/trap.wasm"),
            ..Default::default()
        };
        let module = v8::WasmModuleObject::compile(lock, TRAP_MODULE, &options)?;
        let trace = instantiate_then(lock, ctx, module, stack);
        assert!(trace.contains("https://example.com/trap.wasm"), "{trace}");

        let options = v8::WasmCompileOptions::default();
        let module = v8::WasmModuleObject::compile(lock, TRAP_MODULE, &options)?;
        let trace = instantiate_then(lock, ctx, module, stack);
        assert!(trace.contains("wasm://"), "{trace}");
        assert!(!trace.contains("example.com"), "{trace}");
        Ok(())
    });
}

#[test]
fn bytes_that_are_not_a_wasm_module_leave_a_compile_error_pending() {
    Harness::new().run_in_context(|lock, _ctx| {
        let caught = lock.try_catch(|lock| {
            v8::WasmModuleObject::compile(lock, b"not wasm", &v8::WasmCompileOptions::default())
                .map(|_| ())
        })?;
        let exception = caught.expect_err("the bytes must not compile");
        assert!(message(lock, exception).starts_with("CompileError"));
        Ok(())
    });
}

#[test]
fn set_allow_eval_turns_eval_on_and_off() {
    Harness::new().run_in_context(|lock, ctx| {
        assert!(!lock.is_eval_allowed());
        assert!(ctx.eval_raw(lock, "eval('1')").is_err());
        lock.set_allow_eval(true);
        assert!(lock.is_eval_allowed());
        assert_eq!(ctx.eval::<u32>(lock, "eval('1 + 1')").unwrap(), 2);
        lock.set_allow_eval(false);
        assert!(!lock.is_eval_allowed());
        assert!(ctx.eval_raw(lock, "eval('1')").is_err());
        Ok(())
    });
}

#[test]
fn is_starting_from_snapshot_is_true_only_in_an_isolate_started_from_one() {
    Harness::new().run_in_context(|lock, _ctx| {
        assert!(!lock.is_starting_from_snapshot());
        Ok(())
    });
    crate::snapshot_round_trip(
        |_lock, _ctx| Ok(()),
        |lock, _ctx| {
            assert!(lock.is_starting_from_snapshot());
            Ok(())
        },
    )
    .unwrap();
}
