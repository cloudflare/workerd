// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use jsg::Error;
use jsg::ExceptionType;
use jsg::FromJS;
use jsg::ToJS;
use jsg::v8;
use jsg_macros::jsg_struct;
use jsg_macros::jsg_traced;

#[jsg_struct]
struct TestStruct {
    pub str: String,
}

#[jsg_struct]
struct MultiPropertyStruct {
    pub name: String,
    pub age: u32,
    pub active: String,
}

/// Has a field with the name of the local that holds the struct's shape in generated code.
#[jsg_struct]
struct ShapeFieldStruct {
    pub shape: String,
    pub other: u32,
}

/// Has a field named by a raw identifier, as a property named `type` must be.
#[jsg_struct]
#[derive(Debug, PartialEq)]
struct RawFieldStruct {
    pub r#type: Option<String>,
}

/// Has fields named like the parameters and locals of the generated `try_from_js` (`lock`,
/// `value`, `prop`, `obj`), which shadow none of them.
#[jsg_struct]
#[derive(Debug, PartialEq)]
struct GeneratedNamesFieldStruct {
    pub lock: Option<u32>,
    pub value: Option<u32>,
    pub prop: Option<u32>,
    pub obj: Option<u32>,
}

/// Names its properties in camelCase: `content_type` is `contentType`, `r#type` is `type`, and
/// `cache_ttl`'s `#[jsg(name = "...")]` names its property `cacheTTL`, which conversion can't make.
#[jsg_struct(rename_all = "camelCase")]
#[derive(Debug, PartialEq)]
struct CamelCaseStruct {
    pub content_type: Option<String>,
    pub delay_seconds: Option<u32>,
    pub r#type: Option<String>,
    #[jsg(name = "cacheTTL")]
    pub cache_ttl: Option<u32>,
}

/// Has a camelCase-named field that only an object converts to.
#[jsg_struct(rename_all = "camelCase")]
struct CamelCaseObjectStruct {
    pub target_object: v8::TracedGlobal<v8::Object>,
}

/// Without `rename_all`, a field's `#[jsg(name = "...")]` still names its property, and the
/// others keep their names as written.
#[jsg_struct]
#[derive(Debug, PartialEq)]
struct ExplicitNameStruct {
    #[jsg(name = "$id")]
    pub id: Option<u32>,
    pub snake_name: Option<u32>,
}

#[jsg_struct]
struct NestedStruct {
    pub inner: String,
}

/// Every field is optional, as C++ `jsg::LenientOptional<T>` fields of a `JSG_STRUCT` are.
#[jsg_struct]
#[derive(Debug, PartialEq)]
struct LenientStruct {
    pub label: jsg::LenientOption<jsg::NonCoercible<String>>,
    pub count: jsg::LenientOption<u32>,
}

/// Field types shaped like those of C++ `R2ListOptions::include` and an Analytics Engine data
/// point's `indexes`.
#[jsg_struct]
#[derive(Debug, PartialEq)]
struct SequenceOfWrappersStruct {
    pub include: Option<Vec<jsg::NonCoercible<String>>>,
    pub indexes: Option<Vec<jsg::Nullable<String>>>,
}

#[jsg_struct]
#[derive(Debug, PartialEq)]
struct OptionalStruct {
    pub label: Option<String>,
    pub count: Option<u32>,
}

type AliasedLenient = jsg::LenientOption<String>;
type AliasedOption = Option<u32>;
type AliasedNullOrUndefined = jsg::NullOrUndefined<String>;
type AliasedRequired = u32;

/// Optional fields declared through type aliases, which are optional because their types'
/// conversions say so, not because of how the types are spelled.
#[jsg_struct]
#[derive(Debug, PartialEq)]
struct AliasedOptionalStruct {
    pub label: AliasedLenient,
    pub count: AliasedOption,
    pub note: AliasedNullOrUndefined,
}

#[jsg_struct]
#[derive(Debug)]
struct AliasedRequiredStruct {
    pub count: AliasedRequired,
    pub label: AliasedOption,
}

#[jsg_struct]
#[derive(Debug)]
struct RequiredStruct {
    pub count: u32,
}

/// A field type whose conversion to JavaScript fails.
#[jsg_traced]
struct Unconvertible;

impl<'s> ToJS<'s> for Unconvertible {
    fn to_js(self, _lock: &mut jsg::Lock<'s>) -> Result<v8::Local<'s, v8::Value>, Error> {
        Err(Error::new_type_error("field does not convert"))
    }
}

impl jsg::TypeInfo for Unconvertible {
    fn describe(_cx: &mut jsg::rtti::Context) -> jsg::rtti::Type {
        jsg::rtti::Type::Unknown
    }
}

impl<'s> jsg::FromJS<'s> for Unconvertible {
    type ResultType = Self;

