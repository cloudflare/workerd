// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! `Local<Value>` converts like C++ JSG's `v8::Local<v8::Value>`: any value passes through
//! unchanged in both directions.

use std::cell::Cell;

use jsg::FromJS;
use jsg::ToJS;
use jsg::v8;
use jsg_macros::jsg_method;
use jsg_macros::jsg_resource;

#[jsg_resource]
struct Values {
    stored: jsg::RefCell<Option<v8::TracedGlobal<v8::Value>>>,
}

#[jsg_resource]
impl Values {
    #[jsg_method]
    pub fn identity<'s>(&self, value: v8::Local<'s, v8::Value>) -> v8::Local<'s, v8::Value> {
        value
    }

    #[jsg_method]
    pub fn optional<'s>(&self, value: Option<v8::Local<'s, v8::Value>>) -> String {
        value.map_or_else(|| "none".to_owned(), |_| "some".to_owned())
    }

    #[jsg_method]
    pub fn store<'s>(&self, lock: &mut jsg::Lock<'s>, value: v8::Local<'s, v8::Value>) {
        let value = value.to_traced_global(lock);
        *self.stored.borrow_mut(lock) = Some(value);
    }

    #[jsg_method]
    pub fn load<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
    ) -> Result<v8::Local<'s, v8::Value>, jsg::Error> {
        self.stored
            .borrow()
            .as_ref()
            .map(|global| global.as_local(lock))
            .ok_or_else(|| jsg::Error::new_error("nothing stored"))
    }
}

fn install(lock: &mut jsg::Lock<'_>, ctx: &crate::EvalContext<'_>) {
    let values = jsg::Rc::new(
        lock,
        Values {
            stored: jsg::RefCell::new(None),
        },
    )
    .to_js(lock)
    .unwrap();
    ctx.set_global(lock, "values", values);
}

#[test]
fn conversions_return_the_same_handle() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        let object = ctx.eval_raw(lock, "({})").unwrap();
        assert_eq!(
            v8::Local::<v8::Value>::from_js(lock, object).unwrap(),
            object
        );
        assert_eq!(object.to_js(lock)?, object);
        Ok(())
    });
}

#[test]
fn method_passes_any_value_through() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        install(lock, ctx);
        let code = "
            const object = {};
            const fn = () => {};
            const sym = Symbol('s');
            [object, fn, sym, 1, 'str', null, undefined, 10n, true]
                .every((v) => Object.is(values.identity(v), v))
        ";
        assert!(ctx.eval::<bool>(lock, code).unwrap());
        Ok(())
    });
}

#[test]
fn method_does_not_coerce() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        install(lock, ctx);
        let code = "
            const hostile = {
                toString() { throw new Error('toString'); },
                valueOf() { throw new Error('valueOf'); },
                [Symbol.toPrimitive]() { throw new Error('toPrimitive'); },
            };
            values.identity(hostile) === hostile
        ";
        assert!(ctx.eval::<bool>(lock, code).unwrap());
        Ok(())
    });
}

#[test]
fn missing_argument_matches_cpp_jsg() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        install(lock, ctx);
        let code = "try { values.identity(); 'ok' } catch (e) { `${e.name}: ${e.message}` }";
        assert_eq!(
            ctx.eval::<String>(lock, code).unwrap(),
            "TypeError: Failed to execute 'identity' on 'Values': parameter 1 is not of type \
             'Value'."
        );
        Ok(())
    });
}

#[test]
fn option_reads_undefined_as_none() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        install(lock, ctx);
        let code = "[values.optional(), values.optional(undefined), values.optional(null), \
                    values.optional(0)].join()";
        assert_eq!(
            ctx.eval::<String>(lock, code).unwrap(),
            "none,none,some,some"
        );
        Ok(())
    });
}

#[test]
fn stored_value_round_trips_through_traced_global() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        install(lock, ctx);
        let code = "
            const stored = { key: 1 };
            values.store(stored);
            values.load() === stored
        ";
        assert!(ctx.eval::<bool>(lock, code).unwrap());
        Ok(())
    });
}

#[test]
fn to_detail_string_describes_a_value_without_running_javascript() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        let cases = [
            ("new TypeError('bad')", "TypeError: bad"),
            ("'text'", "text"),
            ("42", "42"),
            ("undefined", "undefined"),
            (
                "({ toString() { throw new Error('ran'); } })",
                "[object Object]",
            ),
        ];
        for (code, expected) in cases {
            let value = ctx.eval_raw(lock, code).unwrap();
            assert_eq!(value.to_detail_string(lock)?, expected, "{code}");
        }
        Ok(())
    });
}

