// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Tests for `jsg_cpp`: a Rust resource that takes, returns and holds C++ resources, and C++
//! resources that take, return and hold it (`crate::cpp_interop`).

use std::cell::Cell;

use jsg::v8;

use crate::Harness;
use crate::cpp_interop::HOST_DROPS;
use crate::cpp_interop::Host;
use crate::cpp_interop::HostDropCounter;
use crate::cpp_interop::ffi;

/// Sets the simulated request for the duration of a test.
struct InRequest;

impl InRequest {
    fn enter() -> Self {
        ffi::test_cpp_set_in_request(true);
        Self
    }
}

impl Drop for InRequest {
    fn drop(&mut self) {
        ffi::test_cpp_set_in_request(false);
    }
}

fn new_host(lock: &mut jsg::Lock<'_>) -> jsg::Rc<Host> {
    jsg::Rc::new(
        lock,
        Host {
            label: "test".to_owned(),
            held: jsg::RefCell::new(None),
            drops: HostDropCounter,
        },
    )
}

/// Runs a C++ constructor and returns the wrapper it made.
pub(super) fn new_cpp<'s>(
    lock: &jsg::Lock<'s>,
    constructor: impl FnOnce(*mut v8::ffi::Isolate) -> v8::ffi::MaybeLocal,
) -> v8::Local<'s, v8::Value> {
    let value = constructor(lock.isolate().as_ffi());
    // SAFETY: the constructor returned a handle in the scope `lock` stands for.
    unsafe { v8::Local::from_ffi_maybe(value) }.expect("the C++ constructor threw")
}

/// Sets the globals `h` (a `Host`), `greeter`, `derived` and `holder`.
fn set_globals(lock: &mut jsg::Lock<'_>, ctx: &crate::EvalContext<'_>, host: jsg::Rc<Host>) {
    ctx.set_global(lock, "h", host);
    // SAFETY: the constructors are called with the lock's isolate, in its scope.
    let greeter = new_cpp(lock, |isolate| unsafe {
        ffi::test_cpp_greeter_new(isolate, "Hello")
    });
    ctx.set_global(lock, "greeter", greeter);
    // SAFETY: as above.
    let derived = new_cpp(lock, |isolate| unsafe {
        ffi::test_cpp_derived_new(isolate)
    });
    ctx.set_global(lock, "derived", derived);
    // SAFETY: as above.
    let holder = new_cpp(lock, |isolate| unsafe { ffi::test_cpp_holder_new(isolate) });
    ctx.set_global(lock, "holder", holder);
}

fn eval<T>(code: &str) -> T
where
    T: for<'a> jsg::FromJS<'a, ResultType = T> + Default,
{
    let mut out = T::default();
    Harness::new().run_in_context(|lock, ctx| {
        let host = new_host(lock);
        set_globals(lock, ctx, host);
        out = ctx.eval(lock, code).unwrap();
        Ok(())
    });
    out
}

/// Runs `code`, which must throw, and returns the name and message of the exception.
fn eval_error(code: &str) -> (String, String) {
    let mut out = (String::new(), String::new());
    Harness::new().run_in_context(|lock, ctx| {
        let host = new_host(lock);
        set_globals(lock, ctx, host);
        let error = ctx
            .eval::<String>(lock, code)
            .unwrap_err()
            .unwrap_jsg_err(lock);
        out = (error.name.to_string(), error.message);
        Ok(())
    });
    out
}

#[test]
fn rust_method_takes_a_cpp_resource_and_calls_it() {
    assert_eq!(
        eval::<String>("h.greetWith(greeter, 'Rust')"),
        "Hello, Rust"
    );
}

#[test]
fn rust_method_rejects_another_type() {
    for argument in ["holder", "({})", "1", "undefined", "h"] {
        let (name, message) = eval_error(&format!("h.greetWith({argument}, 'x')"));
        assert_eq!(name, "TypeError", "{argument}: {message}");
    }
}

#[test]
fn rust_method_describes_a_cpp_resource_by_its_cpp_name() {
    let mut cx = jsg::rtti::Context::default();
    let greet_with =
        jsg::rtti::resource_members::<Host>(&mut cx, &mut jsg::rtti::TypeScript::default())
            .into_iter()
            .find_map(|member| match member {
                jsg::rtti::Member::Method {
                    name: "greetWith",
                    args,
                    ..
                } => Some(args),
                _ => None,
            })
            .unwrap();
    assert!(matches!(
        greet_with[0].ty,
        jsg::rtti::Type::CppStructure {
            name: "TestCppGreeter",
            fully_qualified_name: "workerd::cpp_interop_test::TestCppGreeter",
        }
    ));
}

