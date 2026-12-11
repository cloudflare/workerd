// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Tests for `jsg::Function<S>`, a JavaScript function with a typed signature.

use std::cell::Cell;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;

use jsg::Dict;
use jsg::ExceptionType;
use jsg::FromJS;
use jsg::Function;
use jsg::LenientOption;
use jsg::Promise;
use jsg::ToJS;
use jsg::TracedPromise;
use jsg::TypeInfo;
use jsg::v8;
use jsg_macros::jsg_method;
use jsg_macros::jsg_oneof;
use jsg_macros::jsg_resource;
use jsg_macros::jsg_struct;

#[jsg_resource]
struct Controller {
    cron: String,
}

#[jsg_resource]
impl Controller {
    #[jsg_method]
    pub fn cron(&self) -> String {
        self.cron.clone()
    }
}

/// The shape of C++ `ExportedHandler::ScheduledHandler`, with `kj::Promise<void>` as the typed
/// promise a Rust port would await.
type ScheduledHandler =
    fn(jsg::Rc<Controller>, v8::Value, Option<jsg::Rc<Controller>>) -> TracedPromise<()>;

type Add = fn(f64, f64) -> f64;

/// A subset of C++ `ExportedHandler`: a value of the wrong type reads as absent.
#[jsg_struct]
struct Handlers {
    pub scheduled: LenientOption<Function<ScheduledHandler>>,
    pub add: LenientOption<Function<Add>>,
}

fn function<S: jsg::Signature>(
    lock: &mut jsg::Lock<'_>,
    ctx: &crate::EvalContext<'_>,
    code: &str,
) -> jsg::Result<Function<S>> {
    let value = ctx.eval_raw(lock, code).expect("code should evaluate");
    Function::<S>::from_js(lock, value)
}

#[test]
fn call_converts_arguments_and_result() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let add = function::<Add>(lock, ctx, "(a, b) => a + b")?;
        assert_eq!(add.call(lock, (2.0, 3.0))?, 5.0);
        Ok(())
    });
}

#[test]
fn result_conversion_error_is_returned() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let f = function::<fn() -> jsg::Rc<Controller>>(lock, ctx, "() => 42")?;
        let Err(err) = f.call(lock, ()) else {
            panic!("a number is not a Controller");
        };
        assert_eq!(err.name, ExceptionType::TypeError);
        assert_eq!(
            err.message,
            "Callback returned incorrect type; expected 'Controller'"
        );
        Ok(())
    });
}

#[test]
fn unit_result_discards_any_value() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let f = function::<fn(String)>(lock, ctx, "(s) => { globalThis.seen = s; return 42; }")?;
        f.call(lock, ("hi".to_owned(),))?;
        let seen: String = ctx.eval(lock, "seen").unwrap();
        assert_eq!(seen, "hi");
        Ok(())
    });
}

#[test]
fn from_js_rejects_non_function() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let Err(err) = function::<Add>(lock, ctx, "42") else {
            panic!("a number is not a function");
        };
        assert_eq!(err.name, ExceptionType::TypeError);
        assert_eq!(err.message, "Expected function but got number");
        Ok(())
    });
}

#[jsg_resource]
struct Takes {
    /// Whether `throwThenCall()`'s call failed with a pending error.
    saw_pending: Cell<Option<bool>>,
}

impl Takes {
    fn new(lock: &mut jsg::Lock<'_>) -> jsg::Rc<Self> {
        jsg::Rc::new(
            lock,
            Self {
                saw_pending: Cell::new(None),
            },
        )
    }
}

#[jsg_resource]
impl Takes {
    #[jsg_method]
    pub fn take_add(&self, lock: &mut jsg::Lock<'_>, add: Function<Add>) -> jsg::Result<f64> {
        add.call(lock, (1.0, 2.0))
    }

    /// Calls `tag`, which returns `this.tag`.
    #[jsg_method]
    pub fn take_tag(&self, lock: &mut jsg::Lock<'_>, tag: Function<Tag>) -> jsg::Result<String> {
        tag.call(lock, ())
    }

