// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

struct Node;

impl TypeInfo for Node {
    fn describe(cx: &mut Context) -> Type {
        let typescript = TypeScript {
            ts_root: true,
            ..TypeScript::default()
        };
        cx.structure::<Self>("Node", typescript, |cx, _| {
            vec![Member::Property {
                name: "next",
                ty: Type::Maybe {
                    value: Box::new(Self::describe(cx)),
                    allows_null: false,
                    allows_undefined: true,
                },
                readonly: true,
                prototype: true,
                lazy: false,
            }]
        })
    }
}

struct FirstModule;
struct SecondModule;

fn describe_module<T: 'static>(cx: &mut Context, name: &'static str) -> Type {
    cx.structure::<T>(name, TypeScript::default(), |cx, _| {
        vec![Member::Property {
            name: "node",
            ty: Node::describe(cx),
            readonly: true,
            prototype: false,
            lazy: false,
        }]
    })
}

impl TypeInfo for FirstModule {
    fn describe(cx: &mut Context) -> Type {
        describe_module::<Self>(cx, "FirstModule")
    }
}

impl TypeInfo for SecondModule {
    fn describe(cx: &mut Context) -> Type {
        describe_module::<Self>(cx, "SecondModule")
    }
}

fn read_context(cx: &Context) -> capnp::message::Reader<capnp::serialize::OwnedSegments> {
    let bytes = cx.encode("test");
    capnp::serialize::read_message(&mut bytes.as_slice(), capnp::message::ReaderOptions::new())
        .unwrap()
}

fn property(member: rtti_capnp::member::Reader<'_>) -> rtti_capnp::property::Reader<'_> {
    match member.which().unwrap() {
        rtti_capnp::member::Property(value) => value.unwrap(),
        _ => panic!("expected a property"),
    }
}

fn structure_reference(
    ty: rtti_capnp::type_::Reader<'_>,
) -> rtti_capnp::structure_type::Reader<'_> {
    match ty.which().unwrap() {
        rtti_capnp::type_::Structure(value) => value.unwrap(),
        _ => panic!("expected a structure reference"),
    }
}

fn module_identity(module: rtti_capnp::module::Reader<'_>) -> capnp::text::Reader<'_> {
    match module.which().unwrap() {
        rtti_capnp::module::StructureName(value) => value.unwrap(),
        rtti_capnp::module::TsDeclarations(_) => panic!("expected a module structure name"),
    }
}

#[test]
fn recursive_types_are_interned_before_visiting_members() {
    let mut cx = Context::default();
    Node::describe(&mut cx);
    Node::describe(&mut cx);
    let message = read_context(&cx);
    let root = message
        .get_root::<rtti_capnp::structure_groups::Reader>()
        .unwrap();
    let structures = root.get_groups().unwrap().get(0).get_structures().unwrap();
    assert_eq!(structures.len(), 1);
    let node = structures.get(0);
    assert!(node.get_ts_root());
    assert_eq!(node.get_ts_name().unwrap(), "Node");
    assert_eq!(node.get_ts_override().unwrap(), "");
    assert_eq!(node.get_ts_define().unwrap(), "");
    let next = property(node.get_members().unwrap().get(0));
    assert_eq!(next.get_name().unwrap(), "next");
    assert!(next.get_readonly());
    assert!(next.get_prototype());
    let rtti_capnp::type_::Maybe(maybe) = next.get_type().unwrap().which().unwrap() else {
        panic!("expected an optional type");
    };
    let maybe = maybe.unwrap();
    assert!(!maybe.get_allows_null());
    assert!(maybe.get_allows_undefined());
    let reference = structure_reference(maybe.get_value().unwrap());
    assert_eq!(
        reference.get_fully_qualified_name().unwrap(),
        type_name::<Node>()
    );
}

#[test]
fn module_roots_share_the_encoded_type_graph() {
    let mut cx = Context::default();
    cx.add_module::<FirstModule>("test:first");
    cx.add_module::<SecondModule>("test:second");
    let message = read_context(&cx);
    let root = message
        .get_root::<rtti_capnp::structure_groups::Reader>()
        .unwrap();
    let structures = root.get_groups().unwrap().get(0).get_structures().unwrap();
    assert_eq!(structures.len(), 3);
    assert_eq!(
        structures
            .iter()
            .filter(|s| s.get_ts_name().unwrap() == "Node")
            .count(),
        1
    );
    for module in [structures.get(0), structures.get(2)] {
        assert!(!module.get_ts_root());
        let property = property(module.get_members().unwrap().get(0));
        let reference = structure_reference(property.get_type().unwrap());
        assert_eq!(
            reference.get_fully_qualified_name().unwrap(),
            type_name::<Node>()
        );
    }
    let modules = root.get_modules().unwrap();
    assert_eq!(modules.len(), 2);
    assert_eq!(modules.get(0).get_specifier().unwrap(), "test:first");
    assert_eq!(module_identity(modules.get(0)), type_name::<FirstModule>());
    assert_eq!(modules.get(1).get_specifier().unwrap(), "test:second");
    assert_eq!(module_identity(modules.get(1)), type_name::<SecondModule>());
}

struct Flagged;

impl crate::Type for Flagged {
    fn class_name() -> &'static str {
        "Flagged"
    }
}