#[test]
fn rust_method_takes_a_cpp_subclass() {
    assert_eq!(eval::<String>("h.kindOf(derived)"), "derived");
}

#[test]
fn lazy_property_returns_the_cpp_resource_of_the_request() {
    let _request = InRequest::enter();
    assert_eq!(
        eval::<String>(
            "[h.current === h.current, h.current.kind(), h.current.extra(), \
              h.kindOf(h.current)].join()"
        ),
        "true,derived,only on the subclass,derived"
    );
}

#[test]
fn lazy_property_is_undefined_outside_a_request() {
    // `None` is `undefined`, as C++ `jsg::Optional` is, which `ctx.cache` returns.
    assert!(eval::<bool>("h.current === undefined"));
}

#[test]
fn lazy_property_keeps_the_first_value_once_the_request_ends() {
    // An `ExecutionContext` can outlive the request that created it, so a ported one has to
    // decide whether `lazy_instance` memoization is right for each property.
    Harness::new().run_in_context(|lock, ctx| {
        let host = new_host(lock);
        set_globals(lock, ctx, host);
        let request = InRequest::enter();
        assert!(
            ctx.eval::<bool>(lock, "globalThis.first = h.current; first !== undefined")
                .unwrap()
        );
        drop(request);
        assert!(ctx.eval::<bool>(lock, "h.current === first").unwrap());
        Ok(())
    });
}

#[test]
fn cpp_method_returns_the_rust_resource_it_was_given() {
    assert!(eval::<bool>("holder.hold(h); holder.getHeld() === h"));
}

/// As C++ JSG does for a C++ resource, a C++ method takes an object inheriting from the Rust
/// resource's wrapper as the resource, and holds the wrapper itself.
#[test]
fn cpp_method_takes_an_object_inheriting_from_the_rust_resource() {
    for argument in [
        "Object.create(h)",
        "Object.create(Object.create(h))",
        // The search passes the wrapper of a C++ resource.
        "Object.setPrototypeOf(greeter, h)",
    ] {
        assert!(
            eval::<bool>(&format!("holder.hold({argument}); holder.getHeld() === h")),
            "{argument}"
        );
    }
    assert_eq!(
        eval::<String>(
            "[holder.which(Object.create(h)), holder.which(Object.create(greeter))].join()"
        ),
        "Host,TestCppGreeter"
    );
}

#[test]
fn cpp_method_rejects_another_type_for_the_rust_resource() {
    for argument in [
        "greeter",
        "({})",
        "1",
        "Object.create(null)",
        "new Proxy(h, {})",
        "Object.create(greeter)",
    ] {
        let (name, message) = eval_error(&format!("holder.hold({argument})"));
        assert_eq!(name, "TypeError", "{argument}: {message}");
    }
}

/// As for a Rust argument (`resource_prototype_chain.rs`), C++'s search for the Rust resource
/// runs no `getPrototypeOf` trap.
#[test]
fn cpp_method_search_runs_no_get_prototype_of_trap() {
    let code = super::resource_prototype_chain::proxy_trap_probe("holder.hold", "h");
    assert_eq!(eval::<String>(&code), "TypeError,TypeError,0");
}

#[test]
fn cpp_method_calls_the_rust_resource() {
    assert_eq!(
        eval::<String>("holder.hold(h); holder.describeHeld()"),
        "Host(test)"
    );
}

#[test]
fn cpp_union_tells_the_rust_resource_from_a_cpp_one() {
    assert_eq!(
        eval::<String>("[holder.which(h), holder.which(greeter)].join()"),
        "Host,TestCppGreeter"
    );
    let (name, _) = eval_error("holder.which(holder)");
    assert_eq!(name, "TypeError");
}

/// A union tries a C++ resource before a struct, even one declared before it, as C++ JSG tries a
/// `jsg::Ref<T>` before a `JSG_STRUCT`, which would take the resource as any object.
#[test]
fn rust_union_takes_a_cpp_resource_before_a_struct() {
    assert_eq!(
        eval::<String>("[h.greetOrDescribe(greeter), h.greetOrDescribe({ name: 'x' })].join()"),
        "Hello, union,options:x"
    );
}