    /// Calls `first`, which throws, and then `second` with the exception pending, passing it a
    /// string too long for V8, whose conversion would fail with a `RangeError` of its own;
    /// records whether that call failed with a pending error, and fails as `first` did.
    #[jsg_method]
    pub fn throw_then_call<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        first: Function<fn()>,
        second: Function<fn(String)>,
    ) -> jsg::Result<()> {
        let first = first.call(lock, ());
        assert!(first.as_ref().is_err_and(jsg::Error::is_pending));
        let too_long = "a".repeat(usize::try_from(v8::String::MAX_LENGTH).unwrap() + 1);
        let second = second.call(lock, (too_long,));
        self.saw_pending
            .set(Some(second.is_err_and(|err| err.is_pending())));
        first
    }
}

/// An argument error names the type "function", as C++ JSG names `jsg::Function`.
#[test]
fn argument_error_names_function() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let takes = Takes::new(lock).to_js(lock)?;
        ctx.set_global(lock, "takes", takes);
        let message: String = ctx
            .eval(
                lock,
                "try { takes.takeAdd(42); 'ok' } catch (e) { `${e.name}: ${e.message}` }",
            )
            .unwrap();
        assert_eq!(
            message,
            "TypeError: Failed to execute 'takeAdd' on 'Takes': parameter 1 is not of type \
             'function'."
        );
        assert_eq!(
            ctx.eval::<f64>(lock, "takes.takeAdd((a, b) => a + b)")
                .unwrap(),
            3.0
        );
        Ok(())
    });
}

#[test]
fn thrown_exception_propagates() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let f = function::<fn()>(lock, ctx, "() => { throw new RangeError('boom'); }")?;
        let caught = lock.try_catch(|lock| f.call(lock, ()))?;
        let Err(exception) = caught else {
            panic!("the function throws");
        };
        ctx.set_global(lock, "caught", exception);
        let caught: String = ctx.eval(lock, "String(caught)").unwrap();
        assert_eq!(caught, "RangeError: boom");
        Ok(())
    });
}

#[test]
fn handle_markers_take_and_return_locals() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let f = function::<fn(v8::Value) -> v8::Object>(lock, ctx, "(x) => ({ x })")?;
        let arg = ctx.eval_raw(lock, "'value'").unwrap();
        let object: v8::Local<'_, v8::Object> = f.call(lock, (arg,))?;
        ctx.set_global(lock, "result", object);
        let x: String = ctx.eval(lock, "result.x").unwrap();
        assert_eq!(x, "value");
        Ok(())
    });
}

#[test]
fn promise_result_wraps_non_promise_value() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let f = function::<fn() -> TracedPromise<()>>(lock, ctx, "() => 42")?;
        let promise: Promise<'_, ()> = f.call(lock, ())?;
        assert!(promise.try_consume_resolved(lock).is_ok());
        Ok(())
    });
}

#[test]
fn call_with_receiver_sets_this() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let f = function::<fn() -> String>(lock, ctx, "(function () { return this.name; })")?;
        let receiver = ctx.eval_raw(lock, "({ name: 'me' })").unwrap();
        assert_eq!(f.call_with_receiver(lock, receiver, ())?, "me");
        Ok(())
    });
}

/// As `ExportedHandler::runScheduled` calls `scheduled`: a resource, a JS value and an
/// optional resource in, a promise out.
#[test]
fn struct_field_handler_is_called_with_resources() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let value = ctx
            .eval_raw(
                lock,
                "({ scheduled: async (c, env, ctx) => { globalThis.seen = c.cron() + env + (ctx === undefined); }, add: 'not a function' })",
            )
            .unwrap();
        let handlers = Handlers::from_js(lock, value)?;
        assert!(handlers.add.is_none());
        let Some(scheduled) = handlers.scheduled.as_ref() else {
            panic!("scheduled is a function");
        };
        let controller = jsg::Rc::new(
            lock,
            Controller {
                cron: "* * * * *".to_owned(),
            },
        );
        let env = ctx.eval_raw(lock, "'/env'").unwrap();
        let _promise = scheduled.call(lock, (controller, env, None))?;
        crate::Harness::run_microtasks(lock);
        let seen: String = ctx.eval(lock, "seen").unwrap();
        assert_eq!(seen, "* * * * */envtrue");
        Ok(())
    });
}