impl crate::Traced for Flagged {
    fn trace(&self, _visitor: &mut crate::GcVisitor) {}
}

impl crate::GarbageCollected for Flagged {
    fn memory_name(&self) -> &'static std::ffi::CStr {
        c"Flagged"
    }
}

impl Resource for Flagged {
    fn members(registry: &mut impl MemberRegistry, flags: compatibility_flags::Reader<'_>) {
        let prototype = flags.get_jsg_property_on_prototype_template();
        registry.add(crate::described_member(
            || panic!("RTTI export built a member"),
            |_| Member::Method {
                name: "always",
                args: Vec::new(),
                result: Type::Void,
                is_static: false,
            },
        ));
        registry.add(crate::undescribed(crate::Member::StaticConstant {
            name: "HIDDEN".to_owned(),
            value: crate::ConstantValue::Number(1.0),
        }));
        if flags.get_cache_option_enabled() {
            registry.ts_override("FlaggedWithCache");
            registry.inherit_intrinsic(crate::Intrinsic::IteratorPrototype);
            registry.add(crate::described_member(
                || panic!("RTTI export built a member"),
                move |_| Member::Property {
                    name: "cache",
                    ty: Type::String,
                    readonly: true,
                    prototype,
                    lazy: false,
                },
            ));
        }
    }
}

impl TypeInfo for Flagged {
    fn describe(cx: &mut Context) -> Type {
        let typescript = TypeScript {
            ts_root: true,
            ts_override: Some("FlaggedWithoutCache"),
            ts_define: Some("type FlaggedMode = string;"),
            extends: None,
        };
        cx.structure::<Self>("Flagged", typescript, resource_members::<Self>)
    }
}

/// Describes `Flagged` and returns its members as `(name, prototype)`, where `prototype` is
/// `None` for anything but a property.
fn flagged_members(mut cx: Context) -> Vec<(String, Option<bool>)> {
    Flagged::describe(&mut cx);
    let message = read_context(&cx);
    let root = message
        .get_root::<rtti_capnp::structure_groups::Reader>()
        .unwrap();
    let structures = root.get_groups().unwrap().get(0).get_structures().unwrap();
    structures
        .get(0)
        .get_members()
        .unwrap()
        .iter()
        .map(|member| match member.which().unwrap() {
            rtti_capnp::member::Method(method) => (
                method.unwrap().get_name().unwrap().to_string().unwrap(),
                None,
            ),
            rtti_capnp::member::Property(property) => {
                let property = property.unwrap();
                (
                    property.get_name().unwrap().to_string().unwrap(),
                    Some(property.get_prototype()),
                )
            }
            _ => panic!("unexpected member"),
        })
        .collect()
}

