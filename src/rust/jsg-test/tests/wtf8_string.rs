// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! `jsg::Wtf8String` converts like C++ JSG's `kj::String`: lone surrogates are kept as WTF-8.

use jsg::Dict;
use jsg::NonCoercible;
use jsg::Wtf8String;
use jsg_macros::jsg_method;
use jsg_macros::jsg_resource;
use jsg_macros::jsg_wildcard_property;

#[jsg_resource]
struct Wtf8;

fn hex(bytes: &[u8]) -> String {
    bytes
        .iter()
        .map(|byte| format!("{byte:02x}"))
        .collect::<Vec<_>>()
        .join(" ")
}

#[jsg_resource]
impl Wtf8 {
    /// The bytes of `value`, in hex.
    #[jsg_method]
    pub fn bytes(&self, value: Wtf8String) -> String {
        hex(value.as_bytes())
    }

    /// The bytes of `value`, in hex, which must be a string.
    #[jsg_method]
    pub fn strict_bytes(&self, value: NonCoercible<Wtf8String>) -> String {
        hex(value.as_bytes())
    }

    /// Whether `value`'s bytes have room for one more, a NUL, without growing.
    #[jsg_method]
    pub fn has_spare_byte(&self, value: Wtf8String) -> bool {
        let bytes = value.into_bytes();
        bytes.capacity() > bytes.len()
    }

    /// The value of the entry whose key is `key`, and the keys in order, in hex.
    #[jsg_method]
    pub fn find(&self, dict: Dict<u32, Wtf8String>, key: Wtf8String) -> String {
        let found = dict
            .find(key.as_bytes())
            .map_or_else(|| "none".to_owned(), u32::to_string);
        let keys: Vec<_> = dict.iter().map(|(key, _)| hex(key.as_bytes())).collect();
        format!("{found}:{}", keys.join(","))
    }

    #[jsg_method]
    pub fn echo_dict(&self, dict: Dict<u32, Wtf8String>) -> Dict<u32, Wtf8String> {
        dict
    }

    #[jsg_method]
    pub fn string_lengths(&self, dict: Dict<Vec<u32>>) -> u32 {
        u32::try_from(dict.len()).unwrap()
    }

    #[jsg_method]
    pub fn echo(&self, value: Wtf8String) -> Wtf8String {
        value
    }

    /// The bytes of each key, in hex, in order.
    #[jsg_method]
    pub fn keys(&self, dict: Dict<u32, Wtf8String>) -> String {
        dict.into_iter()
            .map(|(key, value)| format!("{}={value}", hex(key.as_bytes())))
            .collect::<Vec<_>>()
            .join(",")
    }

    #[jsg_method]
    pub fn lengths(&self, dict: Dict<Vec<u32>, Wtf8String>) -> u32 {
        u32::try_from(dict.into_iter().map(|(_, v)| v.len()).sum::<usize>()).unwrap()
    }

    #[jsg_method]
    pub fn make(&self) -> Dict<u32, Wtf8String> {
        Dict::from(vec![(Wtf8String::from("a"), 1)])
    }
}

/// Has every property but `absent`, whose value is its name's bytes, in hex.
#[jsg_resource]
struct Wtf8Names {
    absent: String,
}

#[jsg_resource]
impl Wtf8Names {
    #[jsg_wildcard_property]
    pub fn get(&self, name: Wtf8String) -> Option<String> {
        let name = name.into_bytes();
        (name != self.absent.as_bytes()).then(|| hex(&name))
    }
}

/// As `Wtf8Names`, with the name borrowed.
#[jsg_resource]
struct Wtf8NameRefs {
    absent: String,
}

#[jsg_resource]
impl Wtf8NameRefs {
    #[jsg_wildcard_property]
    pub fn get(&self, name: &Wtf8String) -> Option<String> {
        (name.as_bytes() != self.absent.as_bytes()).then(|| hex(name.as_bytes()))
    }
}

fn with_wtf8(f: impl for<'s> FnOnce(&mut jsg::Lock<'s>, &crate::EvalContext<'_>)) {
    crate::Harness::new().run_in_context(|lock, ctx| {
        let wtf8 = jsg::Rc::new(lock, Wtf8);
        ctx.set_global(lock, "wtf8", wtf8);
        // Without `then`, so that nothing takes either object for a thenable.
        let absent = "then".to_owned();
        let names = jsg::Rc::new(
            lock,
            Wtf8Names {
                absent: absent.clone(),
            },
        );
        ctx.set_global(lock, "names", names);
        let name_refs = jsg::Rc::new(lock, Wtf8NameRefs { absent });
        ctx.set_global(lock, "nameRefs", name_refs);
        f(lock, ctx);
        Ok(())
    });
}

fn expect_eval(lock: &mut jsg::Lock<'_>, ctx: &crate::EvalContext<'_>, code: &str, expected: &str) {
    let result: String = ctx.eval(lock, code).unwrap();
    assert_eq!(result, expected, "{code}");
}

#[test]
fn lone_surrogates_are_kept_as_wtf8() {
    with_wtf8(|lock, ctx| {
        expect_eval(lock, ctx, "wtf8.bytes('a\\uD800')", "61 ed a0 80");
        expect_eval(lock, ctx, "wtf8.bytes('\\uDC00b')", "ed b0 80 62");
        expect_eval(lock, ctx, "wtf8.bytes('a\\uFFFD')", "61 ef bf bd");
        // A surrogate pair is one code point, whose UTF-8 is four bytes.
        expect_eval(lock, ctx, "wtf8.bytes('\\uD83D\\uDE00')", "f0 9f 98 80");
    });
}