    fn from_js(
        _lock: &mut jsg::Lock<'s>,
        _value: v8::Local<'s, v8::Value>,
    ) -> Result<Self::ResultType, Error> {
        Ok(Self)
    }
}

#[jsg_struct]
struct BytesStruct {
    pub bytes: Vec<u8>,
}

#[jsg_struct]
struct FailingFieldStruct {
    pub name: String,
    pub bad: Unconvertible,
}

#[jsg_struct]
struct FailingNullishFieldStruct {
    pub bad: jsg::NullOrUndefined<Unconvertible>,
}

/// A struct with fields that hold JavaScript values, as C++ `jsg::JsRef<T>` fields do.
#[jsg_struct]
struct JsValueStruct {
    pub value: v8::TracedGlobal<v8::Value>,
    pub object: Option<v8::TracedGlobal<v8::Object>>,
}

#[test]
fn objects_can_be_wrapped_and_unwrapped() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, _ctx| {
        let instance = TestStruct {
            str: "test".to_owned(),
        };
        let wrapped = instance.to_js(lock)?;
        let obj: v8::Local<'_, v8::Object> = wrapped.try_into().unwrap();
        assert!(obj.has(lock, "str").unwrap());
        let str_value = obj.get(lock, "str");
        assert!(str_value.unwrap().is_string());
        assert!(!obj.has(lock, "test").unwrap());
        let value = "value".to_js(lock)?;
        assert!(value.is_string());
        obj.set(lock, "test", value)?;
        assert!(obj.has(lock, "test").unwrap());
        Ok(())
    });
}

#[test]
fn struct_with_multiple_properties() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, _ctx| {
        let instance = MultiPropertyStruct {
            name: "Alice".to_owned(),
            age: 30,
            active: "true".to_owned(),
        };
        let wrapped = instance.to_js(lock)?;
        let obj: v8::Local<'_, v8::Object> = wrapped.try_into().unwrap();

        assert!(obj.has(lock, "name").unwrap());
        assert!(obj.has(lock, "age").unwrap());
        assert!(obj.has(lock, "active").unwrap());

        let name_value = obj.get(lock, "name");
        assert!(name_value.is_ok());
        assert!(name_value.unwrap().is_string());

        let age_value = obj.get(lock, "age");
        assert!(age_value.is_ok());
        assert!(age_value.unwrap().is_number());

        let active_value = obj.get(lock, "active");
        assert!(active_value.is_ok());
        assert!(active_value.unwrap().is_string());
        Ok(())
    });
}

/// A raw identifier names the property without its `r#`, in both directions.
#[test]
fn raw_field_identifier_is_the_property_without_its_prefix() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        assert_eq!(
            convert::<RawFieldStruct>(lock, ctx, "({ type: 'json' })")?,
            RawFieldStruct {
                r#type: Some("json".to_owned()),
            }
        );
        let wrapped = RawFieldStruct {
            r#type: Some("text".to_owned()),
        }
        .to_js(lock)?;
        let obj: v8::Local<'_, v8::Object> = wrapped.try_into().unwrap();
        assert!(obj.has(lock, "type").unwrap());
        assert!(!obj.has(lock, "r#type").unwrap());
        Ok(())
    });

    // RTTI, and so TypeScript, names the member as JavaScript sees it.
    assert_eq!(rtti_member_names::<RawFieldStruct>(), ["type"]);
}

/// Fields named like the parameters and locals of the generated code convert in both directions,
/// from an object and from undefined.
#[test]
fn fields_named_like_generated_locals_convert() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        assert_eq!(
            convert::<GeneratedNamesFieldStruct>(
                lock,
                ctx,
                "({ lock: 1, value: 2, prop: 3, obj: 4 })"
            )?,
            GeneratedNamesFieldStruct {
                lock: Some(1),
                value: Some(2),
                prop: Some(3),
                obj: Some(4),
            }
        );
        assert_eq!(
            convert::<GeneratedNamesFieldStruct>(lock, ctx, "undefined")?,
            GeneratedNamesFieldStruct {
                lock: None,
                value: None,
                prop: None,
                obj: None,
            }
        );
        let wrapped = GeneratedNamesFieldStruct {
            lock: Some(5),
            value: None,
            prop: Some(6),
            obj: None,
        }
        .to_js(lock)?;
        let obj: v8::Local<'_, v8::Object> = wrapped.try_into().unwrap();
        assert!(obj.has(lock, "lock").unwrap());
        assert!(obj.has(lock, "prop").unwrap());
        Ok(())
    });
}

