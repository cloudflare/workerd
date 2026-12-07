// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

fn request(version: Version, specifier: &str) -> Request {
    Request {
        version,
        import_type: ImportType::Require,
        specifier: specifier.as_bytes().to_vec(),
        raw_specifier: Some(b"./module.js".to_vec()),
        referrer: b"/worker.js".to_vec(),
        attributes: vec![(b"type".to_vec(), b"json".to_vec())],
    }
}

/// Runs `f` on the module in `bytes`.
fn with_module<R>(bytes: &[u8], f: impl FnOnce(module::Reader<'_>) -> R) -> R {
    let mut slice = bytes;
    let message = capnp::serialize::read_message_from_flat_slice(
        &mut slice,
        capnp::message::ReaderOptions::new(),
    )
    .unwrap();
    f(message.get_root::<module::Reader<'_>>().unwrap())
}

fn which(body: &[u8]) -> String {
    let module = decode_module(body, b"a").unwrap();
    with_module(&module, |m| {
        match m.which().unwrap() {
            module::EsModule(_) => "esModule",
            module::CommonJsModule(_) => "commonJsModule",
            module::Text(_) => "text",
            module::Data(_) => "data",
            module::Wasm(_) => "wasm",
            module::Json(_) => "json",
            module::Obsolete(_) => "obsolete",
            module::PythonModule(_) => "pythonModule",
            module::ObsoletePythonRequirement(_) => "obsoletePythonRequirement",
            module::Bundled(_) => "bundled",
        }
        .to_owned()
    })
}

#[test]
fn v1_is_a_get_with_the_details_in_the_query() {
    let http = encode(&request(Version::V1, "/module.js"));
    assert_eq!(http.method, http::Method::GET);
    assert_eq!(
        http.target,
        "/?specifier=%2Fmodule.js&referrer=%2Fworker.js&rawSpecifier=.%2Fmodule.js"
    );
    assert_eq!(http.resolve_method, Some("require"));
    assert_eq!(http.body, None);
    assert_eq!(http.expected_name, b"module.js");
}

#[test]
fn v1_sends_an_absent_raw_specifier_as_empty() {
    let mut req = request(Version::V1, "/module.js");
    req.raw_specifier = None;
    let http = encode(&req);
    assert!(http.target.ends_with("&rawSpecifier="), "{}", http.target);
}

#[test]
fn v1_sends_only_the_last_segment_of_a_builtin() {
    for (specifier, sent) in [
        ("/bundle/node:fs", "node%3Afs"),
        ("/cloudflare:sockets", "cloudflare%3Asockets"),
        ("/a/workerd:x", "workerd%3Ax"),
    ] {
        let http = encode(&request(Version::V1, specifier));
        assert!(
            http.target.starts_with(&format!("/?specifier={sent}&")),
            "{}",
            http.target
        );
        assert_eq!(
            http.expected_name,
            specifier.rsplit('/').next().unwrap().as_bytes()
        );
    }
}

#[test]
fn www_form_matches_kj() {
    assert_eq!(www_form(b"aZ09-_.*"), "aZ09-_.*");
    assert_eq!(www_form(b"a b"), "a+b");
    assert_eq!(
        www_form(b"~!'()/?&=+%"),
        "%7E%21%27%28%29%2F%3F%26%3D%2B%25"
    );
    assert_eq!(www_form("é".as_bytes()), "%C3%A9");
    assert_eq!(www_form(b"\xff\x00"), "%FF%00");
}

#[test]
fn v2_is_a_post_with_a_json_body() {
    let mut req = request(Version::V2, "file:///bundle/text.txt");
    req.import_type = ImportType::Internal;
    let http = encode(&req);
    assert_eq!(http.method, http::Method::POST);
    assert_eq!(http.target, "/");
    assert_eq!(http.resolve_method, None);
    assert_eq!(
        http.body.as_deref(),
        Some(
            br#"{"type":"internal","specifier":"file:///bundle/text.txt","rawSpecifier":"./module.js","referrer":"/worker.js","attributes":[{"name":"type","value":"json"}]}"#
                .as_slice()
        )
    );
    assert_eq!(http.expected_name, b"file:///bundle/text.txt");
}

#[test]
fn v2_leaves_out_what_is_absent() {
    let mut req = request(Version::V2, "file:///a.js");
    req.import_type = ImportType::Import;
    req.raw_specifier = None;
    req.attributes.clear();
    let http = encode(&req);
    assert_eq!(
        http.body.as_deref(),
        Some(br#"{"type":"import","specifier":"file:///a.js","referrer":"/worker.js"}"#.as_slice())
    );
}

#[test]
fn v2_writes_every_attribute_in_order() {
    let mut req = request(Version::V2, "a");
    req.attributes.push((b"x".to_vec(), b"y".to_vec()));
    let http = encode(&req);
    let body = String::from_utf8(http.body.unwrap()).unwrap();
    assert!(
        body.ends_with(
            r#""attributes":[{"name":"type","value":"json"},{"name":"x","value":"y"}]}"#
        ),
        "{body}"
    );
}

#[test]
fn decodes_each_module_type() {
    let module = decode_module(br#"{"esModule":"export default 1;"}"#, b"a.js").unwrap();
    with_module(&module, |m| {
        assert_eq!(m.get_name().unwrap(), "a.js");
        assert!(matches!(m.which().unwrap(), module::EsModule(Ok(s)) if s == "export default 1;"));
    });
    for kind in [
        "commonJsModule",
        "text",
        "json",
        "obsolete",
        "pythonModule",
        "obsoletePythonRequirement",
        "bundled",
    ] {
        assert_eq!(which(format!(r#"{{"{kind}":"x"}}"#).as_bytes()), kind);
    }

    let module = decode_module(br#"{"data":[0,1,127,255]}"#, b"a").unwrap();
    with_module(&module, |m| {
        assert!(matches!(m.which().unwrap(), module::Data(Ok(d)) if d == [0, 1, 127, 255]));
    });
    let module = decode_module(br#"{"wasm":[0,97,115,109]}"#, b"a").unwrap();
    with_module(&module, |m| {
        assert!(matches!(m.which().unwrap(), module::Wasm(Ok(d)) if d == b"\0asm"));
    });

    let module =
        decode_module(br#"{"commonJsModule":"x","namedExports":["a","b"]}"#, b"a").unwrap();
    with_module(&module, |m| {
        let names: Vec<_> = m
            .get_named_exports()
            .unwrap()
            .iter()
            .map(|n| n.unwrap().to_string().unwrap())
            .collect();
        assert_eq!(names, ["a", "b"]);
    });
}

#[test]
fn text_is_bytes() {
    let module = decode_module(b"{\"text\":\"\xff\\ud800\"}", b"a").unwrap();
    with_module(&module, |m| {
        assert!(
            matches!(m.which().unwrap(), module::Text(Ok(s)) if s.as_bytes() == b"\xff\xed\xa0\x80")
        );
    });
}

#[test]
fn of_two_union_members_the_last_wins() {
    assert_eq!(which(br#"{"text":"t","esModule":"e"}"#), "esModule");
    assert_eq!(which(br#"{"esModule":"e","text":"t"}"#), "text");
}

#[test]
fn unknown_and_null_members_are_ignored() {
    let module = decode_module(
        br#"{"future":{"x":[1]},"name":null,"esModule":"e","text":null}"#,
        b"a",
    )
    .unwrap();
    with_module(&module, |m| {
        assert_eq!(m.get_name().unwrap(), "a");
        assert!(matches!(m.which().unwrap(), module::EsModule(_)));
    });
}

#[test]
fn a_matching_name_is_accepted_and_another_rejected() {
    assert!(decode_module(br#"{"name":"a","text":"t"}"#, b"a").is_ok());
    assert_eq!(
        decode_module(br#"{"name":"b","text":"t"}"#, b"a"),
        Err(DecodeError::NameMismatch {
            name: b"b".to_vec()
        })
    );
    assert!(decode_module(br#"{"name":"","text":"t"}"#, b"a").is_err());
    // The last of two names counts.
    assert!(decode_module(br#"{"name":"b","name":"a","text":"t"}"#, b"a").is_ok());
}

#[test]
fn malformed_modules_are_rejected() {
    for body in [
        &b"{"[..],
        b"[]",
        b"\"text\"",
        br#"{"text":1}"#,
        br#"{"data":"AAEC"}"#,
        // Out of range for a byte. `JsonCodec` checks the range with `byte(x) == x`, which is
        // undefined behavior for these, and its optimized builds accept them.
        br#"{"data":[256]}"#,
        br#"{"data":[1.5]}"#,
        br#"{"data":[-1]}"#,
        br#"{"data":["1"]}"#,
        br#"{"namedExports":"a"}"#,
        br#"{"namedExports":[1]}"#,
        br#"{"namedExports":[null]}"#,
    ] {
        assert!(
            decode_module(body, b"a").is_err(),
            "{}",
            String::from_utf8_lossy(body)
        );
    }
}

#[test]
fn whole_floats_are_bytes() {
    let module = decode_module(br#"{"data":[1.0,2e0,-0]}"#, b"a").unwrap();
    with_module(&module, |m| {
        assert!(matches!(m.which().unwrap(), module::Data(Ok(d)) if d == [1, 2, 0]));
    });
}

/// A specifier, raw specifier and referrer, and the target and name expected for them.
type V1Case = (
    &'static [u8],
    &'static [u8],
    &'static [u8],
    &'static str,
    &'static [u8],
);

#[test]
fn v1_targets_are_written_as_kj_url_writes_them() {
    // An empty raw specifier is absent.
    let cases: &[V1Case] = &[
        (
            b"/module.js",
            b"./module.js",
            b"/worker.js",
            "/?specifier=%2Fmodule.js&referrer=%2Fworker.js&rawSpecifier=.%2Fmodule.js",
            b"module.js",
        ),
        (
            b"/module.js",
            b"",
            b"",
            "/?specifier=%2Fmodule.js&referrer=&rawSpecifier=",
            b"module.js",
        ),
        (
            b"module.js",
            b"a b+c&d=e?f#g%h",
            b"/dir/worker.js",
            "/?specifier=module.js&referrer=%2Fdir%2Fworker.js&rawSpecifier=a+b%2Bc%26d%3De%3Ff%23g%25h",
            b"module.js",
        ),
        (
            b"/bundle/node:fs",
            b"node:fs",
            b"/worker.js",
            "/?specifier=node%3Afs&referrer=%2Fworker.js&rawSpecifier=node%3Afs",
            b"node:fs",
        ),
        (
            b"/cloudflare:sockets",
            b"cloudflare:sockets",
            b"/w.js",
            "/?specifier=cloudflare%3Asockets&referrer=%2Fw.js&rawSpecifier=cloudflare%3Asockets",
            b"cloudflare:sockets",
        ),
        (
            b"/a/workerd:x",
            b"",
            b"/w.js",
            "/?specifier=workerd%3Ax&referrer=%2Fw.js&rawSpecifier=",
            b"workerd:x",
        ),
        (
            b"node:fs",
            b"",
            b"",
            "/?specifier=node%3Afs&referrer=&rawSpecifier=",
            b"node:fs",
        ),
        (
            b"/polyfills/node:grow/x",
            b"",
            b"",
            "/?specifier=%2Fpolyfills%2Fnode%3Agrow%2Fx&referrer=&rawSpecifier=",
            b"polyfills/node:grow/x",
        ),
        (
            b"/caf\xc3\xa9/\xff\x01~!*'()",
            b"\t\n",
            b"/\x7f",
            "/?specifier=%2Fcaf%C3%A9%2F%FF%01%7E%21*%27%28%29&referrer=%2F%7F&rawSpecifier=%09%0A",
            b"caf\xc3\xa9/\xff\x01~!*'()",
        ),
    ];
    for &(specifier, raw, referrer, target, name) in cases {
        let http = encode(&Request {
            version: Version::V1,
            import_type: ImportType::Import,
            specifier: specifier.to_vec(),
            raw_specifier: (!raw.is_empty()).then(|| raw.to_vec()),
            referrer: referrer.to_vec(),
            attributes: Vec::new(),
        });
        assert_eq!(http.target, target);
        assert_eq!(http.expected_name, name, "{target}");
    }
}

/// The names of the fields of the struct `T`, in schema order.
fn field_names<T: capnp::introspect::Introspect>() -> Vec<String> {
    let capnp::introspect::TypeVariant::Struct(raw) = T::introspect().which() else {
        panic!("not a struct");
    };
    capnp::schema::StructSchema::new(raw)
        .get_fields()
        .unwrap()
        .iter()
        .map(|field| field.get_proto().get_name().unwrap().to_string().unwrap())
        .collect()
}

#[test]
fn v2_writes_every_field_of_the_schema() {
    // A request with every field set has a member for each field of `FallbackServiceRequest` and
    // of its `Attribute`, so a field the schema gains fails here until `encode_v2` writes it.
    use workerd_capnp::fallback_service_request;
    let mut req = request(Version::V2, "file:///a.js");
    req.import_type = ImportType::Import;
    let body: serde_json::Value = serde_json::from_slice(&encode(&req).body.unwrap()).unwrap();
    let keys = |value: &serde_json::Value| {
        let mut keys: Vec<String> = value.as_object().unwrap().keys().cloned().collect();
        keys.sort();
        keys
    };
    let sorted = |mut names: Vec<String>| {
        names.sort();
        names
    };
    assert_eq!(
        keys(&body),
        sorted(field_names::<fallback_service_request::Owned>())
    );
    assert_eq!(
        keys(&body["attributes"][0]),
        sorted(field_names::<fallback_service_request::attribute::Owned>())
    );
}

/// A specifier, raw specifier, referrer and attributes, and the body expected for them.
type V2Case = (
    &'static [u8],
    &'static [u8],
    &'static [u8],
    &'static [(&'static [u8], &'static [u8])],
    &'static [u8],
);

#[test]
fn v2_bodies_are_written_as_json_codec_writes_them() {
    // Escapes, bytes that are not UTF-8 (written as they are), and several attributes in order,
    // with a repeated name and empty names and values. An empty raw specifier is absent.
    let cases: &[V2Case] = &[
        (
            b"file:///bundle/a.js",
            b"./a.js",
            b"file:///bundle/worker.js",
            &[(b"type", b"json")],
            br#"{"type":"import","specifier":"file:///bundle/a.js","rawSpecifier":"./a.js","referrer":"file:///bundle/worker.js","attributes":[{"name":"type","value":"json"}]}"#,
        ),
        (
            b"file:///bundle/a.js",
            b"",
            b"file:///bundle/worker.js",
            &[],
            br#"{"type":"import","specifier":"file:///bundle/a.js","referrer":"file:///bundle/worker.js"}"#,
        ),
        (
            b"file:///\"quoted\"\\back",
            b"\x08\x0c\n\r\t",
            b"\x01\x1f\x7f",
            &[(b"type", b"text")],
            b"{\"type\":\"import\",\"specifier\":\"file:///\\\"quoted\\\"\\\\back\",\"rawSpecifier\":\"\\b\\f\\n\\r\\t\",\"referrer\":\"\\u0001\\u001f\x7f\",\"attributes\":[{\"name\":\"type\",\"value\":\"text\"}]}",
        ),
        (
            b"file:///caf\xc3\xa9/\xff/\xed\xa0\x80",
            b"/",
            b"</script>",
            &[(b"type", b"\xe2\x82\xac")],
            b"{\"type\":\"import\",\"specifier\":\"file:///caf\xc3\xa9/\xff/\xed\xa0\x80\",\"rawSpecifier\":\"/\",\"referrer\":\"</script>\",\"attributes\":[{\"name\":\"type\",\"value\":\"\xe2\x82\xac\"}]}",
        ),
        (
            b"file:///bundle/a.js",
            b"./a.js",
            b"file:///bundle/worker.js",
            &[
                (b"type", b"json"),
                (b"x", b"y"),
                (b"", b""),
                (b"type", b"\"\\\n"),
            ],
            b"{\"type\":\"import\",\"specifier\":\"file:///bundle/a.js\",\"rawSpecifier\":\"./a.js\",\"referrer\":\"file:///bundle/worker.js\",\"attributes\":[{\"name\":\"type\",\"value\":\"json\"},{\"name\":\"x\",\"value\":\"y\"},{\"name\":\"\",\"value\":\"\"},{\"name\":\"type\",\"value\":\"\\\"\\\\\\n\"}]}",
        ),
    ];
    for &(specifier, raw, referrer, attributes, body) in cases {
        let http = encode(&Request {
            version: Version::V2,
            import_type: ImportType::Import,
            specifier: specifier.to_vec(),
            raw_specifier: (!raw.is_empty()).then(|| raw.to_vec()),
            referrer: referrer.to_vec(),
            attributes: attributes
                .iter()
                .map(|&(name, value)| (name.to_vec(), value.to_vec()))
                .collect(),
        });
        assert_eq!(
            http.body.as_deref(),
            Some(body),
            "{}",
            String::from_utf8_lossy(body)
        );
        assert_eq!(http.expected_name, specifier);
    }
}

/// `b` as printable ASCII, escaped as `[u8]::escape_ascii()` escapes it.
fn esc(b: &[u8]) -> String {
    b.escape_ascii().to_string()
}

/// The module `body` decodes to for the name "a", or `None` if it is rejected: the kind of module,
/// then `:` and its content if that is set, then `exports:` and the named exports (`none` if they
/// are not set).
fn describe(body: &[u8]) -> Option<String> {
    let module = decode_module(body, b"a").ok()?;
    Some(with_module(&module, |m| {
        assert_eq!(m.get_name().unwrap(), "a");
        let text = |kind: &str, set: bool, t: capnp::text::Reader<'_>| {
            if set {
                format!("{kind}:{}", esc(t.as_bytes()))
            } else {
                kind.to_owned()
            }
        };
        let data = |kind: &str, set: bool, d: &[u8]| {
            if set {
                format!("{kind}:{d:?}")
            } else {
                kind.to_owned()
            }
        };
        let content = match m.which().unwrap() {
            module::EsModule(t) => text("esModule", m.has_es_module(), t.unwrap()),
            module::CommonJsModule(t) => {
                text("commonJsModule", m.has_common_js_module(), t.unwrap())
            }
            module::Text(t) => text("text", m.has_text(), t.unwrap()),
            module::Data(d) => data("data", m.has_data(), d.unwrap()),
            module::Wasm(d) => data("wasm", m.has_wasm(), d.unwrap()),
            module::Json(t) => text("json", m.has_json(), t.unwrap()),
            module::Obsolete(t) => text("obsolete", m.has_obsolete(), t.unwrap()),
            module::PythonModule(t) => text("pythonModule", m.has_python_module(), t.unwrap()),
            module::ObsoletePythonRequirement(t) => text(
                "obsoletePythonRequirement",
                m.has_obsolete_python_requirement(),
                t.unwrap(),
            ),
            module::Bundled(t) => text("bundled", m.has_bundled(), t.unwrap()),
        };
        let exports = if m.has_named_exports() {
            let names: Vec<String> = m
                .get_named_exports()
                .unwrap()
                .iter()
                .map(|n| esc(n.unwrap().as_bytes()))
                .collect();
            format!("{names:?}")
        } else {
            "none".to_owned()
        };
        format!("{content} exports:{exports}")
    }))
}

/// Bodies and the modules they decode to (see [`describe`]), or `None` for those rejected.
const MODULES: &[(&[u8], Option<&str>)] = &[
    (
        br#"{"esModule":"export default 1;"}"#,
        Some("esModule:export default 1; exports:none"),
    ),
    (
        br#"{"commonJsModule":"module.exports = 1","namedExports":["a","b"]}"#,
        Some(r#"commonJsModule:module.exports = 1 exports:["a", "b"]"#),
    ),
    (br#"{"text":"t"}"#, Some("text:t exports:none")),
    (
        br#"{"data":[0,1,127,255]}"#,
        Some("data:[0, 1, 127, 255] exports:none"),
    ),
    (
        br#"{"wasm":[0,97,115,109,1,0,0,0]}"#,
        Some("wasm:[0, 97, 115, 109, 1, 0, 0, 0] exports:none"),
    ),
    (
        br#"{"json":"{\"answer\":42}"}"#,
        Some(r#"json:{\"answer\":42} exports:none"#),
    ),
    (br#"{"obsolete":"o"}"#, Some("obsolete:o exports:none")),
    (
        br#"{"pythonModule":"x = 1"}"#,
        Some("pythonModule:x = 1 exports:none"),
    ),
    (
        br#"{"obsoletePythonRequirement":"r"}"#,
        Some("obsoletePythonRequirement:r exports:none"),
    ),
    (br#"{"bundled":"b"}"#, Some("bundled:b exports:none")),
    (b"{}", Some("esModule exports:none")),
    (br#"{"name":"a","text":"t"}"#, Some("text:t exports:none")),
    (br#"{"name":"b","text":"t"}"#, None),
    (br#"{"name":"","text":"t"}"#, None),
    (
        br#"{"name":"b","name":"a","text":"t"}"#,
        Some("text:t exports:none"),
    ),
    (br#"{"name":null,"text":"t"}"#, Some("text:t exports:none")),
    (
        br#"{"text":"t","esModule":"e"}"#,
        Some("esModule:e exports:none"),
    ),
    (
        br#"{"esModule":"e","text":"t"}"#,
        Some("text:t exports:none"),
    ),
    (
        br#"{"esModule":"e","text":null}"#,
        Some("esModule:e exports:none"),
    ),
    (
        br#"{"future":{"nested":[1,{"x":null}]},"text":"t"}"#,
        Some("text:t exports:none"),
    ),
    (
        br#"{"namedExports":null,"commonJsModule":"c"}"#,
        Some("commonJsModule:c exports:none"),
    ),
    (
        br#"{"data":[1.0,2e0,-0,1.,1.e1]}"#,
        Some("data:[1, 2, 0, 1, 10] exports:none"),
    ),
    (br#"{"data":[1.5]}"#, None),
    (br#"{"data":["1"]}"#, None),
    (br#"{"data":[null]}"#, None),
    (br#"{"data":"AAEC"}"#, None),
    (br#"{"data":[]}"#, Some("data:[] exports:none")),
    (br#"{"text":1}"#, None),
    (br#"{"text":true}"#, None),
    (br#"{"text":["t"]}"#, None),
    (br#"{"namedExports":"a"}"#, None),
    (br#"{"namedExports":[1]}"#, None),
    (br#"{"namedExports":[null]}"#, None),
    (b"[]", None),
    (br#""text""#, None),
    (b"null", None),
    (b"1", None),
    (
        "{\"text\":\"Aé€\\ud800😀\\u0000\"}".as_bytes(),
        Some(r"text:A\xc3\xa9\xe2\x82\xac\xed\xa0\x80\xf0\x9f\x98\x80\x00 exports:none"),
    ),
    (
        br#"{"text":"\"\\\/\b\f\n\r\t"}"#,
        Some(r#"text:\"\\/\x08\x0c\n\r\t exports:none"#),
    ),
    (
        b"{\"text\":\"\xff\xfe raw\"}",
        Some(r"text:\xff\xfe raw exports:none"),
    ),
    (
        b"{\"text\":\"tab\there\x01\"}",
        Some(r"text:tab\there\x01 exports:none"),
    ),
    (br#"{"text":"\u12g4"}"#, None),
    (br#"{"text":"\u12"}"#, None),
    (br#"{"text":"\x"}"#, None),
    (br#"{"text":"unterminated"#, None),
    (
        b" \t\r\n{ \"text\" : \"t\" } \t\r\n",
        Some("text:t exports:none"),
    ),
    (b"\x0c{\"text\":\"t\"}", None),
    (br#"{"text":"t"} {}"#, None),
    (br#"{"text":"t",}"#, None),
    (br#"{"text":"t" "esModule":"e"}"#, None),
    (br#"{text:"t"}"#, None),
    (br#"{"a":[1,]}"#, None),
    (br#"{"a":[1 2]}"#, None),
    (br#"{"a":01}"#, None),
    (br#"{"a":1e}"#, None),
    (br#"{"a":-}"#, None),
    (br#"{"a":.5}"#, None),
    (br#"{"a":1e400}"#, Some("esModule exports:none")),
    (br#"{"a":nul}"#, None),
    (b"{", None),
    (b"", None),
    (b"   ", None),
    (b"{\"text\":\"t\"}\0garbage", Some("text:t exports:none")),
    (b"{\"text\":\"a\0b\"}", None),
    (b"\0{\"text\":\"t\"}", None),
];

#[test]
fn modules_are_read_as_json_codec_reads_them() {
    for &(body, expected) in MODULES {
        assert_eq!(
            describe(body).as_deref(),
            expected,
            "{}",
            body.escape_ascii()
        );
    }

    // At most 64 levels of nesting.
    let deep = |n: usize| {
        format!(
            r#"{{"future":{}{},"text":"t"}}"#,
            "[".repeat(n - 1),
            "]".repeat(n - 1)
        )
    };
    assert_eq!(
        describe(deep(64).as_bytes()).as_deref(),
        Some("text:t exports:none")
    );
    assert_eq!(describe(deep(65).as_bytes()), None);
}