/// A `jsg_cpp::Ref` has the union kind of C++ JSG's `jsg::Ref<T>`: a resource, tried before a
/// struct, and an interface-like type named by its C++ class. The `jsg` crate's table of kinds
/// can't name it, since `jsg` does not depend on `jsg_cpp`.
#[test]
fn cpp_ref_has_the_union_kind_of_a_cpp_ref() {
    type Greeter = jsg_cpp::Ref<ffi::TestCppGreeter>;
    assert_eq!(
        <Greeter as jsg::FromJS<'static>>::UNION_MEMBER,
        jsg::UnionMember::Resource
    );
    assert_eq!(
        <Greeter as jsg::UnionVariant>::UNION_TYPES,
        jsg::UnionTypes::INTERFACE_LIKE
    );
    assert_eq!(
        <Greeter as jsg::UnionVariant>::UNION_NAMES,
        ["workerd::cpp_interop_test::TestCppGreeter"]
    );
}

#[test]
fn rust_field_returns_the_cpp_resource_it_was_given() {
    assert!(eval::<bool>("h.hold(holder); h.held() === holder"));
}

#[test]
fn cpp_created_rust_resource_is_usable() {
    let mut out = String::new();
    Harness::new().run_in_context(|lock, ctx| {
        // SAFETY: as in `set_globals`.
        let holder = new_cpp(lock, |isolate| unsafe {
            ffi::test_cpp_holder_new_holding_host(isolate, "from C++")
        });
        ctx.set_global(lock, "holder", holder);
        out = ctx
            .eval(
                lock,
                "holder.getHeld().greetWith !== undefined && holder.describeHeld()",
            )
            .unwrap();
        Ok(())
    });
    assert_eq!(out, "Host(from C++)");
}

#[test]
fn kj_exception_from_cpp_becomes_its_js_error() {
    let (name, message) = eval_error("h.failWithTypeError(greeter)");
    assert_eq!(name, "TypeError");
    assert_eq!(message, "thrown by C++ as a kj::Exception");
}

/// Describes what `call` throws: its class, name, message and legacy code.
fn describe_thrown(call: &str) -> String {
    eval::<String>(&format!(
        "let e; try {{ {call}; }} catch (thrown) {{ e = thrown; }}
         `${{e.constructor.name}} ${{e.name}}: ${{e.message}} (${{e.code}})`"
    ))
}

#[test]
fn kj_exception_from_cpp_keeps_a_dom_exception_name_of_its_own() {
    assert_eq!(
        describe_thrown("h.failWithQuotaExceededError(greeter)"),
        "DOMException QuotaExceededError: thrown by C++ as a kj::Exception (22)",
    );
}

#[test]
fn kj_exception_from_cpp_keeps_dom_syntax_error_a_dom_exception() {
    assert_eq!(
        describe_thrown("h.failWithDomSyntaxError(greeter)"),
        "DOMException SyntaxError: thrown by C++ as a kj::Exception (12)",
    );
}

#[test]
fn js_exception_from_cpp_passes_through() {
    let (name, message) = eval_error("h.failWithJsError(greeter)");
    assert_eq!(name, "RangeError");
    assert_eq!(message, "thrown by C++ as a JavaScript exception");
}

#[test]
fn cpp_is_not_called_while_an_exception_is_pending() {
    Harness::new().run_in_context(|lock, ctx| {
        let host = new_host(lock);
        set_globals(lock, ctx, host);
        let greeter = ctx.eval_raw(lock, "greeter").unwrap();
        let greeter = <jsg_cpp::Ref<ffi::TestCppGreeter> as jsg::FromJS>::from_js(lock, greeter)?;
        let caught = lock
            .try_catch(|lock| {
                lock.throw_error("already pending");
                // Run, `greet()` would succeed and return "Hello, x". Not run, the call fails and
                // the exception stays pending.
                let err = greeter
                    .get(lock)
                    .greet(lock, "x")
                    .expect_err("should not run the C++");
                assert!(err.is_pending(), "not pending: {err}");
                Err::<(), _>(err)
            })
            .expect("execution should not be terminating")
            .expect_err("should have caught an exception");
        ctx.set_global(lock, "caught", caught);
        assert_eq!(
            ctx.eval::<String>(lock, "caught.message").unwrap(),
            "already pending"
        );
        Ok(())
    });
}