/// The names RTTI, and so TypeScript, gives `T`'s members, in order.
fn rtti_member_names<T: jsg::TypeInfo>() -> Vec<String> {
    let mut cx = jsg::rtti::Context::default();
    T::describe(&mut cx);
    let bytes = cx.encode("test");
    let message =
        capnp::serialize::read_message(&mut bytes.as_slice(), capnp::message::ReaderOptions::new())
            .unwrap();
    let root = message
        .get_root::<rtti_capnp::structure_groups::Reader>()
        .unwrap();
    let structures = root.get_groups().unwrap().get(0).get_structures().unwrap();
    let members = structures.get(0).get_members().unwrap();
    members
        .iter()
        .map(|member| {
            let rtti_capnp::member::Property(property) = member.which().unwrap() else {
                panic!("expected a property");
            };
            property
                .unwrap()
                .get_name()
                .unwrap()
                .to_str()
                .unwrap()
                .to_owned()
        })
        .collect()
}

/// Under `rename_all = "camelCase"`, a struct converts from and to the camelCase properties, with
/// and without `fast_jsg_struct`, and never reads or writes the `snake_case` names.
#[test]
fn rename_all_camel_case_names_properties_in_camel_case() {
    for fast in [false, true] {
        let harness = crate::Harness::with_flags(|mut flags| flags.set_fast_jsg_struct(fast));
        harness.run_in_context(|lock, ctx| {
            assert_eq!(
                convert::<CamelCaseStruct>(
                    lock,
                    ctx,
                    "({ contentType: 'text', delaySeconds: 3, type: 't', cacheTTL: 60, \
                     content_type: 'no', cache_ttl: 1, cacheTtl: 2 })"
                )?,
                CamelCaseStruct {
                    content_type: Some("text".to_owned()),
                    delay_seconds: Some(3),
                    r#type: Some("t".to_owned()),
                    cache_ttl: Some(60),
                }
            );
            assert_eq!(
                convert::<CamelCaseStruct>(lock, ctx, "({ content_type: 'no' })")?,
                CamelCaseStruct {
                    content_type: None,
                    delay_seconds: None,
                    r#type: None,
                    cache_ttl: None,
                }
            );
            let wrapped = CamelCaseStruct {
                content_type: Some("json".to_owned()),
                delay_seconds: Some(5),
                r#type: Some("u".to_owned()),
                cache_ttl: Some(7),
            }
            .to_js(lock)?;
            let obj: v8::Local<'_, v8::Object> = wrapped.try_into().unwrap();
            for name in ["contentType", "delaySeconds", "type", "cacheTTL"] {
                assert!(obj.has(lock, name).unwrap(), "{name} is missing");
            }
            for name in [
                "content_type",
                "delay_seconds",
                "r#type",
                "cache_ttl",
                "cacheTtl",
            ] {
                assert!(!obj.has(lock, name).unwrap(), "{name} is present");
            }
            Ok(())
        });
    }
}

/// A field of the wrong type is reported under its property's name.
#[test]
fn rename_all_reports_a_field_by_its_property_name() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let Err(err) = convert::<CamelCaseObjectStruct>(lock, ctx, "({ targetObject: 2 })") else {
            panic!("2 is not an object");
        };
        assert_eq!(err.name, ExceptionType::TypeError);
        assert_eq!(
            err.message,
            "Incorrect type for the 'targetObject' field on 'CamelCaseObjectStruct': the provided \
             value is not of type 'Object'."
        );
        Ok(())
    });
}

/// RTTI, and so TypeScript, names each member as JavaScript sees it, renamed or not.
#[test]
fn rtti_uses_the_property_names() {
    assert_eq!(
        rtti_member_names::<CamelCaseStruct>(),
        ["contentType", "delaySeconds", "type", "cacheTTL"]
    );
    assert_eq!(
        rtti_member_names::<ExplicitNameStruct>(),
        ["$id", "snake_name"]
    );
}

/// Without `rename_all`, `#[jsg(name = "...")]` names one field's property and the others keep
/// their names.
#[test]
fn explicit_name_without_rename_all() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        assert_eq!(
            convert::<ExplicitNameStruct>(lock, ctx, "({ $id: 1, snake_name: 2, id: 3 })")?,
            ExplicitNameStruct {
                id: Some(1),
                snake_name: Some(2),
            }
        );
        let wrapped = ExplicitNameStruct {
            id: Some(4),
            snake_name: None,
        }
        .to_js(lock)?;
        let obj: v8::Local<'_, v8::Object> = wrapped.try_into().unwrap();
        assert!(obj.has(lock, "$id").unwrap());
        assert!(!obj.has(lock, "id").unwrap());
        Ok(())
    });
}