#[test]
fn resource_members_follow_registration_under_the_context_flags() {
    assert_eq!(
        flagged_members(Context::default()),
        [("always".to_owned(), None)]
    );
    assert_eq!(
        flagged_members(Context::with_flags(|mut flags| {
            flags.set_cache_option_enabled(true);
        })),
        [
            ("always".to_owned(), None),
            ("cache".to_owned(), Some(false))
        ]
    );
    assert_eq!(
        flagged_members(Context::with_flags(|mut flags| {
            flags.set_cache_option_enabled(true);
            flags.set_jsg_property_on_prototype_template(true);
        })),
        [
            ("always".to_owned(), None),
            ("cache".to_owned(), Some(true))
        ]
    );
}

struct Outer;

impl crate::Type for Outer {
    fn class_name() -> &'static str {
        "Outer"
    }
}

impl crate::Traced for Outer {
    fn trace(&self, _visitor: &mut crate::GcVisitor) {}
}

impl crate::GarbageCollected for Outer {
    fn memory_name(&self) -> &'static std::ffi::CStr {
        c"Outer"
    }
}

impl Resource for Outer {
    fn members(registry: &mut impl MemberRegistry, _flags: compatibility_flags::Reader<'_>) {
        registry.add(crate::nested_type::<Flagged>("Renamed"));
    }
}

impl TypeInfo for Outer {
    fn describe(cx: &mut Context) -> Type {
        let typescript = TypeScript {
            ts_root: true,
            ..TypeScript::default()
        };
        cx.structure::<Self>("Outer", typescript, resource_members::<Self>)
    }
}

#[test]
fn nested_types_contain_their_whole_structure() {
    let mut cx = Context::default();
    Outer::describe(&mut cx);
    let message = read_context(&cx);
    let root = message
        .get_root::<rtti_capnp::structure_groups::Reader>()
        .unwrap();
    let structures = root.get_groups().unwrap().get(0).get_structures().unwrap();
    assert_eq!(structures.len(), 2);
    assert_eq!(structures.get(1).get_ts_name().unwrap(), "Flagged");
    let rtti_capnp::member::Nested(nested) = structures
        .get(0)
        .get_members()
        .unwrap()
        .get(0)
        .which()
        .unwrap()
    else {
        panic!("expected a nested type");
    };
    assert_eq!(nested.get_name().unwrap(), "Renamed");
    let structure = nested.get_structure().unwrap();
    assert_eq!(
        structure.get_fully_qualified_name().unwrap(),
        type_name::<Flagged>()
    );
    let members = structure.get_members().unwrap();
    assert_eq!(members.len(), 1);
    let rtti_capnp::member::Method(method) = members.get(0).which().unwrap() else {
        panic!("expected a method");
    };
    assert_eq!(method.unwrap().get_name().unwrap(), "always");
}

fn describe_named_after<T: 'static>(cx: &mut Context, _value: &T) {
    cx.structure::<T>("Closure", TypeScript::default(), |_, _| Vec::new());
}

#[test]
#[should_panic(expected = "are both named")]
fn types_with_one_type_name_are_rejected() {
    // Two closures in one function have the same `type_name`.
    let (first, second) = (|| {}, || {});
    assert_eq!(type_name_of(&first), type_name_of(&second));
    let mut cx = Context::default();
    describe_named_after(&mut cx, &first);
    describe_named_after(&mut cx, &second);
}

fn type_name_of<T>(_value: &T) -> &'static str {
    type_name::<T>()
}

struct HoldsCpp;

impl TypeInfo for HoldsCpp {
    fn describe(cx: &mut Context) -> Type {
        cx.structure::<Self>("HoldsCpp", TypeScript::default(), |_, _| {
            vec![Member::Property {
                name: "fetcher",
                ty: Type::CppStructure {
                    name: "Fetcher",
                    fully_qualified_name: "workerd::api::Fetcher",
                },
                readonly: true,
                prototype: true,
                lazy: false,
            }]
        })
    }
}

#[test]
fn cpp_resources_are_referred_to_by_their_cpp_name() {
    let mut cx = Context::default();
    HoldsCpp::describe(&mut cx);
    let message = read_context(&cx);
    let root = message
        .get_root::<rtti_capnp::structure_groups::Reader>()
        .unwrap();
    // The C++ structure groups describe the C++ class.
    let structures = root.get_groups().unwrap().get(0).get_structures().unwrap();
    assert_eq!(structures.len(), 1);
    let fetcher = property(structures.get(0).get_members().unwrap().get(0));
    let reference = structure_reference(fetcher.get_type().unwrap());
    assert_eq!(reference.get_name().unwrap(), "Fetcher");
    assert_eq!(
        reference.get_fully_qualified_name().unwrap(),
        "workerd::api::Fetcher"
    );
    assert_eq!(reference.get_ts_name().unwrap(), "");
}

