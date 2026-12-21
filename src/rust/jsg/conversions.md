# Rust JSG type conversions

How Rust types convert to and from JavaScript values, including rest parameters, arrays,
typed arrays, `ArrayBuffer`s and `#[jsg_oneof]` unions.

## Type Conversions

The module docs of `wrappable.rs` list every Rust type that converts to or from JavaScript, and
how. Most convert both ways. `&[T]` converts only from JavaScript, so it can be a method parameter
but not a return value. A number is an `f64`, which converts like C++ JSG's `double`: to a number,
and from any value with JavaScript's `ToNumber`. An `f32` converts only to JavaScript. A number
that stays on the V8 heap is a `v8::Local<'s, v8::Number>`, which accepts only a number. A
`String` converts from any value with `ToString`, copying it out of the V8 heap. It is a Web IDL
`USVString`: each lone UTF-16 surrogate becomes one U+FFFD. C++ JSG's `kj::String` differs here: it
keeps a lone surrogate as its three WTF-8 bytes, which read back in JavaScript as three U+FFFD, so
`'\ud800x'` returns from C++ as `'\ufffd\ufffd\ufffdx'` and from Rust as `'\ufffdx'`. A
`jsg::Wtf8String` converts as C++ JSG's `kj::String` does, keeping a lone surrogate as its three
WTF-8 bytes, for a port that must match C++ there; `to_string_lossy()` reads it as a `str`. It
can be wrapped in `NonCoercible<T>`, as C++ JSG's `NonCoercible<kj::String>` is, and a wildcard
property can take its name as one, as C++ JSG's takes a `kj::String`. A `jsg::JsString<'s>`
parameter performs the same coercion without copying or decoding the string, like C++ JSG's
`jsg::JsString`. It preserves lone UTF-16 surrogates and returns to JavaScript unchanged. It dereferences to `v8::Local<'s, v8::String>` for string operations, and converts to
and from that handle with `From`/`Into`. Like the handle, it cannot outlive its scope. For an
explicit coercion of a `v8::Local<'s, v8::Value>`, call `to_js_string(lock)`.

Integers convert like C++ JSG's. `u8`, `u16`, `u32`, `i8`, `i16` and `i32` convert to a number,
and from a value converted to a number, which is truncated toward zero and must then be in range,
as Web IDL's `[EnforceRange]` does, so a fraction just past a range limit (`255.5` or `-0.5` for
`u8`) converts (see the module docs of `wrappable.rs`). `i64` and `u64` convert to a `BigInt`, like
`int64_t` and `uint64_t`, and from a `BigInt` that fits, or any other value converted to a number,
which must be finite and in range before it truncates toward zero. An integer that stays on the V8
heap is a `v8::Local<'s, v8::Int32>`, `v8::Uint32` or `v8::Integer` (either), which accepts only
an integral number in that range, as `v8::Local<v8::Number>` accepts only a number.
`Local<Value>::int32_value`, `uint32_value` and `integer_value` convert any value with
JavaScript's `ToInt32`, `ToUint32` and `ToInteger`, as the V8 methods of those names do.

Like C++ JSG's `kj::Date`, `SystemTime` converts to a `Date` of the milliseconds since the epoch,
truncated toward zero, and from a `Date` or a number of milliseconds within the range of `kj::Date`.

`jsg::Dict<V>` is C++ JSG's `jsg::Dict<V>`, Web IDL's `record<DOMString, V>`: a plain object used as
a map from strings to values. It holds its entries in order, in a `Vec<(K, V)>`. The key type `K` is
`String` unless given; `jsg::Dict<V, jsg::Wtf8String>` keeps lone surrogates in its keys, as C++
JSG's `kj::String` keys do. Its `find()` takes a key's bytes, and `iter()` yields the keys as
`Wtf8String`s. From JavaScript, it takes any object other than an array, and reads its own
enumerable properties that are not symbols, as `Object.keys()` lists them; a value that is not a `V`
is a `TypeError` naming its key. To JavaScript, it is a new plain object with each entry as an own
data property (`Object::with_data_properties`), as Web IDL defines a record. C++ JSG's `DictWrapper`
sets the entries instead, so with it a setter on `Object.prototype` runs and a `__proto__` entry
replaces the prototype or is dropped; with Rust JSG, no JavaScript runs and `__proto__` is an own
property, as with `Object.fromEntries()`. `Local<Object>::keys()` and `get_by_name()` list and read
properties the same way.

### Rest parameters

`jsg::Arguments<T>`, C++ JSG's `jsg::Arguments<T>`, is a rest parameter: as the last parameter of
a `#[jsg_method]` or a `#[jsg_constructor]`, it takes every argument from its position on, each
converted to `T`.