#[test]
fn number_type_conversions() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, _ctx| {
        let byte_val: u8 = 42;
        let byte_local = byte_val.to_js(lock)?;
        assert!(byte_local.is_number());

        let int_val: u32 = 12345;
        let int_local = int_val.to_js(lock)?;
        assert!(int_local.is_number());
        Ok(())
    });
}

#[test]
fn empty_object_and_property_setting() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, _ctx| {
        let obj = lock.new_object();

        assert!(!obj.has(lock, "nonexistent").unwrap());
        assert!(obj.get(lock, "nonexistent").unwrap().is_undefined());

        let str_value = "hello".to_js(lock)?;
        obj.set(lock, "key1", str_value)?;
        assert!(obj.has(lock, "key1").unwrap());

        let num_value = 100u32.to_js(lock)?;
        obj.set(lock, "key2", num_value)?;
        assert!(obj.has(lock, "key2").unwrap());

        let val1 = obj.get(lock, "key1");
        assert!(val1.is_ok());
        assert!(val1.unwrap().is_string());

        let val2 = obj.get(lock, "key2");
        assert!(val2.is_ok());
        Ok(())
    });
}

#[test]
fn global_handle_conversion() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, _ctx| {
        let local_str = "global test".to_js(lock)?;
        assert!(local_str.is_string());

        let global_str = local_str.to_traced_global(lock);
        let local_again = global_str.as_local(lock);
        assert!(local_again.is_string());
        Ok(())
    });
}

#[test]
fn nested_object_properties() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, _ctx| {
        let outer = lock.new_object();

        let inner_instance = NestedStruct {
            inner: "nested value".to_owned(),
        };
        let inner_wrapped = inner_instance.to_js(lock)?;
        outer.set(lock, "nested", inner_wrapped)?;

        assert!(outer.has(lock, "nested").unwrap());
        let nested_val = outer.get(lock, "nested");
        assert!(nested_val.is_ok());

        let nested_obj: v8::Local<'_, v8::Object> = nested_val.unwrap().try_into().unwrap();
        assert!(nested_obj.has(lock, "inner").unwrap());

        let inner_val = nested_obj.get(lock, "inner");
        assert!(inner_val.is_ok());
        assert!(inner_val.unwrap().is_string());
        Ok(())
    });
}

#[test]
fn error_creation_and_display() {
    let type_error = Error::new_type_error("Invalid type");
    assert_eq!(type_error.name, ExceptionType::TypeError);
    assert_eq!(type_error.message, "Invalid type");

    // Test Display for all exception types
    assert_eq!(format!("{}", ExceptionType::RangeError), "RangeError");
    assert_eq!(
        format!("{}", ExceptionType::ReferenceError),
        "ReferenceError"
    );
    assert_eq!(format!("{}", ExceptionType::SyntaxError), "SyntaxError");
}

#[test]
fn error_from_parse_int_error() {
    let parse_result: Result<i32, _> = "not_a_number".parse();
    let error: Error = parse_result.unwrap_err().into();
    assert_eq!(error.name, ExceptionType::RangeError);
    assert!(error.message.contains("Failed to parse integer"));
}

#[test]
fn type_of_returns_correct_js_types() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, _ctx| {
        let str_val = "hello".to_js(lock)?;
        assert_eq!(str_val.type_of(lock), "string");
        assert!(str_val.is_string());
        assert!(!str_val.is_null_or_undefined());

        let num_val = 42u32.to_js(lock)?;
        assert_eq!(num_val.type_of(lock), "number");
        assert!(num_val.is_number());
        assert!(!num_val.is_null_or_undefined());

        let bool_val = true.to_js(lock)?;
        assert_eq!(bool_val.type_of(lock), "boolean");
        assert!(bool_val.is_boolean());
        assert!(!bool_val.is_null_or_undefined());

        let obj_val = lock.new_object();
        assert_eq!(obj_val.type_of(lock), "object");
        assert!(!obj_val.is_null_or_undefined());
        Ok(())
    });
}

/// Converts the JS expression `expr` with `T`'s `FromJS`.
fn convert<'s, T: jsg::FromJS<'s>>(
    lock: &mut jsg::Lock<'s>,
    ctx: &crate::EvalContext<'_>,
    expr: &str,
) -> Result<T::ResultType, Error> {
    let value = ctx
        .eval_raw(lock, expr)
        .expect("expression should evaluate");
    T::from_js(lock, value)
}