#[test]
fn values_convert_with_to_string() {
    with_wtf8(|lock, ctx| {
        expect_eval(lock, ctx, "wtf8.bytes(42)", "34 32");
        expect_eval(
            lock,
            ctx,
            "wtf8.bytes({ toString() { return '\\uD800'; } })",
            "ed a0 80",
        );
        expect_eval(
            lock,
            ctx,
            "try { wtf8.bytes(Symbol()); 'nothing' } catch (e) { e.name }",
            "TypeError",
        );
    });
}

// As C++ JSG's `NonCoercible<kj::String>`, it takes only a string, and keeps its lone surrogates.
#[test]
fn non_coercible_takes_only_a_string_as_wtf8() {
    with_wtf8(|lock, ctx| {
        expect_eval(lock, ctx, "wtf8.strictBytes('a\\uD800')", "61 ed a0 80");
        for value in ["42", "null", "{ toString() { return 'a'; } }"] {
            let code =
                format!("try {{ wtf8.strictBytes({value}); 'nothing' }} catch (e) {{ e.name }}");
            expect_eval(lock, ctx, &code, "TypeError");
        }
    });
}

// As C++ JSG's wildcard property takes its name as a `kj::String`, the name keeps its lone
// surrogates and ends at its first NUL, whether the method takes it owned or borrowed.
#[test]
fn wildcard_property_names_are_wtf8() {
    with_wtf8(|lock, ctx| {
        for object in ["names", "nameRefs"] {
            expect_eval(lock, ctx, &format!("{object}['a\\uD800']"), "61 ed a0 80");
            expect_eval(lock, ctx, &format!("{object}['a\\uFFFD']"), "61 ef bf bd");
            expect_eval(lock, ctx, &format!("{object}['a\\0\\uD800']"), "61");
            expect_eval(lock, ctx, &format!("String({object}.then)"), "undefined");
        }
    });
}

// A caller can append a NUL, as kj::String has, without the `Vec` doubling its capacity.
#[test]
fn converted_bytes_have_a_spare_byte() {
    with_wtf8(|lock, ctx| {
        for value in ["''", "'abc'", "'a\\uD800'", "'x'.repeat(4096)"] {
            let code = format!("String(wtf8.hasSpareByte({value}))");
            expect_eval(lock, ctx, &code, "true");
        }
    });
}

#[test]
fn a_dict_with_wtf8_keys_finds_and_iterates_by_bytes() {
    with_wtf8(|lock, ctx| {
        expect_eval(
            lock,
            ctx,
            "wtf8.find({ 'a\\uD800': 1, 'a\\uFFFD': 2 }, 'a\\uFFFD')",
            "2:61 ed a0 80,61 ef bf bd",
        );
        expect_eval(lock, ctx, "wtf8.find({ a: 1 }, 'a\\uD800')", "none:61");
    });
}

// A key's property name is its WTF-8, decoded by V8 as C++ JSG creates a string from a kj::String.
#[test]
fn dict_keys_to_js_decode_as_utf8() {
    with_wtf8(|lock, ctx| {
        expect_eval(
            lock,
            ctx,
            "JSON.stringify(Object.keys(wtf8.echoDict({ 'a\\uD800': 1, b: 2 })))",
            "[\"a\u{FFFD}\u{FFFD}\u{FFFD}\",\"b\"]",
        );
    });
}

// As C++ JSG builds the message from the key's WTF-8 as a C string, the name ends at a NUL, with
// either key type.
#[test]
fn dict_errors_end_the_key_at_a_nul() {
    with_wtf8(|lock, ctx| {
        for method in ["lengths", "stringLengths"] {
            let code = format!(
                "try {{ wtf8.{method}({{ 'a\\0b': 2 }}); 'nothing' }} catch (e) {{ e.message }}"
            );
            expect_eval(
                lock,
                ctx,
                &code,
                "Incorrect type for map entry 'a': the provided value is not of type 'Array'.",
            );
        }
    });
}

// As C++ JSG creates a string from a kj::String, V8 decodes each byte of a lone surrogate as
// U+FFFD.
#[test]
fn to_js_decodes_as_utf8() {
    with_wtf8(|lock, ctx| {
        expect_eval(
            lock,
            ctx,
            "wtf8.echo('a\\u00e9\\uD83D\\uDE00')",
            "a\u{e9}\u{1F600}",
        );
        expect_eval(
            lock,
            ctx,
            "wtf8.echo('a\\uD800') === 'a\\uFFFD\\uFFFD\\uFFFD' ? 'yes' : 'no'",
            "yes",
        );
    });
}

#[test]
fn dict_keys_that_differ_in_a_lone_surrogate_stay_different() {
    with_wtf8(|lock, ctx| {
        expect_eval(
            lock,
            ctx,
            "wtf8.keys({ 'a\\uD800': 1, 'a\\uFFFD': 2 })",
            "61 ed a0 80=1,61 ef bf bd=2",
        );
        expect_eval(lock, ctx, "JSON.stringify(wtf8.make())", "{\"a\":1}");
    });
}

// The error names the key as C++ JSG's does, with either key type: its WTF-8 decoded by V8.
#[test]
fn dict_errors_name_the_key_as_cpp_does() {
    with_wtf8(|lock, ctx| {
        for method in ["lengths", "stringLengths"] {
            let code = format!(
                "try {{ wtf8.{method}({{ 'a\\uD800': 2 }}); 'nothing' }} catch (e) {{ e.message }}"
            );
            expect_eval(
                lock,
                ctx,
                &code,
                "Incorrect type for map entry 'a\u{FFFD}\u{FFFD}\u{FFFD}': the provided value is \
                 not of type 'Array'.",
            );
        }
    });
}