#[test]
fn rtti_describes_signature() {
    let mut cx = jsg::rtti::Context::default();
    let ty = Function::<Add>::describe(&mut cx);
    let jsg::rtti::Type::Function { args, result } = ty else {
        panic!("a typed function is described as a function, got {ty:?}");
    };
    assert_eq!(args.len(), 2);
    assert!(matches!(args[0], jsg::rtti::Type::Number));
    assert!(matches!(*result, jsg::rtti::Type::Number));
}

/// Returns `this.tag`, so that a test can tell which receiver a function was called with.
type Tag = fn() -> String;

const TAG: &str = "(function () { 'use strict'; return this.tag; })";

#[jsg_oneof]
enum TagOrText {
    Tag(Function<Tag>),
    Text(jsg::NonCoercible<String>),
}

#[jsg_struct]
struct Receivers {
    pub field: LenientOption<Function<Tag>>,
    pub optional: Option<Function<Tag>>,
    pub dict: Dict<Function<Tag>>,
    pub list: Vec<Function<Tag>>,
    pub either: TagOrText,
}

/// As C++ JSG's does, a function keeps the object it came from as its receiver: a struct's
/// object for a field, through an optional wrapper, a dictionary for a value, and otherwise the
/// global object, as for an array element or a union member.
#[test]
fn call_passes_the_receiver_it_was_converted_with() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        ctx.eval_raw(lock, "globalThis.tag = 'global'").unwrap();
        let value = ctx
            .eval_raw(
                lock,
                &format!(
                    "({{ tag: 'struct', field: {TAG}, optional: {TAG}, \
                       dict: Object.assign(Object.create({{ tag: 'dict' }}), {{ f: {TAG} }}), \
                       list: [{TAG}], either: {TAG} }})"
                ),
            )
            .unwrap();
        let receivers = Receivers::from_js(lock, value)?;
        let field = receivers.field.as_ref().expect("field is a function");
        assert_eq!(field.call(lock, ())?, "struct");
        let optional = receivers.optional.as_ref().expect("optional is a function");
        assert_eq!(optional.call(lock, ())?, "struct");
        let dict: Vec<_> = receivers.dict.into_iter().collect();
        assert_eq!(dict.len(), 1);
        assert_eq!(dict[0].1.call(lock, ())?, "dict");
        assert_eq!(receivers.list[0].call(lock, ())?, "global");
        let TagOrText::Tag(either) = &receivers.either else {
            panic!("either is a function");
        };
        assert_eq!(either.call(lock, ())?, "global");
        Ok(())
    });
}

/// A function converted on its own, such as a method argument, is called with the global object
/// as `this`, not `undefined`, even in strict mode.
#[test]
fn method_argument_is_called_with_the_global_object() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        ctx.eval_raw(lock, "globalThis.tag = 'global'").unwrap();
        let takes = Takes::new(lock).to_js(lock)?;
        ctx.set_global(lock, "takes", takes);
        let tag: String = ctx.eval(lock, &format!("takes.takeTag({TAG})")).unwrap();
        assert_eq!(tag, "global");
        let f = function::<Tag>(lock, ctx, TAG)?;
        assert_eq!(f.call(lock, ())?, "global");
        let strict = function::<fn() -> bool>(
            lock,
            ctx,
            "(function () { 'use strict'; return this === globalThis; })",
        )?;
        assert!(strict.call(lock, ())?);
        Ok(())
    });
}

#[jsg_struct]
struct OneField {
    pub field: LenientOption<Function<Tag>>,
}

static HANDLER_HOLDER_DROPS: AtomicUsize = AtomicUsize::new(0);

/// A resource that keeps a handler, which GC then reaches only through the resource's trace.
#[jsg_resource]
struct HandlerHolder {
    handler: jsg::RefCell<Option<Function<Tag>>>,
    drops: crate::DropCounter,
}

#[jsg_resource]
impl HandlerHolder {
    /// Keeps `handlers.field`, whose receiver is the object `handlers` was converted from.
    #[jsg_method]
    fn set(&self, lock: &mut jsg::Lock<'_>, handlers: OneField) {
        *self.handler.borrow_mut(lock) = handlers.field.0;
    }