#[test]
fn cross_heap_cycle_is_collected() {
    HOST_DROPS.with(|drops| drops.set(0));
    let destroyed = ffi::test_cpp_holders_destroyed();
    let harness = Harness::new();
    harness.run_in_context(|lock, ctx| {
        let host = new_host(lock);
        set_globals(lock, ctx, host);
        // A Rust resource and a C++ resource that hold each other, and nothing else holds.
        ctx.eval_raw(
            lock,
            "h.hold(holder); holder.hold(h); globalThis.h = undefined; \
             globalThis.holder = undefined;",
        )
        .unwrap();
        Ok(())
    });
    harness.run_in_context(|lock, _ctx| {
        Harness::request_gc(lock);
        Ok(())
    });
    assert_eq!(HOST_DROPS.with(Cell::get), 1);
    assert_eq!(ffi::test_cpp_holders_destroyed() - destroyed, 1);
}

#[test]
fn held_resources_survive_gc() {
    Harness::new().run_in_context(|lock, ctx| {
        let host = new_host(lock);
        set_globals(lock, ctx, host);
        ctx.eval_raw(
            lock,
            "h.hold(holder); holder.hold(h); globalThis.keep = h; globalThis.h = undefined; \
             globalThis.holder = undefined;",
        )
        .unwrap();
        Harness::request_gc(lock);
        assert_eq!(
            ctx.eval::<String>(
                lock,
                "keep.held().getHeld() === keep && keep.held().describeHeld()"
            )
            .unwrap(),
            "Host(test)"
        );
        Ok(())
    });
}

#[test]
fn heap_snapshot_follows_a_held_cpp_resource() {
    Harness::new().run_in_context(|lock, ctx| {
        let host = new_host(lock);
        set_globals(lock, ctx, host);
        ctx.eval_raw(lock, "h.hold(holder)").unwrap();

        let snapshot = crate::tests::memory_info::Snapshot::take(lock);
        let host = snapshot.find("Host");
        let held = snapshot.target(host, "held");
        assert_eq!(snapshot.nodes[held].name, "workerd / TestCppHolder");
        // The C++ resource has a wrapper, so the snapshot also reaches it through the isolate's
        // list of wrapped objects, and that is the same node.
        assert_eq!(snapshot.find_all("TestCppHolder"), [held]);
        Ok(())
    });
}

#[test]
fn heap_snapshot_follows_a_held_rust_resource() {
    Harness::new().run_in_context(|lock, ctx| {
        let host = new_host(lock);
        set_globals(lock, ctx, host);
        ctx.eval_raw(lock, "holder.hold(h)").unwrap();

        let snapshot = crate::tests::memory_info::Snapshot::take(lock);
        let holder = snapshot.find("TestCppHolder");
        let host = snapshot.find("Host");
        // C++ holds a Rust resource by its wrapper, so the edge is to the wrapper, which leads on
        // to the resource's node.
        let wrapper = snapshot.target(holder, "held");
        // V8 shows the wrapper as one node with the cppgc object it holds.
        assert!(!snapshot.nodes[wrapper].name.starts_with("workerd /"));
        assert!(
            snapshot
                .targets(wrapper, "javascript_to_native")
                .contains(&host)
        );
        Ok(())
    });
}

/// A C++ resource carried by a typed promise is detached from the promise's wrapper when a
/// reaction takes it, as a moved `jsg::Ref` is, so it can go in a Rust resource and be traced
/// there after a collection that the wrapper traced it in.
#[test]
fn cpp_resource_carried_by_a_typed_promise_can_be_kept() {
    Harness::new().run_in_context(|lock, ctx| {
        let host = new_host(lock);
        set_globals(lock, ctx, host.clone(lock));
        let holder = ctx.eval_raw(lock, "holder").unwrap();
        let holder = <jsg_cpp::Ref<ffi::TestCppHolder> as jsg::FromJS>::from_js(lock, holder)?;
        ctx.eval_raw(lock, "globalThis.holder = undefined;")
            .unwrap();
        let (promise, resolver) =
            jsg::Promise::<jsg_cpp::Ref<ffi::TestCppHolder>>::new_with_resolver(lock)?;
        let kept: jsg::Promise<()> = promise.then(lock, host, |lock, host, holder| {
            host.get(lock).hold(lock, holder);
            // Traces the host, and through it the reference, from its new owner.
            Harness::request_gc(lock);
            Ok(())
        })?;
        resolver.resolve(lock, holder)?;
        // Only the opaque wrapper holds the reference now, and the collection makes it weak.
        Harness::request_gc(lock);
        Harness::run_microtasks(lock);
        assert!(kept.try_consume_resolved(lock).is_ok());
        Harness::request_gc(lock);
        assert_eq!(
            ctx.eval::<String>(lock, "h.held().which(greeter)").unwrap(),
            "TestCppGreeter"
        );
        Ok(())
    });
}