#[test]
fn bridge_contexts_take_canonical_flags() {
    let mut message = capnp::message::Builder::new_default();
    message
        .init_root::<compatibility_flags::Builder<'_>>()
        .set_cache_option_enabled(true);
    let words = message.into_reader().canonicalize().unwrap();
    assert_eq!(
        flagged_members(*new_rtti_context(capnp::Word::words_to_bytes(&words))),
        [
            ("always".to_owned(), None),
            ("cache".to_owned(), Some(false))
        ]
    );
}

struct CallableNode;

impl TypeInfo for CallableNode {
    fn describe(cx: &mut Context) -> Type {
        let typescript = TypeScript {
            ts_root: true,
            ..TypeScript::default()
        };
        cx.structure::<Self>("CallableNode", typescript, |_, _| {
            vec![
                Member::Callable {
                    args: vec![Parameter {
                        name: "value",
                        ty: Type::String,
                    }],
                    result: Type::Boolean,
                },
                Member::Constant {
                    name: "LIMIT",
                    value: crate::ConstantValue::Number(1.0),
                },
            ]
        })
    }
}

// As C++ RTTI writes a `JSG_CALLABLE`, the signature is the structure's `callable`, not one of
// its members.
#[test]
fn callable_is_the_structures_callable_signature() {
    let mut cx = Context::default();
    CallableNode::describe(&mut cx);
    let message = read_context(&cx);
    let root = message
        .get_root::<rtti_capnp::structure_groups::Reader>()
        .unwrap();
    let structure = root
        .get_groups()
        .unwrap()
        .get(0)
        .get_structures()
        .unwrap()
        .get(0);
    assert!(structure.has_callable());
    let callable = structure.get_callable().unwrap();
    assert!(matches!(
        callable.get_return_type().unwrap().which().unwrap(),
        rtti_capnp::type_::Boolt(())
    ));
    let args = callable.get_args().unwrap();
    assert_eq!(args.len(), 1);
    assert!(matches!(
        args.get(0).which().unwrap(),
        rtti_capnp::type_::String(_)
    ));
    let members = structure.get_members().unwrap();
    assert_eq!(members.len(), 1);
    assert!(matches!(
        members.get(0).which().unwrap(),
        rtti_capnp::member::Constant(_)
    ));
}

#[test]
fn structure_without_callable_has_none() {
    let mut cx = Context::default();
    Node::describe(&mut cx);
    let message = read_context(&cx);
    let root = message
        .get_root::<rtti_capnp::structure_groups::Reader>()
        .unwrap();
    let structure = root
        .get_groups()
        .unwrap()
        .get(0)
        .get_structures()
        .unwrap()
        .get(0);
    assert!(!structure.has_callable());
}

struct IteratorNode;

impl TypeInfo for IteratorNode {
    fn describe(cx: &mut Context) -> Type {
        let typescript = TypeScript {
            ts_root: true,
            extends: Some(crate::Intrinsic::IteratorPrototype),
            ..TypeScript::default()
        };
        cx.structure::<Self>("IteratorNode", typescript, |_, _| {
            vec![
                Member::Iterator {
                    name: "entries",
                    args: Vec::new(),
                    result: Type::Object,
                },
                Member::Constant {
                    name: "LIMIT",
                    value: crate::ConstantValue::Number(1.0),
                },
            ]
        })
    }
}

fn only_structure(
    message: &capnp::message::Reader<capnp::serialize::OwnedSegments>,
) -> rtti_capnp::structure::Reader<'_> {
    message
        .get_root::<rtti_capnp::structure_groups::Reader>()
        .unwrap()
        .get_groups()
        .unwrap()
        .get(0)
        .get_structures()
        .unwrap()
        .get(0)
}