/// Like C++ JSG, null or undefined is an empty dictionary when every field is
/// optional, and absent properties read as undefined.
#[test]
fn optional_struct_from_null_undefined_and_partial_objects() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let empty = OptionalStruct {
            label: None,
            count: None,
        };
        assert_eq!(convert::<OptionalStruct>(lock, ctx, "null")?, empty);
        assert_eq!(convert::<OptionalStruct>(lock, ctx, "undefined")?, empty);
        assert_eq!(convert::<OptionalStruct>(lock, ctx, "({})")?, empty);
        assert_eq!(
            convert::<OptionalStruct>(lock, ctx, "({ count: 3 })")?,
            OptionalStruct {
                label: None,
                count: Some(3),
            }
        );
        Ok(())
    });
}

/// A struct with a required field cannot come from null or undefined, and an
/// absent required property converts from undefined.
#[test]
fn required_struct_from_null_and_absent_property() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let err = convert::<RequiredStruct>(lock, ctx, "null").unwrap_err();
        assert_eq!(err.name, ExceptionType::TypeError);
        assert_eq!(
            err.message,
            "Cannot initialize RequiredStruct with required members from an undefined or null value."
        );
        let err = convert::<RequiredStruct>(lock, ctx, "({})").unwrap_err();
        assert_eq!(err.name, ExceptionType::TypeError);
        assert_eq!(
            err.message,
            "The value cannot be converted because it is not an integer."
        );
        Ok(())
    });
}

/// A throwing getter fails the conversion, leaving what it threw pending.
#[test]
fn struct_from_throwing_getter_propagates_error() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let value = ctx
            .eval_raw(
                lock,
                "globalThis.thrown = new RangeError('getter');
                 ({ get label() { throw thrown; } })",
            )
            .unwrap();
        let caught = lock.try_catch(|lock| {
            let err = <OptionalStruct as jsg::FromJS>::from_js(lock, value).unwrap_err();
            assert!(err.is_pending());
            Err::<(), _>(err)
        })?;
        ctx.set_global(lock, "caught", caught.unwrap_err());
        assert!(ctx.eval::<bool>(lock, "caught === thrown").unwrap());
        Ok(())
    });
}

/// Without `fast_jsg_struct`, an absent optional field is omitted from the JS object, as C++
/// JSG's `Set()` path omits it.
#[test]
fn struct_without_fast_jsg_struct_omits_absent_optional_fields() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, _ctx| {
        let value = OptionalStruct {
            label: None,
            count: Some(1),
        }
        .to_js(lock)?;
        let obj: v8::Local<'_, v8::Object> = value.try_into().unwrap();
        assert!(!obj.has(lock, "label")?);
        assert!(obj.has(lock, "count")?);
        Ok(())
    });
}

/// With `fast_jsg_struct`, an absent optional field is an own property whose value is undefined,
/// as C++ JSG's `DictionaryTemplate` gives every field a value.
#[test]
fn struct_with_fast_jsg_struct_has_absent_optional_fields_as_undefined() {
    let harness = crate::Harness::with_flags(|mut flags| flags.set_fast_jsg_struct(true));
    harness.run_in_context(|lock, ctx| {
        let value = OptionalStruct {
            label: None,
            count: Some(1),
        }
        .to_js(lock)?;
        ctx.set_global(lock, "value", value);
        let ok: bool = ctx
            .eval(
                lock,
                "Object.keys(value).join() === 'label,count' && value.label === undefined &&
                 value.count === 1",
            )
            .unwrap();
        assert!(ok);
        Ok(())
    });
}

/// A field whose conversion fails fails the struct's conversion with that error, with and without
/// `fast_jsg_struct`.
#[test]
fn struct_to_js_fails_with_a_fields_error() {
    for fast in [false, true] {
        let harness = crate::Harness::with_flags(|mut flags| flags.set_fast_jsg_struct(fast));
        harness.run_in_context(|lock, _ctx| {
            let instance = FailingFieldStruct {
                name: "ok".to_owned(),
                bad: Unconvertible,
            };
            let err = instance.to_js(lock).unwrap_err();
            assert_eq!(err.name, ExceptionType::TypeError);
            assert_eq!(err.message, "field does not convert");
            Ok(())
        });
    }
}