```rust
#[jsg_method]
pub fn exec(&self, query: String, bindings: jsg::Arguments<Binding>) -> Cursor { /* ... */ }
// JS: sql.exec("SELECT ?, ?", 1, "a")  // bindings == [1, "a"]
```

- Without remaining arguments it is empty; omitting them is never an error.
- Each argument converts as a parameter of type `T` would, and a mismatch is the same
  `TypeError`, which names the rest parameter's position for every argument, as C++ JSG's does.
- It is not counted in `.length`, and a parameter after it is a compile error.
- It holds the values in a `Vec`: it dereferences to `[T]`, iterates, and `into_inner()` returns
  the `Vec`. It converts only from the arguments of a call; a JavaScript array is a `Vec<T>`.
- RTTI describes it as C++ RTTI does, without the element type, so TypeScript declares it as
  `...name: any[]`; give a precise type with a TypeScript override.

### Arrays, typed arrays and `ArrayBuffer`s

From JavaScript, a `Vec<T>` takes an `Array`. Each element is read as C++ JSG reads it, through
the prototype chain, so a hole reads as `undefined` unless the prototype has a property at its
index. An element that is not a `T` is a `TypeError` naming its index, and a `#[jsg_struct]` field
that is not of its type is one naming the field, with the messages C++ JSG gives. As C++ JSG does,
the conversion reads the array's length once and then reads each element only after the one
before it converts, so script that runs during it, such as an element's getter or `valueOf`, sees
the elements before it converted and none after it read: an element it removes reads as a hole
does, one it appends is not converted, and when an element fails to convert, no later element's
getter has run.

A `Vec<T>` converts to a JavaScript `Array` of the converted elements, numbers included:
`vec![1u8, 2, 3].to_js(lock)` makes `[1, 2, 3]`, and a `Vec<i64>` makes an `Array` of `BigInt`s.
A typed array or an `ArrayBuffer` is an explicit conversion of a slice:

```rust
use jsg::ToJS;
use jsg::ToJsArrayBuffer;
use jsg::ToJsTypedArray;

let bytes: Vec<u8> = encode(input);
let typed: v8::Local<v8::Uint8Array> = bytes.to_js_typed_array(lock); // Uint8Array
let buffer: v8::Local<v8::ArrayBuffer> = bytes.to_js_array_buffer(lock); // ArrayBuffer
let array: v8::Local<v8::Value> = bytes.to_js(lock)?; // Array of numbers
```

`to_js_typed_array` makes the typed array of the element type, from `Uint8Array` for `[u8]` to
`BigUint64Array` for `[u64]`. `to_js_array_buffer` makes an `ArrayBuffer` holding the bytes, which
is what C++ JSG returns for a `kj::Array<kj::byte>`; only `[u8]` has it. A method returns the
handle, and so takes `lock: &mut Lock<'s>` and names the scope:

```rust
#[jsg_method]
pub fn digest<'s>(
    &self,
    lock: &mut jsg::Lock<'s>,
    data: v8::Local<'s, v8::Uint8Array>,
) -> v8::Local<'s, v8::Uint8Array> {
    hash(data.as_slice(lock)).to_js_typed_array(lock)
}
```

From JavaScript, a `Vec<T>` or `&[T]` parameter reads an `Array`. A typed array parameter is a
handle, whose `as_slice(lock)` reads its memory in place; copy it out with `to_vec()` if the
method keeps it. An `ArrayBuffer` parameter is a `v8::Local<'s, v8::ArrayBuffer>`, and a
`v8::Local<'s, v8::ArrayBufferView>` accepts any typed array or `DataView`. To return an
`ArrayBuffer` of bytes computed in Rust, call `to_js_array_buffer(lock)` on them; to fill one in
place, allocate it with `ArrayBuffer::new_zeroed_with` and view it with `Uint8Array::from_buffer`.

To port a C++ JSG signature:

| C++ JSG | Rust JSG |
| --- | --- |
| `kj::Array<kj::byte>` returned | `jsg::Bytes`, or `v8::Local<'s, v8::ArrayBuffer>` from `to_js_array_buffer`; both copy through the infallible `ArrayBuffer::new`, so for output a Worker sized return `v8::ArrayBuffer::try_new`, which throws a `RangeError` as C++'s `allocBackingStore()` does |
| `kj::Array<kj::byte>` or `kj::Array<const kj::byte>` parameter | `jsg::Bytes`: it takes what C++ JSG takes, and reads the bytes when Rust reads them (`to_vec(lock)`, `into_vec(lock)`), under the lock of the isolate it was converted in, as `asBytes()` views them; a resizable or immutable buffer's bytes are copied at conversion |
| `jsg::JsBufferSource` | `jsg::BufferSource`: an `ArrayBuffer` or a view of one, borrowed; `with_bytes()` reads it, copying shared memory first |
| `v8::Local<v8::Uint8Array>` returned | `v8::Local<'s, v8::Uint8Array>`, from `to_js_typed_array` |
| `kj::Array<T>` of other numbers returned | `Vec<T>`, an `Array` |
| `kj::Array<T>` of integers parameter | `Vec<T>` |
| `kj::Array<double>` parameter | `Vec<f64>` |
| `kj::Array<bool>` | `Vec<bool>` |
| `kj::Array<T>` of anything else | `Vec<T>` |