/// V8's `DOMException`, whose `name` and `message` are accessors, is described by the name and
/// message it was created with, without calling accessors that shadow them.
#[test]
fn to_detail_string_describes_a_dom_exception_by_its_name_and_message() {
    let _autogates = crate::set_autogates(&["v8-dom-exception"]);
    crate::Harness::new().run_in_context(|lock, ctx| {
        let cases = [
            ("new DOMException('boom', 'AbortError')", "AbortError: boom"),
            ("new DOMException('', 'AbortError')", "AbortError"),
            ("new DOMException('boom', '')", "boom"),
            (
                "Object.defineProperty(new DOMException('boom', 'AbortError'), 'name', \
                 { get() { throw new Error('ran'); } })",
                "AbortError: boom",
            ),
        ];
        for (code, expected) in cases {
            let value = ctx.eval_raw(lock, code).unwrap();
            assert_eq!(value.to_detail_string(lock)?, expected, "{code}");
        }
        Ok(())
    });
}

#[test]
fn to_object_wraps_primitives_and_rejects_null_and_undefined() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        let object = ctx.eval_raw(lock, "({ a: 1 })").unwrap();
        let converted: v8::Local<'_, v8::Value> = object.to_object(lock).unwrap().into();
        assert_eq!(converted, object);

        let string = ctx.eval_raw(lock, "'abc'").unwrap();
        let wrapped = string.to_object(lock).unwrap();
        let length = wrapped.get(lock, "length").unwrap();
        assert_eq!(u32::from_js(lock, length).unwrap(), 3);

        for code in ["null", "undefined"] {
            let value = ctx.eval_raw(lock, code).unwrap();
            let caught = lock
                .try_catch(|lock| value.to_object(lock))
                .unwrap()
                .unwrap_err();
            let message = String::from_js(lock, caught).unwrap();
            assert!(message.starts_with("TypeError"), "{code}: {message}");
        }
        Ok(())
    });
}

#[test]
fn property_names_with_prototypes_include_inherited_and_skip_indices_and_symbols() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        let value = ctx
            .eval_raw(
                lock,
                "class Base { inherited() {} }
                 const o = Object.assign(new Base(), { own: 1, 0: 'index', [Symbol('s')]: 2 });
                 Object.defineProperty(o, 'hidden', { value: 3, enumerable: false });
                 o",
            )
            .unwrap();
        let object = v8::Local::<v8::Object>::try_from(value).unwrap();
        let names: Vec<String> = object
            .property_names_with_prototypes(lock)
            .unwrap()
            .into_iter()
            .map(|name| String::from_js(lock, name.into()).unwrap())
            .collect();
        for expected in [
            "own",
            "hidden",
            "inherited",
            "constructor",
            "hasOwnProperty",
        ] {
            assert!(
                names.iter().any(|name| name == expected),
                "{expected}: {names:?}"
            );
        }
        assert!(!names.iter().any(|name| name == "0"), "{names:?}");
        assert_eq!(
            names.iter().filter(|name| *name == "constructor").count(),
            1,
            "{names:?}"
        );
        Ok(())
    });
}

fn own_non_index_names<'s>(
    lock: &mut jsg::Lock<'s>,
    value: v8::Local<'s, v8::Value>,
) -> Vec<String> {
    v8::Local::<v8::Object>::try_from(value)
        .unwrap()
        .own_non_index_property_names(lock)
        .unwrap()
        .into_iter()
        .map(|name| String::from_js(lock, name.into()).unwrap())
        .collect()
}

#[test]
fn own_non_index_property_names_include_non_enumerable_and_skip_indices_symbols_and_inherited() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        let object = ctx
            .eval_raw(
                lock,
                "class Base { inherited() {} }
                 const o = Object.assign(new Base(), { own: 1, 0: 'index', [Symbol('s')]: 2 });
                 Object.defineProperty(o, 'hidden', { value: 3, enumerable: false });
                 o",
            )
            .unwrap();
        assert_eq!(own_non_index_names(lock, object), ["own", "hidden"]);
        let array = ctx.eval_raw(lock, "['a', 'b']").unwrap();
        assert_eq!(own_non_index_names(lock, array), ["length"]);
        // Unlike `keys()`, the listing does not ask a Proxy whether a name is enumerable.
        let proxy = ctx
            .eval_raw(
                lock,
                "new Proxy({ a: 1 }, { getOwnPropertyDescriptor() { throw new Error('ran'); } })",
            )
            .unwrap();
        assert_eq!(own_non_index_names(lock, proxy), ["a"]);
        Ok(())
    });
}