#[test]
fn nullish_struct_fields_use_consuming_fallible_conversion() {
    for fast in [false, true] {
        let harness = crate::Harness::with_flags(|mut flags| flags.set_fast_jsg_struct(fast));
        harness.run_in_context(|lock, _ctx| {
            let err = FailingNullishFieldStruct {
                bad: jsg::NullOrUndefined::Some(Unconvertible),
            }
            .to_js(lock)
            .unwrap_err();
            assert_eq!(err.name, ExceptionType::TypeError);
            assert_eq!(err.message, "field does not convert");

            for bad in [jsg::NullOrUndefined::Null, jsg::NullOrUndefined::Undefined] {
                let is_null = bad.is_null();
                let value = FailingNullishFieldStruct { bad }.to_js(lock)?;
                let obj: v8::Local<'_, v8::Object> = value.try_into().unwrap();
                assert_eq!(obj.has(lock, "bad")?, fast || is_null);
                assert_eq!(obj.get(lock, "bad")?.is_null(), is_null);
            }
            Ok(())
        });
    }
}

/// A `TracedGlobal` field holds the value itself, which converts back to JavaScript unchanged,
/// with and without `fast_jsg_struct`.
#[test]
fn struct_js_value_fields_keep_identity() {
    for fast in [false, true] {
        let harness = crate::Harness::with_flags(|mut flags| flags.set_fast_jsg_struct(fast));
        harness.run_in_context(|lock, ctx| {
            let result = convert::<JsValueStruct>(
                lock,
                ctx,
                "globalThis.v = { a: 1 }; ({ value: v, object: v })",
            )?;
            assert!(result.object.is_some());
            let back = result.to_js(lock)?;
            ctx.set_global(lock, "back", back);
            assert!(
                ctx.eval::<bool>(lock, "back.value === v && back.object === v")
                    .unwrap()
            );
            Ok(())
        });
    }
}

/// Like C++ JSG's `jsg::JsRef<jsg::JsValue>`, a `TracedGlobal<Value>` field takes any value, an
/// absent property as `undefined`; an optional field is absent then.
#[test]
fn struct_js_value_field_takes_any_value() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let result = convert::<JsValueStruct>(lock, ctx, "({})")?;
        assert!(result.value.as_local(lock).is_undefined());
        assert!(result.object.is_none());

        let result = convert::<JsValueStruct>(lock, ctx, "({ value: 42 })")?;
        let value = result.value.as_local(lock);
        assert_eq!(u32::from_js(lock, value)?, 42);

        let Err(err) = convert::<JsValueStruct>(lock, ctx, "null") else {
            panic!("null has no value");
        };
        assert_eq!(err.name, ExceptionType::TypeError);
        assert_eq!(
            err.message,
            "Cannot initialize JsValueStruct with required members from an undefined or null value."
        );
        Ok(())
    });
}

/// A `TracedGlobal<Object>` field takes only an object, as a `Local<Object>` does.
#[test]
fn struct_js_object_field_rejects_other_values() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let Err(err) = convert::<JsValueStruct>(lock, ctx, "({ value: 1, object: 2 })") else {
            panic!("2 is not an object");
        };
        assert_eq!(err.name, ExceptionType::TypeError);
        assert_eq!(
            err.message,
            "Incorrect type for the 'object' field on 'JsValueStruct': the provided value is not \
             of type 'Object'."
        );
        Ok(())
    });
}

/// A struct with `TracedGlobal` fields outlives the scope it was converted in, and keeps its
/// values through a GC: outside a resource, nothing has made its handles weak.
#[test]
fn struct_js_value_field_outlives_its_scope() {
    let harness = crate::Harness::new();
    let kept = std::cell::RefCell::new(None);
    harness.run_in_context(|lock, ctx| {
        *kept.borrow_mut() = Some(convert::<JsValueStruct>(
            lock,
            ctx,
            "({ value: { a: 1 }, object: { b: 2 } })",
        )?);
        Ok(())
    });
    harness.run_in_context(|lock, ctx| {
        crate::Harness::request_gc(lock);
        let back = kept.borrow_mut().take().unwrap().to_js(lock)?;
        ctx.set_global(lock, "back", back);
        assert!(
            ctx.eval::<bool>(lock, "back.value.a === 1 && back.object.b === 2")
                .unwrap()
        );
        Ok(())
    });
}

/// A `Vec<u8>` field converts to an `Array` of numbers, like any other `Vec`, with and without
/// `fast_jsg_struct`.
#[test]
fn struct_vec_of_bytes_field_is_an_array() {
    for fast in [false, true] {
        let harness = crate::Harness::with_flags(|mut flags| flags.set_fast_jsg_struct(fast));
        harness.run_in_context(|lock, ctx| {
            let value = BytesStruct {
                bytes: vec![1, 2, 255],
            }
            .to_js(lock)?;
            ctx.set_global(lock, "value", value);
            let ok: bool = ctx
                .eval(
                    lock,
                    "Array.isArray(value.bytes) && value.bytes.length === 3 && \
                     value.bytes[0] === 1 && value.bytes[1] === 2 && value.bytes[2] === 255",
                )
                .unwrap();
            assert!(ok);
            Ok(())
        });
    }
}