    /// Calls a clone of the handler, as a resource that keeps one in a cell does.
    #[jsg_method]
    fn call_handler(&self, lock: &mut jsg::Lock<'_>) -> jsg::Result<String> {
        let handler = self.handler.borrow().as_ref().map(|f| f.clone(lock));
        handler.expect("a handler is set").call(lock, ())
    }
}

/// A resource's trace alone keeps its handler and the handler's receiver alive, and once nothing
/// else reaches the resource, lets both go, though each of them reaches the resource back: a
/// handle that the trace missed would stay strong and keep the cycle alive.
#[test]
fn handler_in_a_resource_is_traced() {
    HANDLER_HOLDER_DROPS.store(0, Ordering::SeqCst);
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let holder = jsg::Rc::new(
            lock,
            HandlerHolder {
                handler: jsg::RefCell::new(None),
                drops: crate::DropCounter(&HANDLER_HOLDER_DROPS),
            },
        );
        ctx.set_global(lock, "holder", holder);
        // The function reaches the holder through its closure, and its receiver through a
        // property, so each makes a cycle on its own. The script ends in `undefined` so that no
        // `Local` of either outlives it.
        ctx.eval_raw(
            lock,
            "holder.set({ tag: 'kept', holder, \
                          field: ((h) => function () { 'use strict'; void h; return this.tag; })(holder) }); \
             undefined",
        )
        .unwrap();
        crate::Harness::request_gc(lock);
        let tag: String = ctx.eval(lock, "holder.callHandler()").unwrap();
        assert_eq!(tag, "kept");
        assert_eq!(HANDLER_HOLDER_DROPS.load(Ordering::SeqCst), 0);
        ctx.eval_raw(lock, "globalThis.holder = undefined").unwrap();
        Ok(())
    });
    harness.run_in_context(|lock, _ctx| {
        crate::Harness::request_gc(lock);
        assert_eq!(HANDLER_HOLDER_DROPS.load(Ordering::SeqCst), 1);
        Ok(())
    });
}

/// With an exception pending, a call fails with a pending error and runs no JavaScript, and the
/// exception reaches JavaScript unchanged, though the call converts an argument first.
#[test]
fn call_with_exception_pending_fails() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let takes = Takes::new(lock);
        ctx.set_global(lock, "takes", takes.clone(lock));
        let caught: String = ctx
            .eval(
                lock,
                "globalThis.secondRan = false;
                 try {
                   takes.throwThenCall(() => { throw new RangeError('first'); },
                                       (arg) => { globalThis.secondRan = true; });
                   'nothing'
                 } catch (e) { String(e) }",
            )
            .unwrap();
        assert_eq!(caught, "RangeError: first");
        assert_eq!(takes.get(lock).saw_pending.get(), Some(true));
        assert!(!ctx.eval::<bool>(lock, "secondRan").unwrap());
        Ok(())
    });
}

/// A promise result that isn't a promise or a value of the promise's type fails at once, as C++
/// JSG's does; a promise that resolves to the wrong type rejects; and an exception thrown before
/// returning is an error, not a rejected promise.
#[test]
fn promise_result_of_a_type() {
    type MakeController = fn() -> TracedPromise<jsg::Rc<Controller>>;
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let f = function::<MakeController>(lock, ctx, "() => 42")?;
        let Err(err) = f.call(lock, ()) else {
            panic!("a number is not a promise or a Controller");
        };
        assert_eq!(
            err.message,
            "Callback returned incorrect type; expected 'Promise'"
        );

        let f = function::<MakeController>(lock, ctx, "async () => 42")?;
        let promise = f.call(lock, ())?;
        ctx.set_global(lock, "promise", promise);
        ctx.eval_raw(
            lock,
            "promise.then(() => { globalThis.settled = 'resolved'; }, \
                          (e) => { globalThis.settled = String(e); })",
        )
        .unwrap();
        crate::Harness::run_microtasks(lock);
        let settled: String = ctx.eval(lock, "settled").unwrap();
        assert_eq!(
            settled,
            "TypeError: Incorrect type for Promise: the Promise did not resolve to 'Controller'."
        );

        let f = function::<MakeController>(lock, ctx, "() => { throw new RangeError('sync'); }")?;
        let caught = lock.try_catch(|lock| f.call(lock, ()).map(drop))?;
        assert!(caught.is_err());
        Ok(())
    });
}
