use super::*;

#[test]
fn arrays_keep_their_elements_and_null_slots_in_order() {
    let mut array = AttributeArray::default();
    array.push(Some(Value::String("a".to_owned())));
    array.push(None);
    array.push(Some(Value::String("b".to_owned())));
    let mut attributes = Attributes::default();
    attributes.push("tags", array);
    attributes.push("empty", AttributeArray::default());

    let element = |value| proto::AnyValue { value };
    assert_eq!(
        attributes.into_proto(),
        vec![
            key_value(
                "tags",
                Value::Array(proto::ArrayValue {
                    values: vec![
                        element(Some(Value::String("a".to_owned()))),
                        element(None),
                        element(Some(Value::String("b".to_owned()))),
                    ],
                }),
            ),
            key_value("empty", Value::Array(proto::ArrayValue { values: vec![] })),
        ]
    );
}

#[test]
fn set_all_replaces_in_place_and_appends() {
    let mut attributes = Attributes::default();
    attributes.push("a", 1_i64);
    attributes.push("b", 2_i64);
    let mut other = Attributes::default();
    other.push("c", 3_i64);
    other.push("a", 4_i64);
    attributes.set_all(other);
    assert_eq!(
        attributes.iter().collect::<Vec<_>>(),
        vec![
            ("a", &Value::Int(4)),
            ("b", &Value::Int(2)),
            ("c", &Value::Int(3))
        ]
    );
}

#[test]
fn strings_are_truncated_between_characters() {
    let mut attributes = Attributes::default();
    attributes.push("short", "abc");
    attributes.push("long", "abcdef");
    // The two bytes of `é` straddle the limit.
    attributes.push("wide", "abcé");
    attributes.push("int", 123_456_i64);
    attributes.truncate_strings(4);
    assert_eq!(attributes.string("short"), Some("abc"));
    assert_eq!(attributes.string("long"), Some("abcd"));
    assert_eq!(attributes.string("wide"), Some("abc"));
    assert_eq!(attributes.int("int"), Some(123_456));
}