A `#[jsg_struct]` field converts with its `ToJS` impl like any other value, so a `Vec<u8>` field
becomes an `Array` of numbers. A `JSG_STRUCT` field of type `kj::Array<kj::byte>` or
`kj::Array<const kj::byte>` ports to a `jsg::Bytes` field.

## Union Types

To accept JavaScript values that can be one of several types, define an enum with `#[jsg_oneof]`:

```rust
use jsg_macros::jsg_oneof;

#[jsg_oneof]
#[derive(Debug, Clone)]
enum StringOrNumber {
    String(String),
    Number(f64),
}

// In a jsg_method:
pub fn process(&self, value: StringOrNumber) -> Result<String, jsg::Error> {
    match value {
        StringOrNumber::String(s) => Ok(format!("string: {}", s)),
        StringOrNumber::Number(n) => Ok(format!("number: {}", n)),
    }
}
```

A union converts a value as the equivalent `kj::OneOf<>` does in C++ JSG, following
Web IDL's union conversion. It tries its variants in passes, in declaration order
within each pass, and takes the first that converts:

1. resource types (`jsg::Rc<R>`);
2. every type that is not a string, numeric or boolean type, such as resources, arrays,
   typed arrays and structs;
3. boolean types, if the value is a boolean;
4. numeric types, if the value is a number or a `BigInt`;
5. string types;
6. numeric types;
7. boolean types.

So a value is coerced only when no variant takes it as it is, and coerced to a string
in preference to a number or boolean: `StringOrNumber` takes `true` as `"true"`, and
`null` as `"null"`. An error from a variant's conversion, such as a `Symbol` that
cannot become a string, or an exception thrown by `toString()`, is thrown rather than
trying another variant. A `NonCoercible<T>` variant, where `T` is `String`,
`jsg::Wtf8String`, `bool` or `f64`, takes part in `T`'s passes but converts only a value of
exactly that type. A variant that is itself a union takes part
in each pass with its own variants, as a nested `kj::OneOf` does.

Variants can be any type that converts from JavaScript and that a `kj::OneOf` can hold:
strings (including `jsg::JsString<'s>`), numbers, the integer types, booleans, `SystemTime`,
resources, structs, `Vec<T>`, `Dict<V>`, `Nullable<T>`, `NonCoercible<T>`, other unions, and
handles (`v8::Local<'s, T>`). Each is tried in the passes of its C++ counterpart, so a few
behave as they do in C++ rather than as their position suggests:

- `SystemTime`, like `kj::Date`, is not a numeric type, so it is tried in pass 2, where it
  also takes a number of milliseconds, before any numeric variant does.
- `Nullable<T>`, like `kj::Maybe<T>`, is tried in pass 2 whatever `T` is: it takes `null`
  and `undefined`, and converts any other value as `T` would, coercion included, including
  a [type mismatch](README.md#nullablet-and-nullorundefinedt).
- A handle takes only a value of its type, as C++ JSG's `v8::Local<T>` does:
  `v8::Local<'s, v8::String>` is a string type, but never coerces, and
  `v8::Local<'s, v8::BigInt>` is a numeric type that takes only a `BigInt`.
  `v8::Local<'s, v8::Value>` takes any value, in pass 2.

A union that holds handles takes their scope as its one lifetime parameter, and can't
outlive it:

```rust
#[jsg_oneof]
enum ObjectOrString<'s> {
    Object(jsg::v8::Local<'s, jsg::v8::Object>),
    String(String),
}
```

Like C++ JSG's `webidl::UnionTypeValidator` (`src/workerd/jsg/web-idl.h`), `#[jsg_oneof]`
rejects at compile time a union that breaks Web IDL's rules for unions, counting the
variants of nested unions and the inner types of nullable types: at most one boolean,
numeric, string, dictionary-like (struct or `Dict<V>`) and sequence-like type; at most one
nullable or struct type in all; an object handle (`v8::Local<'s, v8::Object>`) only
without resources, dictionary-like or sequence-like types; no `Option<T>` or
`LenientOption<T>`, which mark optional parameters and fields; and no type twice, counting a
`Nullable<T>` as `T` and the variants of a nested union as the union's own. A union may
have several resource types, as Web IDL allows, but not the same one in both a union and
a union nested in it.

The union traces the variant it holds, so a union with a `jsg::Rc<R>` variant can be a
resource field; one that holds handles can't. A union implements `jsg::ToJS` when every
variant does.