/// A struct type's handles are cached in the realm on its first conversion and reused, with and
/// without `fast_jsg_struct`: each conversion still makes a new object with the struct's fields
/// in order, and each struct type has handles of its own.
#[test]
fn struct_conversions_reuse_the_realms_cached_handles() {
    for fast in [false, true] {
        let harness = crate::Harness::with_flags(|mut flags| flags.set_fast_jsg_struct(fast));
        harness.run_in_context(|lock, ctx| {
            assert_eq!(lock.struct_shapes_cached(), 0);
            let first = MultiPropertyStruct {
                name: "Alice".to_owned(),
                age: 25,
                active: "yes".to_owned(),
            }
            .to_js(lock)?;
            let second = MultiPropertyStruct {
                name: "Bob".to_owned(),
                age: 30,
                active: "no".to_owned(),
            }
            .to_js(lock)?;
            assert_eq!(lock.struct_shapes_cached(), 1);
            ctx.set_global(lock, "first", first);
            ctx.set_global(lock, "second", second);
            let ok: bool = ctx
                .eval(
                    lock,
                    "first !== second && Object.keys(first).join() === 'name,age,active' &&
                     Object.keys(second).join() === 'name,age,active' &&
                     first.name === 'Alice' && first.age === 25 && first.active === 'yes' &&
                     second.name === 'Bob' && second.age === 30 && second.active === 'no'",
                )
                .unwrap();
            assert!(ok, "fast_jsg_struct = {fast}");

            let back = MultiPropertyStruct::from_js(lock, second)?;
            assert_eq!((back.name.as_str(), back.age), ("Bob", 30));
            assert_eq!(lock.struct_shapes_cached(), 1);

            let label = OptionalStruct {
                label: Some("x".to_owned()),
                count: None,
            }
            .to_js(lock)?;
            assert_eq!(lock.struct_shapes_cached(), 2);
            ctx.set_global(lock, "label", label);
            let ok: bool = ctx
                .eval(
                    lock,
                    if fast {
                        "Object.keys(label).join() === 'label,count' && label.label === 'x'"
                    } else {
                        "Object.keys(label).join() === 'label' && label.label === 'x'"
                    },
                )
                .unwrap();
            assert!(ok, "fast_jsg_struct = {fast}");
            Ok(())
        });
    }
}

/// The startup snapshot pipeline resets the handles the realm caches before it creates the
/// snapshot, which fails on a handle left behind. A later conversion caches them again.
#[test]
fn taking_the_realms_templates_resets_the_cached_struct_handles() {
    let harness = crate::Harness::with_flags(|mut flags| flags.set_fast_jsg_struct(true));
    harness.run_in_context(|lock, _ctx| {
        let value = OptionalStruct {
            label: None,
            count: Some(1),
        }
        .to_js(lock)?;
        assert_eq!(OptionalStruct::from_js(lock, value)?.count, Some(1));
        assert_eq!(lock.struct_shapes_cached(), 1);
        Ok(())
    });
    harness.take_realm_templates();
    harness.run_in_context(|lock, ctx| {
        assert_eq!(lock.struct_shapes_cached(), 0);
        let value = OptionalStruct {
            label: Some("again".to_owned()),
            count: None,
        }
        .to_js(lock)?;
        assert_eq!(lock.struct_shapes_cached(), 1);
        ctx.set_global(lock, "value", value);
        let ok: bool = ctx
            .eval(
                lock,
                "Object.keys(value).join() === 'label,count' && value.label === 'again' &&
                 value.count === undefined",
            )
            .unwrap();
        assert!(ok);
        Ok(())
    });
}

/// A field may have any name, including those of the locals in the generated conversions.
#[test]
fn struct_fields_can_have_the_names_of_generated_locals() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, _ctx| {
        let value = ShapeFieldStruct {
            shape: "round".to_owned(),
            other: 7,
        }
        .to_js(lock)?;
        let back = ShapeFieldStruct::from_js(lock, value)?;
        assert_eq!((back.shape.as_str(), back.other), ("round", 7));
        Ok(())
    });
}

