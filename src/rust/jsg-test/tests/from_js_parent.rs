// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Tests for `FromJS::try_from_js_in`: which object a conversion gets as the parent of its value,
//! as C++ JSG passes `parentObject` to `tryUnwrap()`.

use jsg::Error;
use jsg::FromJS;
use jsg::LenientOption;
use jsg::NullOrUndefined;
use jsg::Nullable;
use jsg::v8;
use jsg_macros::jsg_struct;
use jsg_macros::jsg_traced;

/// Converts from any value, and records the `tag` property of the parent it was converted with,
/// or `None` if it had none.
#[jsg_traced]
#[derive(Debug, PartialEq)]
struct ParentTag(Option<String>);

impl jsg::Type for ParentTag {
    fn class_name() -> &'static str {
        "ParentTag"
    }
}

impl jsg::TypeInfo for ParentTag {
    fn describe(_cx: &mut jsg::rtti::Context) -> jsg::rtti::Type {
        jsg::rtti::Type::Unknown
    }
}

impl<'s> jsg::ToJS<'s> for ParentTag {
    fn to_js(self, lock: &mut jsg::Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error> {
        Ok(lock.undefined())
    }
}

impl<'s> FromJS<'s> for ParentTag {
    type ResultType = Self;

    fn from_js(lock: &mut jsg::Lock<'s>, value: v8::Local<'s, v8::Value>) -> Result<Self, Error> {
        Ok(Self::try_from_js_in(lock, value, None)?.expect("a ParentTag converts from anything"))
    }

    fn try_from_js_in(
        lock: &mut jsg::Lock<'s>,
        _value: v8::Local<'s, v8::Value>,
        parent: Option<v8::Local<'s, v8::Object>>,
    ) -> Result<Option<Self>, Error> {
        let Some(parent) = parent else {
            return Ok(Some(Self(None)));
        };
        let tag = parent.get(lock, "tag")?;
        Ok(Some(Self(Some(String::from_js(lock, tag)?))))
    }
}

fn tag(tag: &str) -> ParentTag {
    ParentTag(Some(tag.to_owned()))
}

#[jsg_struct]
#[derive(Debug, PartialEq)]
struct Inner {
    pub probe: ParentTag,
}

#[jsg_struct]
#[derive(Debug, PartialEq)]
struct Wrappers {
    pub plain: ParentTag,
    pub option: Option<ParentTag>,
    pub lenient: LenientOption<ParentTag>,
    pub nullable: Nullable<ParentTag>,
    pub null_or_undefined: NullOrUndefined<ParentTag>,
}

#[jsg_struct]
#[derive(Debug, PartialEq)]
struct Containers {
    pub inner: Inner,
    pub dict: jsg::Dict<ParentTag>,
    pub array: Vec<ParentTag>,
}

fn convert<'s, T: FromJS<'s>>(
    lock: &mut jsg::Lock<'s>,
    ctx: &crate::EvalContext<'_>,
    code: &str,
) -> T::ResultType {
    let value = ctx.eval_raw(lock, code).expect("code should evaluate");
    T::from_js(lock, value).expect("value should convert")
}

/// A struct passes its object to each field's conversion, and the optional wrappers pass it on.
#[test]
fn struct_fields_get_the_struct_object() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let wrappers = convert::<Wrappers>(
            lock,
            ctx,
            "({ tag: 'outer', plain: 1, option: 1, lenient: 1, nullable: 1, \
               null_or_undefined: 1 })",
        );
        assert_eq!(wrappers.plain, tag("outer"));
        assert_eq!(wrappers.option, Some(tag("outer")));
        assert_eq!(wrappers.lenient, LenientOption(Some(tag("outer"))));
        assert_eq!(wrappers.nullable, Nullable::Some(tag("outer")));
        assert_eq!(
            wrappers.null_or_undefined,
            NullOrUndefined::Some(tag("outer"))
        );
        Ok(())
    });
}

/// A nested struct's fields get the nested object, a dictionary's values get the dictionary, and
/// an array's elements get no parent, as in C++ JSG.
#[test]
fn containers_pass_their_own_object_or_none() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let containers = convert::<Containers>(
            lock,
            ctx,
            "({ tag: 'outer', inner: { tag: 'inner', probe: 1 }, dict: { tag: 'dict', a: 1 }, \
               array: [1] })",
        );
        assert_eq!(containers.inner.probe, tag("inner"));
        let dict: Vec<_> = containers.dict.into_iter().collect();
        assert_eq!(
            dict,
            [
                ("tag".to_owned(), tag("dict")),
                ("a".to_owned(), tag("dict")),
            ]
        );
        assert_eq!(containers.array, [ParentTag(None)]);
        Ok(())
    });
}

/// A promise passes the parent on to a value that isn't a promise, which it converts at once,
/// and converts a promise's resolution with none, as C++ JSG's `PromiseWrapper` does.
#[test]
fn promise_passes_the_parent_to_a_value_only() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let dict = convert::<jsg::Dict<jsg::Promise<'_, ParentTag>>>(
            lock,
            ctx,
            "Object.assign(Object.create({ tag: 'dict' }), { now: 1, later: Promise.resolve(1) })",
        );
        crate::Harness::run_microtasks(lock);
        let mut tags = Vec::new();
        for (name, promise) in dict {
            let Ok(probe) = promise.try_consume_resolved(lock) else {
                panic!("{name} should be resolved");
            };
            tags.push((name, probe));
        }
        assert_eq!(
            tags,
            [
                ("now".to_owned(), tag("dict")),
                ("later".to_owned(), ParentTag(None)),
            ]
        );
        Ok(())
    });
}

/// A value converted on its own, such as a method argument, has no parent.
#[test]
fn top_level_value_has_no_parent() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        assert_eq!(convert::<ParentTag>(lock, ctx, "1"), ParentTag(None));
        assert_eq!(
            convert::<Option<ParentTag>>(lock, ctx, "1"),
            Some(ParentTag(None))
        );
        Ok(())
    });
}
