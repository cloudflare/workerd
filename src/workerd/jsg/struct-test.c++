// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "jsg-test.h"

namespace workerd::jsg::test {
namespace {

V8System v8System;

struct SelfStruct {
  SelfRef self;
  int i;

  JSG_STRUCT(self, i);
};

struct OptionsStruct {
  Optional<kj::String> name;
  Optional<kj::OneOf<Ref<NumberBox>, Sequence<Sequence<kj::String>>, Dict<kj::String>>> headers;
  Optional<kj::Maybe<kj::OneOf<kj::String, Ref<NumberBox>>>> body;
  LenientOptional<Ref<NumberBox>> lenient;
  Optional<int> count;

  JSG_STRUCT(name, headers, body, lenient, count);

  void validate(Lock& js) {
    KJ_IF_SOME(n, name) {
      JSG_REQUIRE(n != "invalid", TypeError, "The name is invalid.");
      name = kj::str(n, "!");
    }
  }
};

// Counts how often its instances are moved.
struct MoveCounter {
  static inline uint moves = 0;

  MoveCounter() = default;
  MoveCounter(MoveCounter&&) {
    ++moves;
  }
  MoveCounter& operator=(MoveCounter&&) {
    ++moves;
    return *this;
  }
  KJ_DISALLOW_COPY(MoveCounter);

  static v8::Local<v8::Value> jsgWrap(auto& typeWrapper,
      Lock& js,
      v8::Local<v8::Context> context,
      kj::Maybe<v8::Local<v8::Object>> creator,
      MoveCounter self) {
    return js.undefined();
  }

  static kj::Maybe<MoveCounter> jsgTryUnwrap(auto& typeWrapper,
      Lock& js,
      v8::Local<v8::Context> context,
      v8::Local<v8::Value> handle,
      kj::Maybe<v8::Local<v8::Object>> parentObject) {
    kj::Maybe<MoveCounter> result;
    result.emplace();
    return result;
  }
};

struct CountedStruct {
  Optional<MoveCounter> optional;
  Optional<kj::Maybe<MoveCounter>> maybe;

  JSG_STRUCT(optional, maybe);
};

struct StructContext: public Object, public ContextGlobal {
  kj::String readTestStruct(TestStruct s) {
    return kj::str(s.str, ", ", s.num, ", ", s.box->value);
  }
  TestStruct makeTestStruct(jsg::Lock& js, kj::String str, double num, NumberBox& box) {
    return {kj::mv(str), num, js.alloc<NumberBox>(box.value)};
  }
  V8Ref<v8::Object> readSelfStruct(Lock& js, SelfStruct s) {
    KJ_ASSERT(s.i == 123);
    return kj::mv(s.self);
  }
  SelfStruct makeSelfStruct(Lock& js) {
    return {.self = {js.v8Isolate, v8::Object::New(js.v8Isolate)}, .i = 456};
  }