/// Like C++ JSG, a `LenientOption` field is optional: an all-lenient struct converts from null or
/// undefined, an absent property is `None`, and so is a value of the wrong type.
#[test]
fn lenient_struct_fields_are_optional() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let empty = LenientStruct {
            label: jsg::LenientOption(None),
            count: jsg::LenientOption(None),
        };
        assert_eq!(convert::<LenientStruct>(lock, ctx, "null")?, empty);
        assert_eq!(convert::<LenientStruct>(lock, ctx, "undefined")?, empty);
        assert_eq!(convert::<LenientStruct>(lock, ctx, "({})")?, empty);
        assert_eq!(
            convert::<LenientStruct>(lock, ctx, "({ label: 1, count: 3 })")?,
            LenientStruct {
                label: jsg::LenientOption(None),
                count: jsg::LenientOption(Some(3)),
            }
        );
        assert_eq!(
            convert::<LenientStruct>(lock, ctx, "({ label: 'x' })")?,
            LenientStruct {
                label: jsg::LenientOption(Some(jsg::NonCoercible::new("x".to_owned()))),
                count: jsg::LenientOption(None),
            }
        );
        Ok(())
    });
}

/// An absent `LenientOption` field is left out of the JS object, as an absent `Option` field is.
#[test]
fn lenient_struct_omits_absent_fields() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, _ctx| {
        let value = LenientStruct {
            label: jsg::LenientOption(None),
            count: jsg::LenientOption(Some(1)),
        }
        .to_js(lock)?;
        let obj: v8::Local<'_, v8::Object> = value.try_into().unwrap();
        assert!(!obj.has(lock, "label")?);
        assert!(obj.has(lock, "count")?);
        Ok(())
    });
}

/// A field whose type is an alias of an optional type is optional: a struct of them converts from
/// null or undefined, and an absent field is left out of the JS object without
/// `fast_jsg_struct`.
#[test]
fn aliased_optional_struct_fields_are_optional() {
    for fast in [false, true] {
        let harness = crate::Harness::with_flags(|mut flags| flags.set_fast_jsg_struct(fast));
        harness.run_in_context(|lock, ctx| {
            let empty = AliasedOptionalStruct {
                label: jsg::LenientOption(None),
                count: None,
                note: jsg::NullOrUndefined::Undefined,
            };
            assert_eq!(convert::<AliasedOptionalStruct>(lock, ctx, "null")?, empty);
            assert_eq!(
                convert::<AliasedOptionalStruct>(lock, ctx, "undefined")?,
                empty
            );
            assert_eq!(convert::<AliasedOptionalStruct>(lock, ctx, "({})")?, empty);
            assert_eq!(
                convert::<AliasedOptionalStruct>(lock, ctx, "({ count: 3, note: null })")?,
                AliasedOptionalStruct {
                    label: jsg::LenientOption(None),
                    count: Some(3),
                    note: jsg::NullOrUndefined::Null,
                }
            );

            let value = AliasedOptionalStruct {
                label: jsg::LenientOption(None),
                count: Some(1),
                note: jsg::NullOrUndefined::Undefined,
            }
            .to_js(lock)?;
            ctx.set_global(lock, "value", value);
            let keys = if fast { "label,count,note" } else { "count" };
            let ok: bool = ctx
                .eval(
                    lock,
                    &format!("Object.keys(value).join() === '{keys}' && value.count === 1"),
                )
                .unwrap();
            assert!(ok, "fast_jsg_struct = {fast}");
            Ok(())
        });
    }
}

/// A field whose type is an alias of a required type is still required.
#[test]
fn aliased_required_struct_field_is_required() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let err = convert::<AliasedRequiredStruct>(lock, ctx, "null").unwrap_err();
        assert_eq!(err.name, ExceptionType::TypeError);
        assert_eq!(
            err.message,
            "Cannot initialize AliasedRequiredStruct with required members from an undefined or null value."
        );
        let value = convert::<AliasedRequiredStruct>(lock, ctx, "({ count: 2 })")?;
        assert_eq!((value.count, value.label), (2, None));
        Ok(())
    });
}

/// A sequence of `NonCoercible<T>` or `Nullable<T>` converts as C++ JSG's `kj::Array` of them does.
#[test]
fn struct_sequence_of_wrappers_fields() {
    let harness = crate::Harness::new();
    harness.run_in_context(|lock, ctx| {
        let value = convert::<SequenceOfWrappersStruct>(
            lock,
            ctx,
            "({ include: ['httpMetadata'], indexes: ['a', null] })",
        )?;
        assert_eq!(
            value,
            SequenceOfWrappersStruct {
                include: Some(vec![jsg::NonCoercible::new("httpMetadata".to_owned())]),
                indexes: Some(vec![
                    jsg::Nullable::Some("a".to_owned()),
                    jsg::Nullable::Null,
                ]),
            }
        );
        let err = convert::<SequenceOfWrappersStruct>(lock, ctx, "({ include: [1] })").unwrap_err();
        assert_eq!(err.name, ExceptionType::TypeError);
        Ok(())
    });
}