/// What a Proxy `ownKeys` trap throws stays pending, and reaches the `try_catch` unchanged.
#[test]
fn own_non_index_property_names_leave_what_an_own_keys_trap_throws_pending() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        let value = ctx
            .eval_raw(
                lock,
                "new Proxy({}, { ownKeys() { throw new RangeError('ownKeys'); } })",
            )
            .unwrap();
        let object = v8::Local::<v8::Object>::try_from(value).unwrap();
        let caught = lock
            .try_catch(|lock| {
                let err = object
                    .own_non_index_property_names(lock)
                    .expect_err("listed names");
                assert!(err.is_pending(), "not pending: {err}");
                Err::<(), _>(err)
            })
            .expect("execution should not be terminating")
            .expect_err("should have caught an exception");
        assert_eq!(
            String::from_js(lock, caught).unwrap(),
            "RangeError: ownKeys"
        );
        Ok(())
    });
}

/// While an exception is pending, listing names and converting to an object do nothing and return
/// a pending error, and the exception reaches the `try_catch` unchanged.
#[test]
fn property_names_and_to_object_do_nothing_while_an_exception_is_pending() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        let value = ctx.eval_raw(lock, "({ own: 1 })").unwrap();
        let object = v8::Local::<v8::Object>::try_from(value).unwrap();
        let caught = lock
            .try_catch(|lock| {
                lock.throw_error("already pending");
                let err = object
                    .property_names_with_prototypes(lock)
                    .expect_err("listed names");
                assert!(err.is_pending(), "not pending: {err}");
                let err = object
                    .own_non_index_property_names(lock)
                    .expect_err("listed own names");
                assert!(err.is_pending(), "not pending: {err}");
                let err = value.to_object(lock).expect_err("converted to an object");
                assert!(err.is_pending(), "not pending: {err}");
                Err::<(), _>(err)
            })
            .expect("execution should not be terminating")
            .expect_err("should have caught an exception");
        assert_eq!(
            String::from_js(lock, caught).unwrap(),
            "Error: already pending"
        );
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
    /// Is terminated, then lists `object`'s names and converts it to an object, which must do
    /// nothing and leave the termination pending.
    #[jsg_method]
    fn inspect_while_terminating<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        object: v8::Local<'s, v8::Value>,
    ) -> Result<(), jsg::Error> {
        let names_of: v8::Local<'s, v8::Object> = object.try_into().unwrap();
        crate::Harness::terminate_and_deliver(lock);
        let names = names_of
            .property_names_with_prototypes(lock)
            .expect_err("listed names while terminating");
        let own_names = names_of
            .own_non_index_property_names(lock)
            .expect_err("listed own names while terminating");
        let err = object
            .to_object(lock)
            .expect_err("converted to an object while terminating");
        self.saw_pending.set(
            names.is_pending()
                && own_names.is_pending()
                && err.is_pending()
                && lock.is_execution_terminating(),
        );
        Err(err)
    }
}

/// While execution is terminating, listing names and converting to an object do nothing and
/// return a pending error, and returning it keeps the termination: JavaScript cannot catch it or
/// run on, and no Proxy trap runs.
#[test]
fn property_names_and_to_object_do_nothing_while_execution_is_terminating() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        let terminator = jsg::Rc::new(
            lock,
            Terminator {
                saw_pending: Cell::new(false),
            },
        );
        ctx.set_global(lock, "terminator", terminator.clone(lock));
        let result = ctx.eval_raw(
            lock,
            "globalThis.trapped = false; globalThis.caught = false; globalThis.after = false;
             const proxy = new Proxy({}, { ownKeys() { globalThis.trapped = true; return []; } });
             try { terminator.inspectWhileTerminating(proxy); }
             catch (e) { globalThis.caught = true; }
             globalThis.after = true;",
        );
        assert!(result.is_err(), "the script was not terminated");
        assert!(terminator.get(lock).saw_pending.get());
        assert!(!ctx.eval::<bool>(lock, "globalThis.trapped").unwrap());
        assert!(!ctx.eval::<bool>(lock, "globalThis.caught").unwrap());
        assert!(!ctx.eval::<bool>(lock, "globalThis.after").unwrap());
        Ok(())
    });
}