  static kj::String describe(OptionsStruct& options) {
    kj::Vector<kj::String> parts;
    KJ_IF_SOME(name, options.name) {
      parts.add(kj::str("name: ", name));
    }
    KJ_IF_SOME(headers, options.headers) {
      KJ_SWITCH_ONEOF(headers) {
        KJ_CASE_ONEOF(box, Ref<NumberBox>) {
          parts.add(kj::str("headers: box ", box->value));
        }
        KJ_CASE_ONEOF(pairs, Sequence<Sequence<kj::String>>) {
          parts.add(kj::str("headers: pairs ",
              kj::strArray(KJ_MAP(pair, pairs) { return kj::strArray(pair, "="); }, "&")));
        }
        KJ_CASE_ONEOF(dict, Dict<kj::String>) {
          parts.add(kj::str("headers: dict ",
              kj::strArray(KJ_MAP(f, dict.fields) { return kj::str(f.name, "=", f.value); }, "&")));
        }
      }
    }
    KJ_IF_SOME(maybeBody, options.body) {
      KJ_IF_SOME(body, maybeBody) {
        KJ_SWITCH_ONEOF(body) {
          KJ_CASE_ONEOF(string, kj::String) {
            parts.add(kj::str("body: ", string));
          }
          KJ_CASE_ONEOF(box, Ref<NumberBox>) {
            parts.add(kj::str("body: box ", box->value));
          }
        }
      } else {
        parts.add(kj::str("body: null"));
      }
    }
    KJ_IF_SOME(box, options.lenient) {
      parts.add(kj::str("lenient: box ", box->value));
    }
    KJ_IF_SOME(count, options.count) {
      parts.add(kj::str("count: ", count));
    }
    return kj::strArray(parts, ", ");
  }
  kj::String readOptions(OptionsStruct options) {
    return describe(options);
  }
  // As an API with a constructor from either its own kind of object or an options object takes it.
  kj::String readOptionalOptions(Optional<kj::OneOf<OptionsStruct, Ref<NumberBox>>> options) {
    KJ_IF_SOME(o, options) {
      KJ_SWITCH_ONEOF(o) {
        KJ_CASE_ONEOF(struct_, OptionsStruct) {
          return describe(struct_);
        }
        KJ_CASE_ONEOF(box, Ref<NumberBox>) {
          return kj::str("box ", box->value);
        }
      }
    }
    return kj::str("absent");
  }

  uint countMoves(CountedStruct counted) {
    return MoveCounter::moves;
  }
  uint countMovesOfOneOf(Optional<kj::OneOf<CountedStruct, Ref<NumberBox>>> counted) {
    return MoveCounter::moves;
  }
  void resetMoves() {
    MoveCounter::moves = 0;
  }