// As C++ RTTI writes `JSG_ITERABLE` and `JSG_INHERIT_INTRINSIC`, the iterator method is the
// structure's `iterator`, with `iterable` set, and the intrinsic is its `extends`, named as the
// TypeScript generator expects; neither is one of its members.
#[test]
fn iterator_and_intrinsic_are_fields_of_the_structure() {
    let mut cx = Context::default();
    IteratorNode::describe(&mut cx);
    let message = read_context(&cx);
    let structure = only_structure(&message);
    assert!(structure.get_iterable());
    assert!(!structure.get_async_iterable());
    let iterator = structure.get_iterator().unwrap();
    assert_eq!(iterator.get_name().unwrap(), "entries");
    assert!(matches!(
        iterator.get_return_type().unwrap().which().unwrap(),
        rtti_capnp::type_::Object(())
    ));
    assert_eq!(iterator.get_args().unwrap().len(), 0);
    let rtti_capnp::type_::Intrinsic(intrinsic) = structure.get_extends().unwrap().which().unwrap()
    else {
        panic!("expected an intrinsic");
    };
    assert_eq!(
        intrinsic.unwrap().get_name().unwrap(),
        "v8::kIteratorPrototype"
    );
    let members = structure.get_members().unwrap();
    assert_eq!(members.len(), 1);
    assert!(matches!(
        members.get(0).which().unwrap(),
        rtti_capnp::member::Constant(_)
    ));
}

#[test]
fn structure_without_iterator_or_intrinsic_has_neither() {
    let mut cx = Context::default();
    Node::describe(&mut cx);
    let message = read_context(&cx);
    let structure = only_structure(&message);
    assert!(!structure.get_iterable());
    assert!(!structure.has_iterator());
    assert!(!structure.has_extends());
}

// The intrinsic a registration inherits from under the context's flags is the structure's
// `extends`, as for its TypeScript override.
#[test]
fn registration_sets_the_inherited_intrinsic() {
    for (cache, extends) in [(false, None), (true, Some("v8::kIteratorPrototype"))] {
        let mut cx = Context::with_flags(|mut flags| flags.set_cache_option_enabled(cache));
        Flagged::describe(&mut cx);
        let message = read_context(&cx);
        let structure = only_structure(&message);
        let name = structure.has_extends().then(|| {
            let rtti_capnp::type_::Intrinsic(intrinsic) =
                structure.get_extends().unwrap().which().unwrap()
            else {
                panic!("Flagged extends something other than an intrinsic");
            };
            intrinsic.unwrap().get_name().unwrap().to_string().unwrap()
        });
        assert_eq!(name.as_deref(), extends, "cache_option_enabled = {cache}");
    }
}

#[test]
fn handles_are_described_as_their_values() {
    let mut cx = Context::default();
    assert!(matches!(
        v8::TracedGlobal::<v8::Object>::describe(&mut cx),
        Type::Object
    ));
    assert!(matches!(
        v8::TracedGlobal::<v8::Value>::describe(&mut cx),
        Type::Unknown
    ));
}

#[test]
fn rest_parameters_are_described_as_cpp_varargs() {
    let ty = crate::Arguments::<u32>::describe(&mut Context::default());
    assert!(matches!(ty, Type::Varargs));
    let mut message = capnp::message::Builder::new_default();
    ty.write(message.init_root::<rtti_capnp::type_::Builder>());
    let reader = message
        .get_root_as_reader::<rtti_capnp::type_::Reader>()
        .unwrap();
    let rtti_capnp::type_::Which::JsgImpl(jsg_impl) = reader.which().unwrap() else {
        panic!("expected a JSG implementation type");
    };
    assert_eq!(
        jsg_impl.unwrap().get_type().unwrap(),
        rtti_capnp::jsg_impl_type::Type::JsgVarargs
    );
}

/// Describes `Flagged` and returns its TypeScript override and definitions.
fn flagged_typescript(mut cx: Context) -> (String, String) {
    Flagged::describe(&mut cx);
    let message = read_context(&cx);
    let root = message
        .get_root::<rtti_capnp::structure_groups::Reader>()
        .unwrap();
    let structures = root.get_groups().unwrap().get(0).get_structures().unwrap();
    let flagged = structures.get(0);
    (
        flagged.get_ts_override().unwrap().to_string().unwrap(),
        flagged.get_ts_define().unwrap().to_string().unwrap(),
    )
}