/// The message of a panic caught by `catch_unwind`.
fn panic_message(payload: &(dyn std::any::Any + Send)) -> Option<&str> {
    payload
        .downcast_ref::<&str>()
        .copied()
        .or_else(|| payload.downcast_ref::<String>().map(String::as_str))
}

/// Only the lock of the object's isolate guards a `Ref`'s reference count and the object, so
/// every operation on one but dropping panics under another isolate's lock. B runs on a thread of
/// its own, which doesn't hold A's lock, as in production: a harness holds its isolate's lock
/// while it exists.
#[test]
fn ref_used_in_another_isolate_panics() {
    const MESSAGE: &str =
        "attempt to use a jsg::LockGuarded in an isolate other than the one it was created in";
    let a = Harness::new();
    let mut greeters = None;
    a.run_in_context(|lock, _ctx| {
        // SAFETY: the constructor is called with the lock's isolate, in its scope.
        let value = new_cpp(lock, |isolate| unsafe {
            ffi::test_cpp_greeter_new(isolate, "Hello")
        });
        let greeter = <jsg_cpp::Ref<ffi::TestCppGreeter> as jsg::FromJS>::from_js(lock, value)?;
        greeters = Some((greeter.clone(lock), greeter));
        Ok(())
    });
    let (greeter, to_wrap) = greeters.expect("created in A");

    std::thread::spawn(move || {
        Harness::new().run_in_context(|lock, _ctx| {
            let mut panics = |what: &str, f: &mut dyn FnMut(&mut jsg::Lock<'_>)| {
                let payload = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| f(lock)))
                    .expect_err(&format!("{what} in B must panic"));
                assert_eq!(panic_message(&*payload), Some(MESSAGE), "{what}");
            };
            panics("get", &mut |lock| _ = greeter.get(lock));
            panics("as_cpp", &mut |lock| _ = greeter.as_cpp(lock));
            panics("clone", &mut |lock| drop(greeter.clone(lock)));
            let mut to_wrap = Some(to_wrap);
            panics("to_js", &mut |lock| {
                _ = jsg::ToJS::to_js(to_wrap.take().expect("once"), lock);
            });
            Ok(())
        });
        drop(greeter);
    })
    .join()
    .expect("B's thread");
    // A releases the references that B's thread dropped at its next lock.
    a.run_in_context(|_lock, _ctx| Ok(()));
}

/// A `Ref` dropped without its isolate's lock is queued for the next lock, though C++ would
/// destroy an object with no wrapper at once: two such references dropped on two threads would
/// otherwise change the object's reference count at the same time.
#[test]
fn ref_to_unwrapped_object_dropped_without_the_lock_waits_for_it() {
    let a = Harness::new();
    let mut holders = None;
    a.run_in_context(|lock, _ctx| {
        let holder = ffi::TestCppHolder::new_unwrapped(lock)?.expect("a new holder");
        holders = Some((holder.clone(lock), holder));
        Ok(())
    });
    let (first, second) = holders.expect("created in A");
    let destroyed = ffi::test_cpp_holders_destroyed();

    let threads = [
        std::thread::spawn(move || drop(first)),
        std::thread::spawn(move || drop(second)),
    ];
    for thread in threads {
        thread.join().expect("dropping thread");
    }
    assert_eq!(ffi::test_cpp_holders_destroyed(), destroyed);

    a.run_in_context(|_lock, _ctx| Ok(()));
    assert_eq!(ffi::test_cpp_holders_destroyed() - destroyed, 1);
}

#[jsg_macros::jsg_resource]
struct CppHolderHolder {
    held: jsg_cpp::Ref<ffi::TestCppHolder>,
}

#[jsg_macros::jsg_resource]
impl CppHolderHolder {}

/// Gives a global of a new harness a resource holding a `Ref` to a C++ object with no wrapper,
/// which the GC visits. Returns the harness and a clone of the `Ref`.
fn harness_with_held_cpp_holder() -> (Harness, jsg_cpp::Ref<ffi::TestCppHolder>) {
    let harness = Harness::new();
    let mut clone = None;
    harness.run_in_context(|lock, ctx| {
        let held = ffi::TestCppHolder::new_unwrapped(lock)?.expect("a new holder");
        clone = Some(held.clone(lock));
        let holder = jsg::Rc::new(lock, CppHolderHolder { held });
        ctx.set_global(lock, "holder", holder);
        Harness::request_gc(lock);
        Ok(())
    });
    (harness, clone.expect("set in the context"))
}