  JSG_RESOURCE_TYPE(StructContext) {
    JSG_NESTED_TYPE(NumberBox);
    JSG_METHOD(readTestStruct);
    JSG_METHOD(makeTestStruct);
    JSG_METHOD(readSelfStruct);
    JSG_METHOD(makeSelfStruct);
    JSG_METHOD(readOptions);
    JSG_METHOD(readOptionalOptions);
    JSG_METHOD(countMoves);
    JSG_METHOD(countMovesOfOneOf);
    JSG_METHOD(resetMoves);
  }
};
JSG_DECLARE_ISOLATE_TYPE(
    StructIsolate, StructContext, NumberBox, TestStruct, SelfStruct, OptionsStruct, CountedStruct);

KJ_TEST("structs") {
  Evaluator<StructContext, StructIsolate> e(v8System);
  e.expectEval(
      "readTestStruct({str: 'foo', num: 123, box: new NumberBox(456)})", "string", "foo, 123, 456");
  e.expectEval("var s = makeTestStruct('foo', 123, new NumberBox(456));\n"
               "[s.str, s.num, s.box.value].join(', ')",
      "string", "foo, 123, 456");

  e.expectEval("readTestStruct({str: 'foo', num: 123, box: 'wrong'})", "throws",
      "TypeError: Incorrect type for the 'box' field on 'TestStruct': the provided "
      "value is not of type 'NumberBox'.");
  e.expectEval("readTestStruct(null)", "throws",
      "TypeError: Cannot initialize TestStruct with required members from an undefined or null "
      "value.");
  e.expectEval("readTestStruct(undefined)", "throws",
      "TypeError: Cannot initialize TestStruct with required members from an undefined or null "
      "value.");

  e.expectEval(
      "JSON.stringify(readSelfStruct({i: 123, x: 'foo'}))", "string", "{\"i\":123,\"x\":\"foo\"}");
  e.expectEval("JSON.stringify(makeSelfStruct())", "string", "{\"i\":456}");
}

KJ_TEST("structs with optional members") {
  Evaluator<StructContext, StructIsolate> e(v8System);
  for (auto method: {"readOptions"_kj, "readOptionalOptions"_kj}) {
    auto expect = [&](kj::StringPtr options, kj::StringPtr expected) {
      e.expectEval(kj::str(method, "(", options, ")"), "string", expected);
    };
    auto expectThrows = [&](kj::StringPtr options, kj::StringPtr expected) {
      e.expectEval(kj::str(method, "(", options, ")"), "throws", expected);
    };

    expect("{}", "");
    expect("null", "");
    expect("{name: undefined, headers: undefined, body: undefined, count: undefined}", "");
    expect("{name: 'a', headers: {x: 1, y: '2'}, body: 'b', lenient: new NumberBox(3), count: 4}",
        "name: a!, headers: dict x=1&y=2, body: b, lenient: box 3, count: 4");
    expect("{name: null, headers: [['x', 1], ['y', 2]], body: null, lenient: null, count: null}",
        "name: null!, headers: pairs x=1&y=2, body: null, count: 0");
    expect("{headers: new NumberBox(1), body: new NumberBox(2), lenient: 'wrong'}",
        "headers: box 1, body: box 2");
    expect("{headers: {1: 'one', b: 'bee', 0: 'zero'}, body: 5}",
        "headers: dict 0=zero&1=one&b=bee, body: 5");

    // Members that are inherited, accessors, or a Proxy's.
    expect("Object.create({name: 'inherited', count: 1})", "name: inherited!, count: 1");
    expect("{get name() { return 'got'; }, __proto__: {get count() { return 2; }}}",
        "name: got!, count: 2");
    expect("new Proxy({}, {get(target, key) { return key === 'name' ? 'trapped' : undefined; }})",
        "name: trapped!");
    expect("Object.assign(() => {}, {count: 1})", "name: !, count: 1");

    expectThrows("{name: 'invalid'}", "TypeError: The name is invalid.");
    expectThrows("{name: 'a', headers: 1}",
        "TypeError: Incorrect type for the 'headers' field on 'OptionsStruct': the provided value "
        "is not of type 'NumberBox or Sequence or object'.");
    expectThrows("{name: Symbol()}", "TypeError: Cannot convert a Symbol value to a string");
    // With members already converted.
    expectThrows("{name: 'a', headers: {x: 'y'}, body: new NumberBox(1), "
                 "get count() { throw new Error('from the getter'); }}",
        "Error: from the getter");
    expectThrows("{name: 'a', headers: {x: 'y'}, body: new NumberBox(1), count: 1e10}",
        "TypeError: Value out of range. Must be between -2147483648 and 2147483647 (inclusive).");
  }
  e.expectEval("readOptionalOptions()", "string", "absent");
  e.expectEval("readOptionalOptions(undefined)", "string", "absent");
  e.expectEval("readOptionalOptions(new NumberBox(1))", "string", "box 1");
  e.expectEval("readOptions('string')", "throws",
      "TypeError: Failed to execute 'readOptions' on 'StructContext': parameter 1 is not of type "
      "'OptionsStruct'.");
  e.expectEval("readOptionalOptions('string')", "throws",
      "TypeError: Failed to execute 'readOptionalOptions' on 'StructContext': parameter 1 is not "
      "of type 'OptionsStruct or NumberBox'.");
}

KJ_TEST("a struct is built where it is returned") {
  Evaluator<StructContext, StructIsolate> e(v8System);
  auto expectMoves = [&](kj::StringPtr call, uint expected) {
    e.expectEval(kj::str("resetMoves(); ", call), "number", kj::str(expected));
  };
  // More moves than these mean that the compiler no longer builds in place what InPlace, or a wrapper
  // that returns a variable, makes.
  expectMoves("countMoves({optional: 1})", 3);
  expectMoves("countMoves({maybe: 1})", 4);
  expectMoves("countMovesOfOneOf({optional: 1})", 4);
  expectMoves("countMovesOfOneOf({maybe: 1})", 5);
}

KJ_TEST("each struct member is converted before the next is read") {
  Evaluator<StructContext, StructIsolate> e(v8System);
  e.expectEval(R"(
    const log = [];
    const value = (name, string) => ({ toString() { log.push(`convert ${name}`); return string; } });
    const members = {
      count: { valueOf() { log.push('convert count'); return 1; } },
      name: value('name', 'a'),
      body: value('body', 'b'),
      headers: { x: value('x', 'X'), y: value('y', 'Y') },
    };
    const logged = (name, object) => new Proxy(object, {
      get(target, key) {
        log.push(`get ${name}${String(key)}`);
        return target[key];
      },
      has() { log.push('has'); },
      ownKeys(target) { log.push(`keys ${name}`); return Reflect.ownKeys(target); },
      getOwnPropertyDescriptor(target, key) {
        log.push(`describe ${name}${key}`);
        return Reflect.getOwnPropertyDescriptor(target, key);
      },
    });
    members.headers = logged('headers.', members.headers);
    readOptionalOptions(logged('', members)) + '; ' + log.join(', ');
  )",
      "string",
      "name: a!, headers: dict x=X&y=Y, body: b, count: 1; "
      "get name, convert name, get headers, get headers.Symbol(Symbol.iterator), keys headers., "
      "describe headers.x, describe headers.y, get headers.x, convert x, get headers.y, convert y, "
      "get body, convert body, get lenient, get count, convert count");
}

struct ThreeStrings {
  Optional<kj::String> first;
  Optional<kj::String> second;
  Optional<kj::String> third;

