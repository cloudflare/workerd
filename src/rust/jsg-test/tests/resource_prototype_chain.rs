// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Tests that a resource argument accepts an object that inherits from a wrapper of the
//! resource, as C++ JSG's unwrapping does with V8's `FindInstanceInPrototypeChain()`, and
//! rejects anything else, a `Proxy` too.

use jsg::ExceptionType;
use jsg_macros::jsg_constructor;
use jsg_macros::jsg_method;
use jsg_macros::jsg_resource;

#[jsg_resource]
struct Token {
    label: String,
}

#[jsg_resource]
impl Token {
    #[jsg_constructor]
    fn constructor(label: String) -> Self {
        Self { label }
    }
}

/// A resource of another type, which is not a `Token`.
#[jsg_resource]
struct Other;

#[jsg_resource]
impl Other {
    #[jsg_constructor]
    fn constructor() -> Self {
        Self
    }
}

/// Takes `Token` arguments.
#[jsg_resource]
struct Desk;

#[jsg_resource]
impl Desk {
    #[jsg_constructor]
    fn constructor() -> Self {
        Self
    }

    #[jsg_method]
    fn label_of(&self, lock: &mut jsg::Lock<'_>, token: jsg::Rc<Token>) -> String {
        token.get(lock).label.clone()
    }

    /// Whether `token` is the resource of `wrapper`, so that JavaScript can check which resource
    /// an argument resolved to.
    #[jsg_method]
    fn same(&self, token: jsg::Rc<Token>, wrapper: jsg::Rc<Token>) -> bool {
        token == wrapper
    }
}

/// Sets the globals `Token`, `Other`, `desk` and `token`, a `Token` labelled "t".
fn install(lock: &mut jsg::Lock<'_>, ctx: &crate::EvalContext<'_>) {
    let token = jsg::resource::function_template_of::<Token>(lock).unwrap();
    ctx.set_global(lock, "Token", token);
    let other = jsg::resource::function_template_of::<Other>(lock).unwrap();
    ctx.set_global(lock, "Other", other);
    let desk = jsg::resource::function_template_of::<Desk>(lock).unwrap();
    ctx.set_global(lock, "Desk", desk);
    ctx.eval_raw(
        lock,
        "globalThis.desk = new Desk(); globalThis.token = new Token('t'); undefined",
    )
    .expect("should evaluate");
}

#[test]
fn argument_accepts_an_object_inheriting_from_a_wrapper() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        install(lock, ctx);
        for (argument, label) in [
            ("token", "t"),
            ("Object.create(token)", "t"),
            ("Object.create(Object.create(token))", "t"),
            ("Object.create(token, { label: { value: 'own' } })", "t"),
            ("new (class extends Token {})('sub')", "sub"),
            ("Object.create(new (class extends Token {})('sub'))", "sub"),
            // The walk passes the wrapper of a resource of another type.
            ("Object.setPrototypeOf(new Other(), token)", "t"),
        ] {
            let code = format!("desk.labelOf({argument})");
            assert_eq!(ctx.eval::<String>(lock, &code).unwrap(), label, "{code}");
        }
        // The argument is the resource the object inherits from.
        assert!(
            ctx.eval::<bool>(lock, "desk.same(Object.create(token), token)")
                .unwrap()
        );
        Ok(())
    });
}

/// Code that tries `call(value)` on a `Proxy` of `target` and on an object inheriting from one,
/// and evaluates to the exception names and the number of `getPrototypeOf` trap calls, joined
/// with commas. The trap returns `target`, so a search that ran it would find the wrapper.
pub fn proxy_trap_probe(call: &str, target: &str) -> String {
    format!(
        "(() => {{
            let calls = 0;
            const handler = {{ getPrototypeOf() {{ calls++; return {target}; }} }};
            const names = [new Proxy({target}, handler), Object.create(new Proxy({target}, handler))]
                .map((value) => {{
                    try {{ {call}(value); return 'accepted'; }} catch (e) {{ return e.name; }}
                }});
            return [...names, calls].join();
        }})()"
    )
}

/// The prototype-chain search reads `[[Prototype]]` directly and stops at a `Proxy`, so no
/// `getPrototypeOf` trap runs, whether the `Proxy` is the argument or further up its chain.
#[test]
fn argument_search_runs_no_get_prototype_of_trap() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        install(lock, ctx);
        let code = proxy_trap_probe("desk.labelOf", "token");
        assert_eq!(
            ctx.eval::<String>(lock, &code).unwrap(),
            "TypeError,TypeError,0"
        );
        Ok(())
    });
}

#[test]
fn argument_rejects_anything_else() {
    crate::Harness::new().run_in_context(|lock, ctx| {
        install(lock, ctx);
        for argument in [
            "({})",
            "Object.create(null)",
            "new Proxy(token, {})",
            "Object.create(new Proxy(token, {}))",
            "new Proxy({}, { getPrototypeOf: () => token })",
            "new Other()",
            "Object.create(new Other())",
            "Token.prototype",
            "1",
            "undefined",
        ] {
            let code = format!("desk.labelOf({argument})");
            let err = ctx
                .eval::<String>(lock, &code)
                .unwrap_err()
                .unwrap_jsg_err(lock);
            assert_eq!(err.name, ExceptionType::TypeError, "{code}");
        }
        Ok(())
    });
}