/// Teardown drops the resource under the lock, and so the `Ref` it holds, and destroys the C++
/// object then, before the isolate is disposed, as C++ JSG destroys the objects it holds.
#[test]
fn ref_that_teardown_drops_destroys_its_object_before_the_isolate_is_disposed() {
    let (harness, clone) = harness_with_held_cpp_holder();
    drop(clone);
    let destroyed = ffi::test_cpp_holders_destroyed_on_this_thread();
    let in_an_isolate = ffi::test_cpp_holders_destroyed_on_this_thread_in_an_isolate();
    drop(harness);
    assert_eq!(
        ffi::test_cpp_holders_destroyed_on_this_thread() - destroyed,
        1
    );
    assert_eq!(
        ffi::test_cpp_holders_destroyed_on_this_thread_in_an_isolate() - in_an_isolate,
        1
    );
}

#[jsg_macros::jsg_resource]
struct OuterHolder {
    inner: jsg::Rc<CppHolderHolder>,
}

#[jsg_macros::jsg_resource]
impl OuterHolder {}

/// The same holds for a `Ref` that teardown reaches through a `jsg::Rc`: dropping the outer
/// resource releases the inner one under the lock, which drops the `Ref`.
#[test]
fn nested_ref_that_teardown_drops_destroys_its_object_before_the_isolate_is_disposed() {
    let harness = Harness::new();
    harness.run_in_context(|lock, ctx| {
        let held = ffi::TestCppHolder::new_unwrapped(lock)?.expect("a new holder");
        let inner = jsg::Rc::new(lock, CppHolderHolder { held });
        let outer = jsg::Rc::new(lock, OuterHolder { inner });
        ctx.set_global(lock, "outer", outer);
        Harness::request_gc(lock);
        Ok(())
    });
    let in_an_isolate = ffi::test_cpp_holders_destroyed_on_this_thread_in_an_isolate();
    drop(harness);
    assert_eq!(
        ffi::test_cpp_holders_destroyed_on_this_thread_in_an_isolate() - in_an_isolate,
        1
    );
}

/// A `Ref` kept past teardown destroys its object once dropped, though the isolate is gone.
#[test]
fn ref_kept_past_teardown_destroys_its_object() {
    let (harness, kept) = harness_with_held_cpp_holder();
    drop(harness);
    let destroyed = ffi::test_cpp_holders_destroyed_on_this_thread();
    drop(kept);
    assert_eq!(
        ffi::test_cpp_holders_destroyed_on_this_thread() - destroyed,
        1
    );
}

#[jsg_macros::jsg_resource]
struct GreeterHolder {
    greeter: jsg::Cell<Option<jsg_cpp::Ref<ffi::TestCppGreeter>>>,
}

#[jsg_macros::jsg_resource]
impl GreeterHolder {}

/// Detaching a `Ref` changes its reference count, which only its own isolate's lock guards, so
/// taking one of another isolate out of a `jsg::Cell` panics. B runs on a thread of its own, which
/// doesn't hold A's lock, as in production: a harness holds its isolate's lock while it exists.
#[test]
fn ref_of_another_isolate_detached_panics() {
    let a = Harness::new();
    let mut greeter = None;
    a.run_in_context(|lock, _ctx| {
        // SAFETY: the constructor is called with the lock's isolate, in its scope.
        let value = new_cpp(lock, |isolate| unsafe {
            ffi::test_cpp_greeter_new(isolate, "Hello")
        });
        greeter = Some(<jsg_cpp::Ref<ffi::TestCppGreeter> as jsg::FromJS>::from_js(
            lock, value,
        )?);
        Ok(())
    });

    std::thread::spawn(move || {
        Harness::new().run_in_context(|lock, _ctx| {
            let holder = jsg::Rc::new(
                lock,
                GreeterHolder {
                    greeter: jsg::Cell::new(greeter.take()),
                },
            );
            let payload = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                drop(holder.get(lock).greeter.take(lock));
            }))
            .expect_err("detaching A's Ref in B must panic");
            assert_eq!(
                panic_message(&*payload),
                Some(
                    "attempt to use a jsg::LockGuarded in an isolate other than the one it was \
                     created in"
                )
            );
            Ok(())
        });
    })
    .join()
    .expect("B's thread");
    // A releases its object, whose drop in B C++ deferred, at its next lock.
    a.run_in_context(|_lock, _ctx| Ok(()));
}