  JSG_STRUCT(first, second, third);
};

struct ThreeStringsContext: public Object, public ContextGlobal {
  kj::String read(ThreeStrings s) {
    auto show = [](Optional<kj::String>& value) -> kj::StringPtr {
      KJ_IF_SOME(v, value) {
        return v;
      }
      return "-"_kj;
    };
    return kj::str(show(s.first), " ", show(s.second), " ", show(s.third));
  }

  JSG_RESOURCE_TYPE(ThreeStringsContext) {
    JSG_METHOD(read);
  }
};
JSG_DECLARE_ISOLATE_TYPE(ThreeStringsIsolate, ThreeStringsContext, ThreeStrings);

KJ_TEST("struct members are read as Get() reads them") {
  Evaluator<ThreeStringsContext, ThreeStringsIsolate> e(v8System);

  // Objects of all kinds.
  e.expectEval("read({})", "string", "- - -");
  e.expectEval("read({third: 'c', first: 'a'})", "string", "a - c");
  e.expectEval("read({first: undefined, second: 1, third: 1.5})", "string", "- 1 1.5");
  e.expectEval("read(Object.freeze({first: 'a', second: 'b'}))", "string", "a b -");
  e.expectEval("read(Object.assign(Object.create(null), {second: 'b'}))", "string", "- b -");
  e.expectEval("read(Object.create({first: 'a', second: 'b'}, {first: {value: 'own'}}))", "string",
      "own b -");
  e.expectEval("read(['a'])", "string", "- - -");
  e.expectEval("read(Object.assign([], {first: 'a'}))", "string", "a - -");
  e.expectEval("read(function() {})", "string", "- - -");
  e.expectEval("read(Object.assign(() => {}, {second: 'b'}))", "string", "- b -");
  e.expectEval("read(Object.assign(new Uint8Array(1), {second: 'b'}))", "string", "- b -");
  e.expectEval("read(new Map([['first', 'a']]))", "string", "- - -");
  e.expectEval("first = 'a'; read(globalThis)", "string", "a - -");
  e.expectEval("var o = {}; for (let i = 0; i < 2000; i++) o['p' + i] = i; o.first = 'a'; read(o)",
      "string", "a - -");
  e.expectEval(
      "var o = {first: 'a', second: 'b', third: 'c'}; delete o.second; read(o)", "string", "a - c");

  // Classes: fields, inherited getters and static members.
  e.expectEval("class A { get first() { return 'a' + this.second; } second = 'b'; }\n"
               "class B extends A { get third() { return 'c'; } second = 'd'; }\n"
               "read(new A()) + ', ' + read(new B())",
      "string", "ab b -, ad d c");
  e.expectEval("class A { static first = 'a'; static get second() { return 'b'; } }\n"
               "read(class extends A {})",
      "string", "a b -");

  // Accessors and proxies see one read per member, in order.
  e.expectEval("var log = [];\n"
               "read({\n"
               "  get third() { log.push('third'); return 'c'; },\n"
               "  get first() { log.push('first'); return {toString() { log.push('a'); }}; },\n"
               "  set second(value) {},\n"
               "});\n"
               "log.join()",
      "string", "first,a,third");
  e.expectEval("var log = [];\n"
               "var trap = (target, key, receiver) => {\n"
               "  log.push(key, receiver === object);\n"
               "  return Reflect.get(target, key, receiver);\n"
               "};\n"
               "var object = new Proxy({second: 'b'}, {get: trap});\n"
               "[read(object), log.join()].join()",
      "string", "- b -,first,true,second,true,third,true");
  e.expectEval("var log = [];\n"
               "var proto = new Proxy({}, {get(target, key) { log.push(key); }});\n"
               "[read(Object.setPrototypeOf({second: 'b'}, proto)), log.join()].join()",
      "string", "- b -,first,third");
  e.expectEval(
      "read({first: 'a', get second() { throw new Error('no'); }})", "throws", "Error: no");
}

KJ_TEST("struct members are read again after every change") {
  Evaluator<ThreeStringsContext, ThreeStringsIsolate> e(v8System);

  // Between two reads of the same object, or of two objects with the same shape.
  auto expectAfter = [&](kj::StringPtr change, kj::StringPtr expected) {
    e.expectEval(kj::str("var make = () => ({first: 'a'});\n"
                         "var object = make();\n"
                         "for (let i = 0; i < 10; i++) { read(object); read(make()); }\n",
                     change, ";\n[read(object), read(make())].join()"),
        "string", expected);
  };
  expectAfter("", "a - -,a - -");
  expectAfter("Object.prototype.second = 'P'", "a P -,a P -");
  expectAfter("Object.prototype.first = 'P'", "a - -,a - -");
  expectAfter(
      "Object.prototype.second = 'P'; read(object); delete Object.prototype.second", "a - -,a - -");
  expectAfter("Object.defineProperty(Object.prototype, 'third', {get() { return this.first; }})",
      "a - a,a - a");
  expectAfter("Object.setPrototypeOf(Object.prototype, null)", "a - -,a - -");
  expectAfter("object.second = 'b'", "a b -,a - -");
  expectAfter("object.first = 'z'", "z - -,a - -");
  expectAfter("delete object.first", "- - -,a - -");
  expectAfter("Object.defineProperty(object, 'first', {get() { return 'got'; }})", "got - -,a - -");
  expectAfter("Object.setPrototypeOf(object, {first: 'P', second: 'P'})", "a P -,a - -");
  expectAfter("Object.setPrototypeOf(object, null)", "a - -,a - -");
  expectAfter("Object.freeze(object); object.second = 'b'", "a - -,a - -");
}

KJ_TEST("a struct member's conversion can change the members after it") {
  Evaluator<ThreeStringsContext, ThreeStringsIsolate> e(v8System);

  auto expectWhenConverting = [&](kj::StringPtr change, kj::StringPtr expected) {
    e.expectEval(kj::str("var object = {\n"
                         "  first: {toString() { ",
                     change,
                     "; return 'a'; }},\n"
                     "  second: 'b',\n"
                     "};\n"
                     "read(object)"),
        "string", expected);
  };
  expectWhenConverting("", "a b -");
  expectWhenConverting("object.second = 'z'", "a z -");
  expectWhenConverting("object.third = 'c'", "a b c");
  expectWhenConverting("delete object.second", "a - -");
  expectWhenConverting("delete object.first; delete object.second; object.third = 'c'", "a - c");
  expectWhenConverting("Object.prototype.third = 'P'", "a b P");
  expectWhenConverting("Object.setPrototypeOf(object, {third: 'P'})", "a b P");
  expectWhenConverting(
      "Object.defineProperty(object, 'second', {get() { return 'got'; }})", "a got -");
  expectWhenConverting(
      "Object.setPrototypeOf(object, new Proxy({}, {get: (t, key) => key}))", "a b third");
}

}  // namespace
}  // namespace workerd::jsg::test