#[test]
fn registration_replaces_the_declared_typescript_override() {
    let define = "type FlaggedMode = string;".to_owned();
    assert_eq!(
        flagged_typescript(Context::default()),
        ("FlaggedWithoutCache".to_owned(), define.clone())
    );
    assert_eq!(
        flagged_typescript(Context::with_flags(|mut flags| {
            flags.set_cache_option_enabled(true);
        })),
        ("FlaggedWithCache".to_owned(), define)
    );
}

struct BytesHolder;

impl TypeInfo for BytesHolder {
    fn describe(cx: &mut Context) -> Type {
        cx.structure::<Self>("BytesHolder", TypeScript::default(), |_, _| {
            vec![Member::Property {
                name: "bytes",
                ty: Type::Bytes,
                readonly: true,
                prototype: true,
                lazy: false,
            }]
        })
    }
}

// As C++ RTTI writes a `kj::Array<kj::byte>`, which the TypeScript generator recognizes by the
// array's and the element's names.
#[test]
fn bytes_are_described_as_a_cpp_byte_array() {
    let mut cx = Context::default();
    BytesHolder::describe(&mut cx);
    let message = read_context(&cx);
    let root = message
        .get_root::<rtti_capnp::structure_groups::Reader>()
        .unwrap();
    let structure = root
        .get_groups()
        .unwrap()
        .get(0)
        .get_structures()
        .unwrap()
        .get(0);
    let member = structure.get_members().unwrap().get(0);
    let rtti_capnp::type_::Array(array) = property(member).get_type().unwrap().which().unwrap()
    else {
        panic!("not an array");
    };
    let array = array.unwrap();
    assert_eq!(array.get_name().unwrap(), "kj::Array");
    let rtti_capnp::type_::Number(number) = array.get_element().unwrap().which().unwrap() else {
        panic!("not a number");
    };
    assert_eq!(number.unwrap().get_name().unwrap(), "unsigned char");
}

struct FunctionHolder;

impl TypeInfo for FunctionHolder {
    fn describe(cx: &mut Context) -> Type {
        let typescript = TypeScript {
            ts_root: true,
            ..TypeScript::default()
        };
        cx.structure::<Self>("FunctionHolder", typescript, |_, _| {
            vec![Member::Property {
                name: "handler",
                ty: Type::Function {
                    args: vec![Type::Number, Type::String],
                    result: Box::new(Type::Promise(Box::new(Type::Void))),
                },
                readonly: true,
                prototype: true,
                lazy: false,
            }]
        })
    }
}

// As C++ RTTI writes a `jsg::Function<Ret(Args...)>` (`BuildRtti<jsg::Function<Fn>>` in
// rtti.h): a function type with its return type and its argument types in order.
#[test]
fn function_type_is_written_with_its_signature() {
    let mut cx = Context::default();
    FunctionHolder::describe(&mut cx);
    let message = read_context(&cx);
    let root = message
        .get_root::<rtti_capnp::structure_groups::Reader>()
        .unwrap();
    let structure = root
        .get_groups()
        .unwrap()
        .get(0)
        .get_structures()
        .unwrap()
        .get(0);
    let handler = property(structure.get_members().unwrap().get(0));
    let rtti_capnp::type_::Function(function) = handler.get_type().unwrap().which().unwrap() else {
        panic!("expected a function type");
    };
    let function = function.unwrap();
    let rtti_capnp::type_::Promise(promise) = function.get_return_type().unwrap().which().unwrap()
    else {
        panic!("expected a promise return type");
    };
    assert!(matches!(
        promise.unwrap().get_value().unwrap().which().unwrap(),
        rtti_capnp::type_::Voidt(())
    ));
    let args = function.get_args().unwrap();
    assert_eq!(args.len(), 2);
    assert!(matches!(
        args.get(0).which().unwrap(),
        rtti_capnp::type_::Number(_)
    ));
    assert!(matches!(
        args.get(1).which().unwrap(),
        rtti_capnp::type_::String(_)
    ));
}
