// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "jsg-test.h"

namespace workerd::jsg::test {
namespace {

V8System v8System;
class ContextGlobalObject: public Object, public ContextGlobal {};

struct BoolContext: public ContextGlobalObject {
  kj::String takeBool(bool b) {
    return kj::str(b);
  }
  JSG_RESOURCE_TYPE(BoolContext) {
    JSG_METHOD(takeBool);
  }
};
JSG_DECLARE_ISOLATE_TYPE(BoolIsolate, BoolContext);

KJ_TEST("bool") {
  Evaluator<BoolContext, BoolIsolate> e(v8System);
  e.expectEval("takeBool(false)", "string", "false");
  e.expectEval("takeBool(true)", "string", "true");
  e.expectEval("takeBool(123)", "string", "true");
  e.expectEval("takeBool({})", "string", "true");
  e.expectEval("takeBool('')", "string", "false");
  e.expectEval("takeBool('false')", "string", "true");
  e.expectEval("takeBool(null)", "string", "false");
  e.expectEval("takeBool(undefined)", "string", "false");
  e.expectEval("takeBool()", "throws",
      "TypeError: Failed to execute 'takeBool' on 'BoolContext': parameter 1 is "
      "not of type 'boolean'.");
}

// ========================================================================================

struct OptionalContext: public ContextGlobalObject {
  struct TestOptionalFields {
    Optional<kj::String> optional;
    LenientOptional<kj::String> lenient;
    kj::Maybe<kj::String> nullable;

    JSG_STRUCT(optional, lenient, nullable);
  };

  struct TestAllOptionalFields {
    Optional<kj::String> optString;
    Optional<double> optDouble;

    JSG_STRUCT(optString, optDouble);
  };

  double takeOptional(jsg::Lock& js, Optional<Ref<NumberBox>> num) {
    return kj::mv(num).orDefault(js.alloc<NumberBox>(321))->value;
  }
  double takeMaybe(jsg::Lock& js, kj::Maybe<Ref<NumberBox>> num) {
    return kj::mv(num).orDefault(js.alloc<NumberBox>(321))->value;
  }
  double takeMaybeReference(kj::Maybe<NumberBox&> num) {
    KJ_IF_SOME(n, num) {
      return n.value;
    }
    return 321;
  }
  double takeLenientOptional(jsg::Lock& js, LenientOptional<Ref<NumberBox>> num) {
    return kj::mv(num).orDefault(js.alloc<NumberBox>(321))->value;
  }
  kj::String takeOptionalMaybe(Optional<kj::Maybe<kj::String>> arg) {
    return kj::mv(arg).orDefault(kj::str("(absent)")).orDefault(kj::str("(null)"));
  }
  Optional<Ref<NumberBox>> returnOptional(jsg::Lock& js, double value) {
    if (value == 321)
      return kj::none;
    else
      return js.alloc<NumberBox>(value);
  }
  kj::Maybe<Ref<NumberBox>> returnMaybe(jsg::Lock& js, double value) {
    if (value == 321)
      return kj::none;
    else
      return js.alloc<NumberBox>(value);
  }

  kj::String readTestOptionalFields(TestOptionalFields s) {
    return kj::str(kj::mv(s.optional).orDefault(kj::str("(absent)")), ", ",
        kj::mv(s.lenient).orDefault(kj::str("(absent)")), ", ",
        kj::mv(s.nullable).orDefault(kj::str("(absent)")));
  }
  TestOptionalFields makeTestOptionalFields(Optional<kj::String> optional,
      LenientOptional<kj::String> lenient,
      kj::Maybe<kj::String> nullable) {
    return {kj::mv(optional), kj::mv(lenient), kj::mv(nullable)};
  }

  kj::String readTestAllOptionalFields(TestAllOptionalFields s) {
    return kj::str(kj::mv(s.optString).orDefault(kj::str("(absent)")), ", ",
        kj::mv(s.optDouble).orDefault(321));
  }

  JSG_RESOURCE_TYPE(OptionalContext) {
    JSG_NESTED_TYPE(NumberBox);
    JSG_METHOD(takeOptional);
    JSG_METHOD(takeMaybe);
    JSG_METHOD(takeMaybeReference);
    JSG_METHOD(takeLenientOptional);
    JSG_METHOD(takeOptionalMaybe);
    JSG_METHOD(returnOptional);
    JSG_METHOD(returnMaybe);
    JSG_METHOD(readTestOptionalFields);
    JSG_METHOD(makeTestOptionalFields);
    JSG_METHOD(readTestAllOptionalFields);
  }
};
JSG_DECLARE_ISOLATE_TYPE(OptionalIsolate,
    OptionalContext,
    OptionalContext::TestOptionalFields,
    OptionalContext::TestAllOptionalFields,
    NumberBox);

KJ_TEST("optionals and maybes") {
  Evaluator<OptionalContext, OptionalIsolate> e(v8System);
  e.getIsolate().setUsingFastJsgStruct();
  e.expectEval("takeOptional(new NumberBox(123))", "number", "123");
  e.expectEval("takeOptional()", "number", "321");
  e.expectEval("takeOptional(undefined)", "number", "321");
  e.expectEval("returnOptional(123).value", "number", "123");
  e.expectEval("returnOptional(321)", "undefined", "undefined");

  e.expectEval("takeMaybe(new NumberBox(123))", "number", "123");
  e.expectEval("takeMaybe(null)", "number", "321");
  e.expectEval("takeMaybe(undefined)", "number", "321");
  e.expectEval("takeMaybeReference(new NumberBox(123))", "number", "123");
  e.expectEval("takeMaybeReference(null)", "number", "321");
  e.expectEval("returnMaybe(123).value", "number", "123");
  e.expectEval("returnMaybe(321)", "object", "null");

  e.expectEval("takeMaybe()", "throws",
      "TypeError: Failed to execute 'takeMaybe' on 'OptionalContext': parameter 1 is not "
      "of type 'NumberBox'.");
  e.expectEval("takeOptional(null)", "throws",
      "TypeError: Failed to execute 'takeOptional' on 'OptionalContext': parameter 1 is not "
      "of type 'NumberBox'.");

  e.expectEval("takeLenientOptional(new NumberBox(123))", "number", "123");
  e.expectEval("takeLenientOptional()", "number", "321");
  e.expectEval("takeLenientOptional(undefined)", "number", "321");
  e.expectEval("takeLenientOptional(null)", "number", "321");
  e.expectEval("takeLenientOptional((foo) => {})", "number", "321");

  e.expectEval("takeOptionalMaybe()", "string", "(absent)");
  e.expectEval("takeOptionalMaybe(null)", "string", "(null)");
  e.expectEval("takeOptionalMaybe(undefined)", "string", "(absent)");
  e.expectEval("takeOptionalMaybe('a string')", "string", "a string");

  e.expectEval(
      "readTestOptionalFields({nullable: null})", "string", "(absent), (absent), (absent)");
  e.expectEval("readTestOptionalFields({optional: 'foo', lenient: 'bar', nullable: null})",
      "string", "foo, bar, (absent)");
  e.expectEval("readTestOptionalFields({optional: 'foo', lenient: 'bar', nullable: 'baz'})",
      "string", "foo, bar, baz");

#define ENUMERATE_OBJECT                                                                           \
  "var items = [];\n"                                                                              \
  "for (var key in object) {\n"                                                                    \
  "  items.push(key + ': ' + object[key]);\n"                                                      \
  "}\n"                                                                                            \
  "items.join(', ')"

  e.expectEval(
      "var object = makeTestOptionalFields(undefined, undefined, null);\n" ENUMERATE_OBJECT,
      "string", "optional: undefined, lenient: undefined, nullable: null");
  e.expectEval("var object = makeTestOptionalFields('foo', 'bar', null);\n" ENUMERATE_OBJECT,
      "string", "optional: foo, lenient: bar, nullable: null");
  e.expectEval("var object = makeTestOptionalFields('foo', 'bar', 'baz');\n" ENUMERATE_OBJECT,
      "string", "optional: foo, lenient: bar, nullable: baz");
  e.expectEval(
      "var object = makeTestOptionalFields(undefined, undefined, 'bar');\n" ENUMERATE_OBJECT,
      "string", "optional: undefined, lenient: undefined, nullable: bar");
#undef ENUMERATE_OBJECT

  e.expectEval("readTestAllOptionalFields({})", "string", "(absent), 321");
  e.expectEval("readTestAllOptionalFields(null)", "string", "(absent), 321");
  e.expectEval("readTestAllOptionalFields(undefined)", "string", "(absent), 321");
  e.expectEval("readTestAllOptionalFields()", "throws",
      "TypeError: Failed to execute 'readTestAllOptionalFields' on 'OptionalContext': "
      "parameter 1 is not of type 'TestAllOptionalFields'.");
}

// ========================================================================================
struct MaybeContext: public ContextGlobalObject {

  void test(kj::Maybe<kj::OneOf<NonCoercible<kj::String>>> arg) {}

  JSG_RESOURCE_TYPE(MaybeContext) {
    JSG_METHOD(test);
  }
};
JSG_DECLARE_ISOLATE_TYPE(MaybeIsolate, MaybeContext);

KJ_TEST("maybes - don't substitute null") {

  static const auto config = JsgConfig{
    .noSubstituteNull = true,
  };

  struct MaybeConfig {
    operator const JsgConfig&() const {
      return config;
    }
  };

  // This version uses the MaybeConfig above that sets noSubstituteNull = true.
  Evaluator<MaybeContext, MaybeIsolate, MaybeConfig> e(v8System);
  e.expectEval("test({})", "throws",
      "TypeError: Failed to execute 'test' on 'MaybeContext': parameter 1 is not "
      "of type 'string'.");

  // This version uses the default JsgConfig with the noSubstituteNull = false.
  Evaluator<MaybeContext, MaybeIsolate, JsgConfig> e2(v8System);
  e2.expectEval("test({})", "undefined", "undefined");
}

// ========================================================================================

struct OneOfContext: public ContextGlobalObject {
  kj::String takeOneOf(kj::OneOf<double, kj::String, Ref<NumberBox>> value) {
    if (value.is<double>()) {
      return kj::str("double: ", value.get<double>());
    } else if (value.is<kj::String>()) {
      return kj::str("kj::String: ", value.get<kj::String>());
    } else if (value.is<Ref<NumberBox>>()) {
      return kj::str("NumberBox: ", value.get<Ref<NumberBox>>()->value);
    } else {
      return kj::str("none of the above -- can't get here");
    }
  }
  kj::OneOf<double, kj::String, Ref<NumberBox>> returnOneOf(
      kj::Maybe<double> num, kj::Maybe<kj::String> str, kj::Maybe<Ref<NumberBox>> box) {
    kj::OneOf<double, kj::String, Ref<NumberBox>> result;
    KJ_IF_SOME(n, num) {
      result.init<double>(n);
    } else KJ_IF_SOME(s, str) {
      result.init<kj::String>(kj::mv(s));
    } else KJ_IF_SOME(b, box) {
      result.init<Ref<NumberBox>>(b.addRef());
    }
    return result;
  }

  using StringOrBool = kj::OneOf<kj::String, bool>;
  using NumberOrBool = kj::OneOf<double, bool>;
  using StringOrNumber = kj::OneOf<kj::String, double>;

  kj::String takeStringOrBool(StringOrBool value) {
    KJ_SWITCH_ONEOF(value) {
      KJ_CASE_ONEOF(s, kj::String) {
        return kj::str("kj::String: ", s);
      }
      KJ_CASE_ONEOF(b, bool) {
        return kj::str("bool: ", b);
      }
    }
    KJ_UNREACHABLE;
  }
  kj::String takeNumberOrBool(NumberOrBool value) {
    KJ_SWITCH_ONEOF(value) {
      KJ_CASE_ONEOF(d, double) {
        return kj::str("double: ", d);
      }
      KJ_CASE_ONEOF(b, bool) {
        return kj::str("bool: ", b);
      }
    }
    KJ_UNREACHABLE;
  }
  kj::String takeStringOrNumber(StringOrNumber value) {
    KJ_SWITCH_ONEOF(value) {
      KJ_CASE_ONEOF(s, kj::String) {
        return kj::str("kj::String: ", s);
      }
      KJ_CASE_ONEOF(d, double) {
        return kj::str("double: ", d);
      }
    }
    KJ_UNREACHABLE;
  }

  using NestedOneOf = kj::OneOf<double, StringOrBool>;

  kj::String takeNestedOneOf(NestedOneOf value) {
    KJ_SWITCH_ONEOF(value) {
      KJ_CASE_ONEOF(d, double) {
        return kj::str("double: ", d);
      }
      KJ_CASE_ONEOF(oof, kj::OneOf<kj::String, bool>) {
        KJ_SWITCH_ONEOF(oof) {
          KJ_CASE_ONEOF(s, kj::String) {
            return kj::str("kj::String: ", s);
          }
          KJ_CASE_ONEOF(b, bool) {
            return kj::str("bool: ", b);
          }
        }
      }
    }
    KJ_UNREACHABLE;
  }

  JSG_RESOURCE_TYPE(OneOfContext) {
    JSG_NESTED_TYPE(NumberBox);
    JSG_METHOD(takeOneOf);
    JSG_METHOD(returnOneOf);
    JSG_METHOD(takeStringOrBool);
    JSG_METHOD(takeNumberOrBool);
    JSG_METHOD(takeStringOrNumber);
    JSG_METHOD(takeNestedOneOf);
  }
};
JSG_DECLARE_ISOLATE_TYPE(OneOfIsolate, OneOfContext, NumberBox);

KJ_TEST("OneOf") {
  Evaluator<OneOfContext, OneOfIsolate> e(v8System);
  e.expectEval("takeOneOf(123)", "string", "double: 123");
  e.expectEval("takeOneOf('foo')", "string", "kj::String: foo");
  e.expectEval("takeOneOf(new NumberBox(321))", "string", "NumberBox: 321");
  e.expectEval("takeOneOf(undefined)", "string", "kj::String: undefined");

  e.expectEval("returnOneOf(123, null, null)", "number", "123");
  e.expectEval("returnOneOf(null, 'foo', null)", "string", "foo");
  e.expectEval("returnOneOf(null, null, new NumberBox(321)).value", "number", "321");
  e.expectEval("returnOneOf(null, null, null)", "undefined", "undefined");

  e.expectEval("takeStringOrBool(123)", "string", "kj::String: 123");
  e.expectEval("takeStringOrBool('123')", "string", "kj::String: 123");
  e.expectEval("takeStringOrBool(true)", "string", "bool: true");

  e.expectEval("takeNumberOrBool(123)", "string", "double: 123");
  e.expectEval("takeNumberOrBool('123')", "string", "double: 123");
  e.expectEval("takeNumberOrBool(true)", "string", "bool: true");

  e.expectEval("takeStringOrNumber(123)", "string", "double: 123");
  e.expectEval("takeStringOrNumber('123')", "string", "kj::String: 123");
  e.expectEval("takeStringOrNumber(true)", "string", "kj::String: true");

  e.expectEval("takeNestedOneOf(123)", "string", "double: 123");
  e.expectEval("takeNestedOneOf('123')", "string", "kj::String: 123");
  e.expectEval("takeNestedOneOf(true)", "string", "bool: true");
  e.expectEval("takeNestedOneOf(undefined)", "string", "kj::String: undefined");
  e.expectEval("takeNestedOneOf(null)", "string", "kj::String: null");
  e.expectEval("takeNestedOneOf({})", "string", "kj::String: [object Object]");
}

// ========================================================================================

struct DictContext: public ContextGlobalObject {
  kj::String takeDict(Dict<Ref<NumberBox>> dict) {
    return kj::strArray(
        KJ_MAP(f, dict.fields) { return kj::str(f.name, ": ", f.value->value); }, ", ");
  }
  kj::String takeDictOfFunctions(Lock& js, Dict<Function<int()>> dict) {
    return kj::strArray(
        KJ_MAP(f, dict.fields) { return kj::str(f.name, ": ", f.value(js)); }, ", ");
  }
  kj::String takeDictOfStrings(Dict<kj::String> dict) {
    return kj::strArray(KJ_MAP(f, dict.fields) { return kj::str(f.name, ": ", f.value); }, ", ");
  }
  Dict<Ref<NumberBox>> returnDict(jsg::Lock& js) {
    auto builder = kj::heapArrayBuilder<Dict<Ref<NumberBox>>::Field>(3);
    builder.add(Dict<Ref<NumberBox>>::Field{kj::str("foo"), js.alloc<NumberBox>(123)});
    builder.add(Dict<Ref<NumberBox>>::Field{kj::str("bar"), js.alloc<NumberBox>(456)});
    builder.add(Dict<Ref<NumberBox>>::Field{kj::str("baz"), js.alloc<NumberBox>(789)});
    return {builder.finish()};
  }

  JSG_RESOURCE_TYPE(DictContext) {
    JSG_NESTED_TYPE(NumberBox);
    JSG_METHOD(takeDict);
    JSG_METHOD(takeDictOfFunctions);
    JSG_METHOD(takeDictOfStrings);
    JSG_METHOD(returnDict);
  }
};
JSG_DECLARE_ISOLATE_TYPE(DictIsolate, DictContext, NumberBox);

KJ_TEST("dicts") {
  Evaluator<DictContext, DictIsolate> e(v8System);
  e.expectEval(
      "takeDict({foo: new NumberBox(123), bar: new NumberBox(456), baz: new NumberBox(789)})",
      "string", "foo: 123, bar: 456, baz: 789");
  e.expectEval("var dict = returnDict();\n"
               "[dict.foo.value, dict.bar.value, dict.baz.value].join(', ')",
      "string", "123, 456, 789");

  e.expectEval("takeDict({foo: new NumberBox(123), bar: 456, baz: new NumberBox(789)})", "throws",
      "TypeError: Incorrect type for map entry 'bar': the provided value is not of type "
      "'NumberBox'.");

  e.expectEval("takeDictOfFunctions({\n"
               "  foo() { return this.bar() + 123; },\n"
               "  bar() { return 456; }\n"
               "})",
      "string", "foo: 579, bar: 456");
}

KJ_TEST("dict entries are the enumerable own string-keyed properties") {
  Evaluator<DictContext, DictIsolate> e(v8System);

  e.expectEval("takeDictOfStrings({})", "string", "");
  e.expectEval("takeDictOfStrings({b: 1, a: 2, 1: 3, 0: 4})", "string", "0: 4, 1: 3, b: 1, a: 2");
  e.expectEval("takeDictOfStrings({a: 1, [Symbol()]: 2, ['b']: 1.5})", "string", "a: 1, b: 1.5");
  e.expectEval("takeDictOfStrings(Object.create({p: 1}, {hidden: {value: 1}, "
               "shown: {value: 2, enumerable: true}}))",
      "string", "shown: 2");
  e.expectEval("takeDictOfStrings(Object.assign(Object.create(null), {b: 1, a: 2}))", "string",
      "b: 1, a: 2");
  e.expectEval("var o = {a: 1, b: 2, c: 3}; delete o.b; o.b = 4; takeDictOfStrings(o)", "string",
      "a: 1, c: 3, b: 4");
  e.expectEval("takeDictOfStrings(Object.freeze({a: 1}))", "string", "a: 1");
  e.expectEval("takeDictOfStrings(new String('xy'))", "string", "0: x, 1: y");
  e.expectEval("takeDictOfStrings(new (class { a = 1; get b() { return 2; } }))", "string", "a: 1");

  // All keys are listed before the first value is read, in order.
  e.expectEval("var log = [];\n"
               "takeDictOfStrings(new Proxy({b: 1, a: 2}, {\n"
               "  ownKeys(target) { log.push('keys'); return Reflect.ownKeys(target); },\n"
               "  getOwnPropertyDescriptor(target, key) {\n"
               "    log.push('desc ' + key);\n"
               "    return Reflect.getOwnPropertyDescriptor(target, key);\n"
               "  },\n"
               "  get(target, key) { log.push('get ' + key); return target[key]; },\n"
               "})) + '; ' + log.join()",
      "string", "b: 1, a: 2; keys,desc b,desc a,get b,get a");
  e.expectEval("var o = {get a() { this.c = 3; delete this.b; return 1; }, b: 2, d: 4};\n"
               "takeDictOfStrings(o) + '; ' + takeDictOfStrings(o)",
      "string", "a: 1, b: undefined, d: 4; a: 1, d: 4, c: 3");
  e.expectEval("var o = {a: {toString() { Object.defineProperty(o, 'b', {get: () => 'got'});\n"
               "                          return 'A'; }}, b: 2};\n"
               "takeDictOfStrings(o)",
      "string", "a: A, b: got");
  e.expectEval(
      "takeDictOfStrings({a: 1, get b() { throw new Error('no'); }})", "throws", "Error: no");
}

// ========================================================================================

struct IntContext: public ContextGlobalObject {
  kj::String takeInt(int i) {
    return kj::str("int: ", i);
  }
  int returnInt() {
    return 123;
  }
  JSG_RESOURCE_TYPE(IntContext) {
    JSG_METHOD(takeInt);
    JSG_METHOD(returnInt);
  }
};
JSG_DECLARE_ISOLATE_TYPE(IntIsolate, IntContext);

KJ_TEST("integers") {
  Evaluator<IntContext, IntIsolate> e(v8System);
  e.expectEval("takeInt(123)", "string", "int: 123");
  e.expectEval("returnInt()", "number", "123");

  e.expectEval("takeInt(1)", "string", "int: 1");
  e.expectEval("takeInt(-1)", "string", "int: -1");
  e.expectEval("takeInt(123.5)", "string", "int: 123");
  e.expectEval("takeInt(null)", "string", "int: 0");
  e.expectEval("takeInt(undefined)", "string", "int: 0");
  e.expectEval("takeInt(Number.NaN)", "string", "int: 0");
  e.expectEval("takeInt(Number.POSITIVE_INFINITY)", "string", "int: 0");
  e.expectEval("takeInt(Number.NEGATIVE_INFINITY)", "string", "int: 0");
  e.expectEval("takeInt({})", "string", "int: 0");

  e.expectEval("takeInt(2147483647)", "string", "int: 2147483647");
  e.expectEval("takeInt(-2147483648)", "string", "int: -2147483648");

  e.expectEval("takeInt(2147483648)", "throws",
      "TypeError: Value out of range. Must be between "
      "-2147483648 and 2147483647 (inclusive).");
  e.expectEval("takeInt(-2147483649)", "throws",
      "TypeError: Value out of range. Must be between "
      "-2147483648 and 2147483647 (inclusive).");
  e.expectEval("takeInt(Number.MAX_SAFE_INTEGER)", "throws",
      "TypeError: Value out of range. Must be between "
      "-2147483648 and 2147483647 (inclusive).");
  e.expectEval("takeInt(-Number.MAX_SAFE_INTEGER)", "throws",
      "TypeError: Value out of range. Must be between "
      "-2147483648 and 2147483647 (inclusive).");
}

KJ_TEST("integers truncate before the range check") {
  Evaluator<IntContext, IntIsolate> e(v8System);
  e.expectEval("takeInt(2147483647.5)", "string", "int: 2147483647");
  e.expectEval("takeInt(-2147483648.5)", "string", "int: -2147483648");
  e.expectEval("takeInt(-0.5)", "string", "int: 0");
  e.expectEval("takeInt(123.5)", "string", "int: 123");
  e.expectEval("takeInt(Number.NaN)", "string", "int: 0");
  e.expectEval("takeInt(Number.POSITIVE_INFINITY)", "string", "int: 0");
  e.expectEval("takeInt(2147483648)", "throws",
      "TypeError: Value out of range. Must be between "
      "-2147483648 and 2147483647 (inclusive).");
  e.expectEval("takeInt(-2147483649)", "throws",
      "TypeError: Value out of range. Must be between "
      "-2147483648 and 2147483647 (inclusive).");
}

// ========================================================================================
struct Uint32Context: public ContextGlobalObject {
  kj::String takeUint32(uint32_t i) {
    return kj::str("uint32_t: ", i);
  }
  uint32_t returnUint32() {
    return 123;
  }
  uint32_t takeOneOfUint32(kj::OneOf<kj::String, uint32_t> i) {
    KJ_SWITCH_ONEOF(i) {
      KJ_CASE_ONEOF(str, kj::String) {
        KJ_FAIL_ASSERT("Should not have been interpreted as a string.");
      }
      KJ_CASE_ONEOF(num, uint32_t) {
        return num;
      }
    }
    KJ_UNREACHABLE;
  }

  JSG_RESOURCE_TYPE(Uint32Context) {
    JSG_METHOD(takeUint32);
    JSG_METHOD(takeOneOfUint32);
    JSG_METHOD(returnUint32);
  }
};
JSG_DECLARE_ISOLATE_TYPE(Uint32Isolate, Uint32Context);
KJ_TEST("unsigned integers") {
  Evaluator<Uint32Context, Uint32Isolate> e(v8System);
  e.expectEval("takeUint32(123)", "string", "uint32_t: 123");
  e.expectEval("returnUint32()", "number", "123");

  e.expectEval("takeUint32(1)", "string", "uint32_t: 1");
  e.expectEval("takeUint32(123.5)", "string", "uint32_t: 123");
  e.expectEval("takeUint32(null)", "string", "uint32_t: 0");

  e.expectEval("takeOneOfUint32(1)", "number", "1");

  e.expectEval("takeUint32(-1)", "throws",
      "TypeError: The value cannot be converted because it is negative and this "
      "API expects a positive number.");
  e.expectEval("takeUint32({})", "throws",
      "TypeError: The value cannot be converted because it is not an integer.");
  e.expectEval("takeUint32(undefined)", "throws",
      "TypeError: The value cannot be converted because it is not an integer.");
  e.expectEval("takeUint32(Number.NaN)", "throws",
      "TypeError: The value cannot be converted because it is not an integer.");
  e.expectEval("takeUint32(Number.POSITIVE_INFINITY)", "throws",
      "TypeError: The value cannot be converted because it is not an integer.");
  e.expectEval("takeUint32(Number.NEGATIVE_INFINITY)", "throws",
      "TypeError: The value cannot be converted because it is not an integer.");

  e.expectEval("takeUint32(4294967295)", "string", "uint32_t: 4294967295");

  e.expectEval("takeUint32(4294967296)", "throws",
      "TypeError: Value out of range. Must be less than or equal to 4294967295.");
  e.expectEval("takeUint32(Number.MAX_SAFE_INTEGER)", "throws",
      "TypeError: Value out of range. Must be less than or equal to 4294967295.");
}

KJ_TEST("unsigned integers truncate before the range check") {
  Evaluator<Uint32Context, Uint32Isolate> e(v8System);
  e.expectEval("takeUint32(-0.5)", "string", "uint32_t: 0");
  e.expectEval("takeUint32(4294967295.5)", "string", "uint32_t: 4294967295");
  e.expectEval("takeUint32(123.5)", "string", "uint32_t: 123");
  e.expectEval("takeUint32(-1)", "throws",
      "TypeError: The value cannot be converted because it is negative and this "
      "API expects a positive number.");
  e.expectEval("takeUint32(4294967296)", "throws",
      "TypeError: Value out of range. Must be less than or equal to 4294967295.");
  e.expectEval("takeUint32(Number.NaN)", "throws",
      "TypeError: The value cannot be converted because it is not an integer.");
  e.expectEval("takeUint32(Number.NEGATIVE_INFINITY)", "throws",
      "TypeError: The value cannot be converted because it is not an integer.");
}

// ========================================================================================
struct Uint64Context: public ContextGlobalObject {
  kj::String takeUint64(uint64_t i) {
    return kj::str("uint64_t: ", i);
  }
  uint64_t returnUint64() {
    return 123;
  }
  kj::String takeInt64(int64_t i) {
    return kj::str("int64_t: ", i);
  }
  uint64_t takeOneOfUint64(kj::OneOf<kj::String, uint64_t> i) {
    KJ_SWITCH_ONEOF(i) {
      KJ_CASE_ONEOF(str, kj::String) {
        KJ_FAIL_ASSERT("Should not have been interpreted as a string.");
      }
      KJ_CASE_ONEOF(num, uint64_t) {
        return num;
      }
    }
    KJ_UNREACHABLE;
  }
  int64_t takeOneOfInt64(kj::OneOf<kj::String, int64_t> i) {
    KJ_SWITCH_ONEOF(i) {
      KJ_CASE_ONEOF(str, kj::String) {
        KJ_FAIL_ASSERT("Should not have been interpreted as a string.");
      }
      KJ_CASE_ONEOF(num, int64_t) {
        return num;
      }
    }
    KJ_UNREACHABLE;
  }
  int64_t returnInt64() {
    return 123;
  }
  JSG_RESOURCE_TYPE(Uint64Context) {
    JSG_METHOD(takeUint64);
    JSG_METHOD(takeOneOfUint64);
    JSG_METHOD(takeOneOfInt64);
    JSG_METHOD(returnUint64);
    JSG_METHOD(takeInt64);
    JSG_METHOD(returnInt64);
  }
};
JSG_DECLARE_ISOLATE_TYPE(Uint64Isolate, Uint64Context);
KJ_TEST("bigints") {
  Evaluator<Uint64Context, Uint64Isolate> e(v8System);
  e.expectEval("takeUint64(123)", "string", "uint64_t: 123");
  e.expectEval("takeUint64(123n)", "string", "uint64_t: 123");
  e.expectEval("takeUint64(1n)", "string", "uint64_t: 1");
  e.expectEval("takeUint64(1)", "string", "uint64_t: 1");
  e.expectEval("takeUint64(123.5)", "string", "uint64_t: 123");
  e.expectEval("takeUint64(null)", "string", "uint64_t: 0");
  e.expectEval("takeUint64(BigInt(1))", "string", "uint64_t: 1");

  e.expectEval("takeOneOfUint64(1)", "bigint", "1");
  e.expectEval("takeOneOfUint64(1n)", "bigint", "1");

  e.expectEval("takeOneOfUint64(18446744073709551615n)", "bigint", "18446744073709551615");
  e.expectEval("takeOneOfUint64(9223372036854775808n)", "bigint", "9223372036854775808");

  e.expectEval("takeOneOfInt64(1)", "bigint", "1");
  e.expectEval("takeOneOfInt64(1n)", "bigint", "1");

  e.expectEval("takeInt64(123)", "string", "int64_t: 123");
  e.expectEval("takeInt64(123n)", "string", "int64_t: 123");

  e.expectEval("takeInt64(1n)", "string", "int64_t: 1");
  e.expectEval("takeInt64(-1n)", "string", "int64_t: -1");
  e.expectEval("takeInt64(1)", "string", "int64_t: 1");
  e.expectEval("takeInt64(-1)", "string", "int64_t: -1");
  e.expectEval("takeInt64(123.5)", "string", "int64_t: 123");
  e.expectEval("takeInt64(null)", "string", "int64_t: 0");
  e.expectEval("takeInt64('1')", "string", "int64_t: 1");
  e.expectEval("takeInt64(BigInt(-1))", "string", "int64_t: -1");

  e.expectEval("returnUint64()", "bigint", "123");
  e.expectEval("returnInt64()", "bigint", "123");

  e.expectEval("takeUint64(-1)", "throws",
      "TypeError: The value cannot be converted because it is negative and this "
      "API expects a positive bigint.");
  e.expectEval("takeUint64(-1n)", "throws",
      "TypeError: The value cannot be converted because it is either negative and "
      "this API expects a positive bigint, or the value would be truncated.");

  e.expectEval("takeUint64(undefined)", "throws",
      "TypeError: The value cannot be converted because it is not an integer.");
  e.expectEval("takeInt64(undefined)", "throws",
      "TypeError: The value cannot be converted because it is not an integer.");
  e.expectEval("takeInt64('hello')", "throws",
      "TypeError: The value cannot be converted because it is not an integer.");
  e.expectEval("takeInt64({})", "throws",
      "TypeError: The value cannot be converted because it is not an integer.");
  e.expectEval("takeInt64(Number.NaN)", "throws",
      "TypeError: The value cannot be converted because it is not an integer.");
  e.expectEval("takeInt64(Number.POSITIVE_INFINITY)", "throws",
      "TypeError: The value cannot be converted because it is not an integer.");
  e.expectEval("takeInt64(Number.NEGATIVE_INFINITY)", "throws",
      "TypeError: The value cannot be converted because it is not an integer.");

  e.expectEval("takeUint64('hello')", "throws",
      "TypeError: The value cannot be converted because it is not an integer.");
  e.expectEval("takeUint64({})", "throws",
      "TypeError: The value cannot be converted because it is not an integer.");
  e.expectEval("takeUint64(Number.NaN)", "throws",
      "TypeError: The value cannot be converted because it is not an integer.");
  e.expectEval("takeUint64(Number.POSITIVE_INFINITY)", "throws",
      "TypeError: The value cannot be converted because it is not an integer.");
  e.expectEval("takeUint64(Number.NEGATIVE_INFINITY)", "throws",
      "TypeError: The value cannot be converted because it is not an integer.");

  e.expectEval("takeUint64(18446744073709551615n)", "string", "uint64_t: 18446744073709551615");

  e.expectEval("takeUint64(18446744073709551616n)", "throws",
      "TypeError: The value cannot be converted because it is either negative "
      "and this API expects a positive bigint, or the value would be truncated.");

  e.expectEval("takeInt64(9223372036854775807n)", "string", "int64_t: 9223372036854775807");
  e.expectEval("takeInt64(9223372036854775808n)", "throws",
      "TypeError: The value cannot be converted because it would be truncated.");
}

KJ_TEST("bigints range-check the untruncated number") {
  Evaluator<Uint64Context, Uint64Isolate> e(v8System);
  e.expectEval("takeUint64(-0.5)", "throws",
      "TypeError: The value cannot be converted because it is negative and this "
      "API expects a positive bigint.");
  e.expectEval("takeUint64(123.5)", "string", "uint64_t: 123");
  e.expectEval("takeInt64(123.5)", "string", "int64_t: 123");

  // The largest doubles below 2^64 and 2^63 convert, and 2^64 and 2^63 themselves, which the
  // integer types' maximums round to as doubles, are out of range.
  e.expectEval("takeUint64(2 ** 64 - 2048)", "string", "uint64_t: 18446744073709549568");
  e.expectEval("takeUint64(2 ** 64)", "throws",
      "TypeError: Value out of range. Must be less than or equal to 18446744073709551615.");
  e.expectEval("takeInt64(2 ** 63 - 1024)", "string", "int64_t: 9223372036854774784");
  constexpr auto int64OutOfRange = "TypeError: Value out of range. Must be between "
                                   "-9223372036854775808 and 9223372036854775807 (inclusive).";
  e.expectEval("takeInt64(2 ** 63)", "throws", int64OutOfRange);
  e.expectEval("takeInt64(-(2 ** 63))", "string", "int64_t: -9223372036854775808");
  e.expectEval("takeInt64(-(2 ** 63) - 2048)", "throws", int64OutOfRange);
}

// ========================================================================================

struct Int8Context: public ContextGlobalObject {
  kj::String takeInt8(int8_t i) {
    return kj::str("int8_t: ", i);
  }
  kj::String takeUint8(uint8_t i) {
    return kj::str("uint8_t: ", i);
  }
  int8_t returnInt8() {
    return 123;
  }
  uint8_t returnUint8() {
    return 123;
  }
  JSG_RESOURCE_TYPE(Int8Context) {
    JSG_METHOD(takeInt8);
    JSG_METHOD(takeUint8);
    JSG_METHOD(returnInt8);
    JSG_METHOD(returnUint8);
  }
};
JSG_DECLARE_ISOLATE_TYPE(Int8Isolate, Int8Context);

KJ_TEST("int8 integers") {
  Evaluator<Int8Context, Int8Isolate> e(v8System);
  e.expectEval("takeInt8(123)", "string", "int8_t: 123");
  e.expectEval("takeUint8(123)", "string", "uint8_t: 123");
  e.expectEval("returnInt8()", "number", "123");
  e.expectEval("returnUint8()", "number", "123");

  e.expectEval("takeInt8(1)", "string", "int8_t: 1");
  e.expectEval("takeInt8(-1)", "string", "int8_t: -1");
  e.expectEval("takeInt8(123.5)", "string", "int8_t: 123");

  e.expectEval("takeInt8(127)", "string", "int8_t: 127");
  e.expectEval("takeInt8(-128)", "string", "int8_t: -128");
  e.expectEval("takeUint8(255)", "string", "uint8_t: 255");

  e.expectEval("takeUint8(-1)", "throws",
      "TypeError: The value cannot be converted because it is negative and this "
      "API expects a positive number.");
  e.expectEval("takeInt8(32768)", "throws",
      "TypeError: Value out of range. Must be between "
      "-128 and 127 (inclusive).");
  e.expectEval("takeInt8(-32769)", "throws",
      "TypeError: Value out of range. Must be between "
      "-128 and 127 (inclusive).");
  e.expectEval("takeInt8(Number.MAX_SAFE_INTEGER)", "throws",
      "TypeError: Value out of range. Must be between "
      "-128 and 127 (inclusive).");
  e.expectEval("takeInt8(-Number.MAX_SAFE_INTEGER)", "throws",
      "TypeError: Value out of range. Must be between "
      "-128 and 127 (inclusive).");
}

KJ_TEST("int8 integers truncate before the range check") {
  Evaluator<Int8Context, Int8Isolate> e(v8System);
  e.expectEval("takeInt8(127.5)", "string", "int8_t: 127");
  e.expectEval("takeInt8(-128.5)", "string", "int8_t: -128");
  e.expectEval("takeUint8(255.5)", "string", "uint8_t: 255");
  e.expectEval("takeUint8(-0.5)", "string", "uint8_t: 0");
  e.expectEval("takeInt8(128)", "throws",
      "TypeError: Value out of range. Must be between "
      "-128 and 127 (inclusive).");
  e.expectEval("takeInt8(-129)", "throws",
      "TypeError: Value out of range. Must be between "
      "-128 and 127 (inclusive).");
  e.expectEval("takeUint8(256)", "throws",
      "TypeError: Value out of range. Must be less than or equal to 255.");
  e.expectEval("takeUint8(-1)", "throws",
      "TypeError: The value cannot be converted because it is negative and this "
      "API expects a positive number.");
  e.expectEval("takeInt8(Number.NaN)", "throws",
      "TypeError: The value cannot be converted because it is not an integer.");
  e.expectEval("takeUint8(Number.POSITIVE_INFINITY)", "throws",
      "TypeError: The value cannot be converted because it is not an integer.");
}

// ========================================================================================

struct Int16Context: public ContextGlobalObject {
  kj::String takeInt16(int16_t i) {
    return kj::str("int16_t: ", i);
  }
  kj::String takeUint16(uint16_t i) {
    return kj::str("uint16_t: ", i);
  }
  int16_t returnInt16() {
    return 123;
  }
  uint16_t returnUint16() {
    return 123;
  }
  JSG_RESOURCE_TYPE(Int16Context) {
    JSG_METHOD(takeInt16);
    JSG_METHOD(takeUint16);
    JSG_METHOD(returnInt16);
    JSG_METHOD(returnUint16);
  }
};
JSG_DECLARE_ISOLATE_TYPE(Int16Isolate, Int16Context);

KJ_TEST("int16 integers") {
  Evaluator<Int16Context, Int16Isolate> e(v8System);
  e.expectEval("takeInt16(123)", "string", "int16_t: 123");
  e.expectEval("takeUint16(123)", "string", "uint16_t: 123");
  e.expectEval("returnInt16()", "number", "123");
  e.expectEval("returnUint16()", "number", "123");

  e.expectEval("takeInt16(1)", "string", "int16_t: 1");
  e.expectEval("takeInt16(-1)", "string", "int16_t: -1");
  e.expectEval("takeInt16(123.5)", "string", "int16_t: 123");

  e.expectEval("takeInt16(32767)", "string", "int16_t: 32767");
  e.expectEval("takeInt16(-32768)", "string", "int16_t: -32768");
  e.expectEval("takeUint16(65535)", "string", "uint16_t: 65535");

  e.expectEval("takeUint16(-1)", "throws",
      "TypeError: The value cannot be converted because it is negative and this "
      "API expects a positive number.");
  e.expectEval("takeInt16(32768)", "throws",
      "TypeError: Value out of range. Must be between "
      "-32768 and 32767 (inclusive).");
  e.expectEval("takeInt16(-32769)", "throws",
      "TypeError: Value out of range. Must be between "
      "-32768 and 32767 (inclusive).");
  e.expectEval("takeInt16(Number.MAX_SAFE_INTEGER)", "throws",
      "TypeError: Value out of range. Must be between "
      "-32768 and 32767 (inclusive).");
  e.expectEval("takeInt16(-Number.MAX_SAFE_INTEGER)", "throws",
      "TypeError: Value out of range. Must be between "
      "-32768 and 32767 (inclusive).");
}

KJ_TEST("int16 integers truncate before the range check") {
  Evaluator<Int16Context, Int16Isolate> e(v8System);
  e.expectEval("takeInt16(32767.5)", "string", "int16_t: 32767");
  e.expectEval("takeInt16(-32768.5)", "string", "int16_t: -32768");
  e.expectEval("takeUint16(65535.5)", "string", "uint16_t: 65535");
  e.expectEval("takeUint16(-0.5)", "string", "uint16_t: 0");
  e.expectEval("takeInt16(32768)", "throws",
      "TypeError: Value out of range. Must be between "
      "-32768 and 32767 (inclusive).");
  e.expectEval("takeInt16(-32769)", "throws",
      "TypeError: Value out of range. Must be between "
      "-32768 and 32767 (inclusive).");
  e.expectEval("takeUint16(65536)", "throws",
      "TypeError: Value out of range. Must be less than or equal to 65535.");
  e.expectEval("takeUint16(-1)", "throws",
      "TypeError: The value cannot be converted because it is negative and this "
      "API expects a positive number.");
  e.expectEval("takeInt16(Number.NaN)", "throws",
      "TypeError: The value cannot be converted because it is not an integer.");
}

// ========================================================================================

struct DoubleContext: public ContextGlobalObject {
  kj::String takeDouble(double d) {
    return kj::str("double: ", d);
  }
  double returnDouble() {
    return 123.5;
  }

  JSG_RESOURCE_TYPE(DoubleContext) {
    JSG_NESTED_TYPE(NumberBox);
    JSG_METHOD(takeDouble);
    JSG_METHOD(returnDouble);
  }
};
JSG_DECLARE_ISOLATE_TYPE(DoubleIsolate, DoubleContext, NumberBox);

KJ_TEST("floating points") {
  Evaluator<DoubleContext, DoubleIsolate> e(v8System);
  e.expectEval("takeDouble(123)", "string", "double: 123");
  e.expectEval("takeDouble(123.5)", "string", "double: 123.5");
  e.expectEval("takeDouble('123')", "string", "double: 123");
  e.expectEval("takeDouble(' \\r\\n123')", "string", "double: 123");
  e.expectEval("takeDouble('0x7b')", "string", "double: 123");
  e.expectEval("takeDouble(true)", "string", "double: 1");
  e.expectEval("takeDouble(Number.MAX_SAFE_INTEGER)", "string", "double: 9007199254740991");
  e.expectEval("takeDouble({ valueOf: function() { return 456.7; } })", "string", "double: 456.7");
  e.expectEval("returnDouble()", "number", "123.5");

  e.expectEval("takeDouble([Symbol.iterator])", "throws",
      "TypeError: Cannot convert a Symbol value to a string");
  e.expectEval("takeDouble('123asdf')", "string", "double: nan");
  e.expectEval("takeDouble('asdf123')", "string", "double: nan");
  e.expectEval("takeDouble(null)", "string", "double: 0");
  e.expectEval("takeDouble(undefined)", "string", "double: nan");
  e.expectEval("takeDouble(Number.NaN)", "string", "double: nan");
  e.expectEval("takeDouble(Number.POSITIVE_INFINITY)", "string", "double: inf");
  e.expectEval("takeDouble(Number.NEGATIVE_INFINITY)", "string", "double: -inf");
  e.expectEval("takeDouble({})", "string", "double: nan");
  e.expectEval("takeDouble(new NumberBox(321))", "string", "double: nan");
}

// ========================================================================================

struct StringContext: public ContextGlobalObject {
  kj::String takeString(kj::String s) {
    return kj::mv(s);
  }
  JSG_RESOURCE_TYPE(StringContext) {
    JSG_METHOD(takeString);
  }
};
JSG_DECLARE_ISOLATE_TYPE(StringIsolate, StringContext);

KJ_TEST("kj::Strings") {
  Evaluator<StringContext, StringIsolate> e(v8System);
  e.expectEval("takeString(false)", "string", "false");
  e.expectEval("takeString(true)", "string", "true");
  e.expectEval("takeString(123)", "string", "123");
  e.expectEval("takeString(Number.NaN)", "string", "NaN");
  e.expectEval("takeString(Number.POSITIVE_INFINITY)", "string", "Infinity");
  e.expectEval("takeString(null)", "string", "null");
  e.expectEval("takeString(undefined)", "string", "undefined");
  e.expectEval("takeString('an actual string')", "string", "an actual string");
  e.expectEval(
      "takeString({ toString: function() { return 'toString()ed'; } })", "string", "toString()ed");
}

// ========================================================================================
struct USVStringContext: public ContextGlobalObject {
  jsg::USVString takeUSVString(jsg::USVString s) {
    return kj::mv(s);
  }

  JSG_RESOURCE_TYPE(USVStringContext) {
    JSG_METHOD(takeUSVString);
  }
};

JSG_DECLARE_ISOLATE_TYPE(USVStringIsolate, USVStringContext);

KJ_TEST("jsg::USVStrings") {
  Evaluator<USVStringContext, USVStringIsolate> e(v8System);
  e.expectEval("takeUSVString('hello world')", "string", "hello world");
  // From JS to C++: Characters forbidden in UTF-8, like unpaired surrogates, are replaced with the Unicode replacement character
  // From C++ to JS: The replacement character is valid and is converted from UTF-8 to UTF-16
  e.expectEval("takeUSVString('\\uD835x')", "string", u8"\uFFFDx");
  e.expectEval("takeUSVString('\\uD835x\\uDC53')", "string", u8"\uFFFDx\uFFFD");
}

// ========================================================================================
struct DOMStringContext: public ContextGlobalObject {
  jsg::DOMString takeDOMString(jsg::DOMString s) {
    return kj::mv(s);
  }

  JSG_RESOURCE_TYPE(DOMStringContext) {
    JSG_METHOD(takeDOMString);
  }
};

JSG_DECLARE_ISOLATE_TYPE(DOMStringIsolate, DOMStringContext);

KJ_TEST("jsg::DOMStrings") {
  Evaluator<DOMStringContext, DOMStringIsolate> e(v8System);
  e.expectEval("takeDOMString('hello world')", "string", "hello world");
  // From JS to C++: Characters forbidden in UTF-8, like unpaired surrogates, are encoded anyway making this a WTF-8 encoded value.
  // From C++ to JS: Each invalid byte in the encoding of the unpaired surrogate is replaced with the Unicode replacement character.
  // WTF, that's 3 replacement characters for each unpaired surrogate.
  // TODO(someday): Fix the conversion back into a V8 string such that we get back the WTF-16 value we had originally (an unpaired surrogate)
  e.expectEval("[...takeDOMString('\\uD835x')]", "object", u8"\uFFFD,\uFFFD,\uFFFD,x");
  e.expectEval("[...takeDOMString('\\uD835x\\uDC53')]", "object",
      u8"\uFFFD,\uFFFD,\uFFFD,x,\uFFFD,\uFFFD,\uFFFD");
}

// ========================================================================================

struct RawContext: public ContextGlobalObject {
  struct TwoValues {
    Value $foo;
    Value $bar;
    JSG_STRUCT($foo, $bar);
  };
  TwoValues twoValues(Value foo, Value bar) {
    return {kj::mv(foo), kj::mv(bar)};
  }
  JSG_RESOURCE_TYPE(RawContext) {
    JSG_METHOD(twoValues);
  }
};
JSG_DECLARE_ISOLATE_TYPE(RawIsolate, RawContext, RawContext::TwoValues);

KJ_TEST("Raw Values") {
  Evaluator<RawContext, RawIsolate> e(v8System);
  e.expectEval("JSON.stringify(twoValues({baz: 123}, 'abcd'))",

      "string", "{\"foo\":{\"baz\":123},\"bar\":\"abcd\"}");
}

// ========================================================================================

struct DateContext: public ContextGlobalObject {
  kj::Date takeDate(kj::Date date) {
    return date;
  }
  JSG_RESOURCE_TYPE(DateContext) {
    JSG_METHOD(takeDate);
  }
};
JSG_DECLARE_ISOLATE_TYPE(DateIsolate, DateContext);

KJ_TEST("Date Values") {
  Evaluator<DateContext, DateIsolate> e(v8System);
  e.expectEval("takeDate(new Date('2022-01-22T00:54:57.893Z')).toUTCString()", "string",
      "Sat, 22 Jan 2022 00:54:57 GMT");
  e.expectEval("takeDate(12345).valueOf()", "number", "12345");
  e.expectEval("takeDate(8640000000000000).valueOf()", "throws",
      "TypeError: This API doesn't support dates after 2189."),
      e.expectEval("takeDate(-8640000000000000).valueOf()", "throws",
          "TypeError: This API doesn't support dates before 1687."),
      e.expectEval("takeDate(1/0)", "throws",
          "TypeError: The value cannot be converted because it is not a valid Date."),
      e.expectEval("takeDate(new Date(1/0))", "throws",
          "TypeError: The value cannot be converted because it is not a valid Date."),
      e.expectEval("takeDate(new Date('1800-01-22T00:54:57.893Z')).toUTCString()", "string",
          "Wed, 22 Jan 1800 00:54:57 GMT");
  e.expectEval("takeDate('2022-01-22T00:54:57.893Z')", "throws",
      "TypeError: Failed to execute 'takeDate' on 'DateContext': parameter "
      "1 is not of type 'date'.");
}

// ========================================================================================

struct ArrayContext: public ContextGlobalObject {
  kj::Array<int> takeArray(kj::Array<int> array) {
    // The ArrayWrapper uses a stack array with a max size of 64. This is just a
    // quick test to ensure that arrays larger than that are properly supported.
    KJ_ASSERT(array.size() == 65);
    KJ_ASSERT(array[64] == 1);
    return kj::mv(array);
  }
  kj::Array<int> takeArguments(int i, Arguments<int> array) {
    KJ_ASSERT(i == 123);
    return kj::mv(array);
  }
  JSG_RESOURCE_TYPE(ArrayContext) {
    JSG_METHOD(takeArray);
    JSG_METHOD(takeArguments);
  }
};
JSG_DECLARE_ISOLATE_TYPE(ArrayIsolate, ArrayContext);

KJ_TEST("Array Values") {
  Evaluator<ArrayContext, ArrayIsolate> e(v8System);
  e.expectEval("m = Array(65); m[64] = 1; takeArray(m)[64]", "number", "1");

  e.expectEval("takeArguments(123, 456, 789, 321).join(', ')", "string", "456, 789, 321");
}

// ========================================================================================

struct SetContext: public ContextGlobalObject {
  kj::HashSet<kj::String> takeSet(kj::HashSet<kj::String> set) {
    KJ_ASSERT(set.contains("42"_kj));
    return kj::mv(set);
  }
  kj::HashSet<kj::String> returnStrings(int i, int j, int k) {
    auto result = kj::HashSet<kj::String>();
    result.insert(kj::str(i));
    result.insert(kj::str(j));
    result.insert(kj::str(k));
    return kj::mv(result);
  }
  JSG_RESOURCE_TYPE(SetContext) {
    JSG_METHOD(takeSet);
    JSG_METHOD(returnStrings);
  }
};
JSG_DECLARE_ISOLATE_TYPE(SetIsolate, SetContext);

KJ_TEST("Set Values") {
  Evaluator<SetContext, SetIsolate> e(v8System);
  e.expectEval("m = new Set(); m.add('42'); takeSet(m).has('42')", "boolean", "true");
  e.expectEval(
      "const toString = () => '42'; takeSet(new Set([{ toString }, { toString }])).has('42')",
      "throws", "TypeError: Duplicate values in the set after unwrapping.");

  e.expectEval("returnStrings(123, 1024, 456).has('1024')", "boolean", "true");
}

// ========================================================================================

struct SequenceContext: public ContextGlobalObject {
  Sequence<kj::String> testSequence(Sequence<kj::String> sequence) {
    KJ_ASSERT(sequence.size() == 2);
    KJ_ASSERT(sequence[0] == "a");
    KJ_ASSERT(sequence[1] == "b");
    return kj::mv(sequence);
  }

  Sequence<int> testInt(Sequence<int> sequence) {
    KJ_ASSERT(sequence.size(), 2);
    return kj::mv(sequence);
  }

  struct Foo {
    kj::String a;
    JSG_STRUCT(a);
  };

  Sequence<Foo> testFoo(Sequence<Foo> sequence) {
    KJ_ASSERT(sequence.size() == 1);
    return kj::mv(sequence);
  }

  // Because the kj::OneOf lists kj::String separately, and because JavaScript
  // strings are technically iterable, we want to make sure that the Sequence
  // ignores strings.
  bool oneof(kj::OneOf<kj::String, Sequence<kj::String>> input) {
    KJ_SWITCH_ONEOF(input) {
      KJ_CASE_ONEOF(str, kj::String) {
        KJ_ASSERT(str == "aa");
        return true;
      }
      KJ_CASE_ONEOF(seq, Sequence<kj::String>) {
        KJ_ASSERT(seq[0] == "b");
        KJ_ASSERT(seq[1] == "b");
        return true;
      }
    }
    KJ_UNREACHABLE;
  }

  JSG_RESOURCE_TYPE(SequenceContext) {
    JSG_METHOD(testSequence);
    JSG_METHOD(testInt);
    JSG_METHOD(testFoo);
    JSG_METHOD(oneof);
  }
};
JSG_DECLARE_ISOLATE_TYPE(SequenceIsolate, SequenceContext, SequenceContext::Foo);

KJ_TEST("Sequence Values") {
  Evaluator<SequenceContext, SequenceIsolate> e(v8System);
  e.expectEval("testSequence(['a', 'b']).join('')", "string", "ab");
  e.expectEval("const val = {*[Symbol.iterator]() { yield 'a'; yield 'b'; }};"
               "testSequence(val).join('')",
      "string", "ab");
  e.expectEval("testInt([1,2]).join('')", "string", "12");
  e.expectEval("testInt([1,'2']).join('')", "string", "12");
  e.expectEval("testInt([1,'a']).join('')", "string", "10");
  e.expectEval("testInt([1,null]).join('')", "string", "10");
  e.expectEval("testInt([1,NaN]).join('')", "string", "10");
  e.expectEval("testFoo([{a:'a'}])[0].a", "string", "a");
  e.expectEval("oneof('aa')", "boolean", "true");
  e.expectEval("oneof(['b', 'b'])", "boolean", "true");
  e.expectEval("testFoo({a:'a'})", "throws",
      "TypeError: Failed to execute 'testFoo' on 'SequenceContext': parameter 1 is not of type 'Sequence'.");
}

// ========================================================================================

struct NonCoercibleContext: public ContextGlobalObject {
  struct NonCoercibleStruct {
    NonCoercible<kj::String> string;
    NonCoercible<bool> boolean;
    NonCoercible<double> number;

    JSG_STRUCT(string, boolean, number);
  };

  template <CoercibleType T>
  bool test(NonCoercible<T>) {
    return true;
  }

  template <CoercibleType T>
  bool testCoerced(T) {
    return true;
  }

  bool testMaybeString(Optional<NonCoercible<kj::String>> value) {
    KJ_IF_SOME(v, value) {
      KJ_ASSERT(v.value != "null"_kj);
    }
    return true;
  }

  bool testMaybeStringCoerced(Optional<kj::String> value) {
    KJ_ASSERT(KJ_ASSERT_NONNULL(value) == "null"_kj);
    return true;
  }

  bool testOneOf(kj::OneOf<NonCoercible<bool>, NonCoercible<kj::String>> value) {
    return true;
  }

  NonCoercible<kj::String> returnString() {
    return {.value = kj::str("string")};
  }

  NonCoercible<bool> returnBoolean() {
    return {.value = true};
  }

  NonCoercible<double> returnNumber() {
    return {.value = 123};
  }

  NonCoercibleStruct returnStruct() {
    return {
      .string = {.value = kj::str("struct")},
      .boolean = {.value = false},
      .number = {.value = 456},
    };
  }

  JSG_RESOURCE_TYPE(NonCoercibleContext) {
    JSG_METHOD_NAMED(testString, template test<kj::String>);
    JSG_METHOD_NAMED(testStringCoerced, template testCoerced<kj::String>);
    JSG_METHOD_NAMED(testUSVString, template test<jsg::USVString>);
    JSG_METHOD_NAMED(testUSVStringCoerced, template testCoerced<jsg::USVString>);
    JSG_METHOD_NAMED(testDOMString, template test<jsg::DOMString>);
    JSG_METHOD_NAMED(testDOMStringCoerced, template testCoerced<jsg::DOMString>);
    JSG_METHOD_NAMED(testBoolean, template test<bool>);
    JSG_METHOD_NAMED(testBooleanCoerced, template testCoerced<bool>);
    JSG_METHOD_NAMED(testDouble, template test<double>);
    JSG_METHOD_NAMED(testDoubleCoerced, template testCoerced<double>);
    JSG_METHOD(testMaybeString);
    JSG_METHOD(testMaybeStringCoerced);
    JSG_METHOD(testOneOf);
    JSG_METHOD(returnString);
    JSG_METHOD(returnBoolean);
    JSG_METHOD(returnNumber);
    JSG_METHOD(returnStruct);
  }
};
JSG_DECLARE_ISOLATE_TYPE(
    NonCoercibleIsolate, NonCoercibleContext, NonCoercibleContext::NonCoercibleStruct);

KJ_TEST("NonCoercible Values") {
  Evaluator<NonCoercibleContext, NonCoercibleIsolate> e(v8System);
  e.expectEval("testString('')", "boolean", "true");
  e.expectEval("testString(null)", "throws",
      "TypeError: Failed to execute 'testString' on 'NonCoercibleContext': parameter 1 is "
      "not of type 'string'.");
  e.expectEval("testString({})", "throws",
      "TypeError: Failed to execute 'testString' on 'NonCoercibleContext': parameter 1 is "
      "not of type 'string'.");
  e.expectEval("testString(1)", "throws",
      "TypeError: Failed to execute 'testString' on 'NonCoercibleContext': parameter 1 is "
      "not of type 'string'.");
  e.expectEval("testStringCoerced('')", "boolean", "true");
  e.expectEval("testStringCoerced(null)", "boolean", "true");
  e.expectEval("testStringCoerced({})", "boolean", "true");
  e.expectEval("testStringCoerced(1)", "boolean", "true");

  e.expectEval("testUSVString('hi')", "boolean", "true");
  e.expectEval("testUSVString(null)", "throws",
      "TypeError: Failed to execute 'testUSVString' on 'NonCoercibleContext': parameter 1 is "
      "not of type 'USVString'.");
  e.expectEval("testUSVStringCoerced('hi')", "boolean", "true");
  e.expectEval("testUSVStringCoerced(null)", "boolean", "true");

  e.expectEval("testDOMString('hi')", "boolean", "true");
  e.expectEval("testDOMString(null)", "throws",
      "TypeError: Failed to execute 'testDOMString' on 'NonCoercibleContext': parameter 1 is "
      "not of type 'DOMString'.");
  e.expectEval("testDOMStringCoerced('hi')", "boolean", "true");
  e.expectEval("testDOMStringCoerced(null)", "boolean", "true");

  e.expectEval("testBoolean(true)", "boolean", "true");
  e.expectEval("testBoolean(null)", "throws",
      "TypeError: Failed to execute 'testBoolean' on 'NonCoercibleContext': parameter 1 is"
      " not of type 'boolean'.");
  e.expectEval("testBooleanCoerced(true)", "boolean", "true");
  e.expectEval("testBooleanCoerced(null)", "boolean", "true");

  e.expectEval("testDouble(1.1)", "boolean", "true");
  e.expectEval("testDouble(Infinity)", "boolean", "true");
  e.expectEval("testDouble(NaN)", "boolean", "true");
  e.expectEval("testDouble(null)", "throws",
      "TypeError: Failed to execute 'testDouble' on 'NonCoercibleContext': parameter 1 is"
      " not of type 'number'.");
  e.expectEval("testDoubleCoerced(1.1)", "boolean", "true");
  e.expectEval("testDoubleCoerced(null)", "boolean", "true");

  e.expectEval("testMaybeString('')", "boolean", "true");
  e.expectEval("testMaybeString(undefined)", "boolean", "true");
  e.expectEval("testMaybeString(null)", "throws",
      "TypeError: Failed to execute 'testMaybeString' on 'NonCoercibleContext': parameter"
      " 1 is not of type 'string'.");
  e.expectEval("testMaybeString(1)", "throws",
      "TypeError: Failed to execute 'testMaybeString' on 'NonCoercibleContext': parameter"
      " 1 is not of type 'string'.");

  e.expectEval("testMaybeStringCoerced(null)", "boolean", "true");

  e.expectEval("testOneOf(false)", "boolean", "true");
  e.expectEval("testOneOf('')", "boolean", "true");
  e.expectEval("testOneOf(new String(''))", "throws",
      "TypeError: Failed to execute 'testOneOf' on 'NonCoercibleContext': parameter 1 is"
      " not of type 'boolean or string'.");

  e.expectEval("returnString()", "string", "string");
  e.expectEval("returnBoolean()", "boolean", "true");
  e.expectEval("returnNumber()", "number", "123");
  e.expectEval("JSON.stringify(returnStruct())", "string",
      "{\"string\":\"struct\",\"boolean\":false,\"number\":456}");
}

// ========================================================================================

struct RequiredContext: public ContextGlobalObject {
  struct RequiredStruct {
    Required<kj::String> str;
    Optional<kj::String> opt;

    JSG_STRUCT(str, opt);
  };

  kj::String readStruct(RequiredStruct s) {
    return kj::str(s.str, ", ", s.opt.orDefault(kj::str("none")));
  }

  RequiredStruct returnStruct() {
    return {.str = kj::str("struct")};
  }

  JSG_RESOURCE_TYPE(RequiredContext) {
    JSG_METHOD(readStruct);
    JSG_METHOD(returnStruct);
  }
};
JSG_DECLARE_ISOLATE_TYPE(RequiredIsolate, RequiredContext, RequiredContext::RequiredStruct);

KJ_TEST("Required Values") {
  Evaluator<RequiredContext, RequiredIsolate> e(v8System);
  e.expectEval("readStruct({str: 'foo', opt: 'bar'})", "string", "foo, bar");
  e.expectEval("readStruct({str: 'foo'})", "string", "foo, none");
  // Values other than undefined are still coerced.
  e.expectEval("readStruct({str: 123})", "string", "123, none");
  e.expectEval("readStruct({str: null})", "string", "null, none");
  e.expectEval("readStruct({str: 'undefined'})", "string", "undefined, none");

  e.expectEval("readStruct({})", "throws",
      "TypeError: Incorrect type for the 'str' field on 'RequiredStruct': the provided value is "
      "not of type 'string'.");
  e.expectEval("readStruct({str: undefined, opt: 'bar'})", "throws",
      "TypeError: Incorrect type for the 'str' field on 'RequiredStruct': the provided value is "
      "not of type 'string'.");

  e.expectEval("JSON.stringify(returnStruct())", "string", "{\"str\":\"struct\"}");
}

// ========================================================================================

struct MemoizedIdentityContext: public ContextGlobalObject {
  static constexpr kj::Date DATE = kj::UNIX_EPOCH + 123 * kj::MILLISECONDS;
  MemoizedIdentity<kj::Date> date = DATE;

  kj::Date getDate() {
    return DATE;
  }

  MemoizedIdentity<kj::Date>& getDateMemoized() {
    return date;
  }

  JSG_RESOURCE_TYPE(MemoizedIdentityContext) {
    JSG_METHOD(getDate);
    JSG_METHOD(getDateMemoized);
  }
};
JSG_DECLARE_ISOLATE_TYPE(MemoizedIdentityIsolate, MemoizedIdentityContext);

KJ_TEST("MemoizedIdentity Values") {
  Evaluator<MemoizedIdentityContext, MemoizedIdentityIsolate> e(v8System);
  e.expectEval("getDate() === getDate()", "boolean", "false");
  e.expectEval("getDateMemoized() === getDateMemoized()", "boolean", "true");
}

// ========================================================================================

struct IdentifiedContext: public ContextGlobalObject {
  kj::String compare(jsg::Lock& js, Identified<kj::Date> a, Identified<kj::Date> b) {
    bool result = a.identity == b.identity;
    KJ_EXPECT(a.identity.hashCode() != 0);
    KJ_EXPECT(b.identity.hashCode() != 0);
    if (result) {
      KJ_EXPECT(a.identity.hashCode() == b.identity.hashCode());
    }
    KJ_EXPECT(a.identity.hashCode() ==
        kj::hashCode(a.identity.getHandle(js.v8Isolate)->GetIdentityHash()));
    KJ_EXPECT(b.identity.hashCode() ==
        kj::hashCode(b.identity.getHandle(js.v8Isolate)->GetIdentityHash()));

    return kj::str(result, ' ', a.unwrapped - b.unwrapped);
  }

  JSG_RESOURCE_TYPE(IdentifiedContext) {
    JSG_METHOD(compare);
  }
};
JSG_DECLARE_ISOLATE_TYPE(IdentifiedIsolate, IdentifiedContext);

KJ_TEST("Identified values") {
  Evaluator<IdentifiedContext, IdentifiedIsolate> e(v8System);

  e.expectEval("compare(new Date(123), new Date(123))", "string", "false 0ns");
  e.expectEval("compare(new Date(456), new Date(123))", "string", "false 333ms");
  e.expectEval("let d = new Date(123); compare(d, d)", "string", "true 0ns");
}

// ========================================================================================

struct ExceptionContext: public ContextGlobalObject {

  kj::String testToException(kj::Exception exception) {
    return kj::str(exception.getDescription());
  }

  kj::Exception testFromException(int n) {
    switch (n) {
      case 1:
        return JSG_KJ_EXCEPTION(FAILED, TypeError, "boom");
      case 2:
        return JSG_KJ_EXCEPTION(FAILED, DOMAbortError, "boom");
    }
    KJ_UNREACHABLE;
  }

  JSG_RESOURCE_TYPE(ExceptionContext) {
    JSG_METHOD(testToException);
    JSG_METHOD(testFromException);
  }
};
JSG_DECLARE_ISOLATE_TYPE(ExceptionIsolate, ExceptionContext);

KJ_TEST("kj::Exception wrapper works") {
  Evaluator<ExceptionContext, ExceptionIsolate> e(v8System);

  e.expectEval("testToException(new DOMException('boom', 'AbortError'))", "string",
      "jsg.DOMException(AbortError): boom");
  e.expectEval("testToException(new SyntaxError('boom'))", "string", "jsg.SyntaxError: boom");
  e.expectEval("testToException(undefined)", "string", "jsg.Error: undefined");
  e.expectEval("testToException(1)", "string", "jsg.Error: 1");

  e.expectEval("testFromException(1)", "object", "TypeError: boom");
  e.expectEval("testFromException(2)", "object", "AbortError: boom");
}

// ========================================================================================
// SelfConvertible

// A simple self-converting type that wraps/unwraps a number.
struct SelfConvertibleNumber {
  double value;

  static v8::Local<v8::Value> jsgWrap(auto& typeWrapper,
      Lock& js,
      v8::Local<v8::Context> context,
      kj::Maybe<v8::Local<v8::Object>> creator,
      SelfConvertibleNumber self) {
    return v8::Number::New(js.v8Isolate, self.value);
  }

  static kj::Maybe<SelfConvertibleNumber> jsgTryUnwrap(auto& typeWrapper,
      Lock& js,
      v8::Local<v8::Context> context,
      v8::Local<v8::Value> handle,
      kj::Maybe<v8::Local<v8::Object>> parentObject) {
    if (handle->IsNumber()) {
      return SelfConvertibleNumber{handle.As<v8::Number>()->Value()};
    }
    return kj::none;
  }
};

// A self-converting type that uses the typeWrapper to recursively convert an inner value.
struct SelfConvertiblePair {
  kj::String first;
  double second;

  static v8::Local<v8::Value> jsgWrap(auto& typeWrapper,
      Lock& js,
      v8::Local<v8::Context> context,
      kj::Maybe<v8::Local<v8::Object>> creator,
      SelfConvertiblePair self) {
    auto first = jsg::JsValue(typeWrapper.wrap(js, context, creator, kj::mv(self.first)));
    auto second = jsg::JsValue(typeWrapper.wrap(js, context, creator, kj::mv(self.second)));
    auto obj = js.obj();
    obj.set(js, "first", first);
    obj.set(js, "second", second);
    return obj;
  }

  static kj::Maybe<SelfConvertiblePair> jsgTryUnwrap(auto& typeWrapper,
      Lock& js,
      v8::Local<v8::Context> context,
      v8::Local<v8::Value> handle,
      kj::Maybe<v8::Local<v8::Object>> parentObject) {
    if (!handle->IsObject()) return kj::none;
    auto jsobj = handle.As<v8::Object>();
    auto obj = jsg::JsObject(jsobj);
    auto firstVal = obj.get(js, "first");
    auto secondVal = obj.get(js, "second");

    auto first =
        typeWrapper.tryUnwrap(js, context, firstVal, static_cast<kj::String*>(nullptr), jsobj);
    auto second =
        typeWrapper.tryUnwrap(js, context, secondVal, static_cast<double*>(nullptr), jsobj);

    KJ_IF_SOME(f, first) {
      KJ_IF_SOME(s, second) {
        return SelfConvertiblePair{kj::mv(f), s};
      }
    }
    return kj::none;
  }
};

// A resource type that SelfConvertibleDelegated delegates its RTTI to.
struct DelegateTarget: public Object {
  JSG_RESOURCE_TYPE(DelegateTarget) {}
};

// A self-converting type that describes itself as DelegateTarget.
struct SelfConvertibleDelegated {
  double value;

  using JsgRttiDelegate = Ref<DelegateTarget>;

  static v8::Local<v8::Value> jsgWrap(auto& typeWrapper,
      Lock& js,
      v8::Local<v8::Context> context,
      kj::Maybe<v8::Local<v8::Object>> creator,
      SelfConvertibleDelegated self) {
    return v8::Number::New(js.v8Isolate, self.value);
  }

  static kj::Maybe<SelfConvertibleDelegated> jsgTryUnwrap(auto& typeWrapper,
      Lock& js,
      v8::Local<v8::Context> context,
      v8::Local<v8::Value> handle,
      kj::Maybe<v8::Local<v8::Object>> parentObject) {
    if (handle->IsNumber()) {
      return SelfConvertibleDelegated{handle.As<v8::Number>()->Value()};
    }
    return kj::none;
  }
};

// A self-converting type that describes itself as an object. It is not a resource, so type
// errors keep its own name.
struct SelfConvertibleObjectLike {
  double value;

  using JsgRttiDelegate = JsObject;

  static v8::Local<v8::Value> jsgWrap(auto& typeWrapper,
      Lock& js,
      v8::Local<v8::Context> context,
      kj::Maybe<v8::Local<v8::Object>> creator,
      SelfConvertibleObjectLike self) {
    return v8::Number::New(js.v8Isolate, self.value);
  }

  static kj::Maybe<SelfConvertibleObjectLike> jsgTryUnwrap(auto& typeWrapper,
      Lock& js,
      v8::Local<v8::Context> context,
      v8::Local<v8::Value> handle,
      kj::Maybe<v8::Local<v8::Object>> parentObject) {
    if (handle->IsNumber()) {
      return SelfConvertibleObjectLike{handle.As<v8::Number>()->Value()};
    }
    return kj::none;
  }
};

struct SelfConvertibleContext: public ContextGlobalObject {
  // Simple round-trip: accept and return SelfConvertibleNumber.
  SelfConvertibleNumber doubleIt(SelfConvertibleNumber n) {
    return SelfConvertibleNumber{n.value * 2};
  }

  // Round-trip using the recursive-conversion type.
  SelfConvertiblePair swapPair(SelfConvertiblePair p) {
    return SelfConvertiblePair{kj::str(p.second), p.first.parseAs<double>()};
  }

  // Return a SelfConvertibleNumber (tests wrapping).
  SelfConvertibleNumber makeNumber(double v) {
    return SelfConvertibleNumber{v};
  }

  // Accept a SelfConvertibleNumber (tests unwrapping).
  double readNumber(SelfConvertibleNumber n) {
    return n.value;
  }

  double readDelegated(SelfConvertibleDelegated n) {
    return n.value;
  }

  double readObjectLike(SelfConvertibleObjectLike n) {
    return n.value;
  }

  JSG_RESOURCE_TYPE(SelfConvertibleContext) {
    JSG_METHOD(doubleIt);
    JSG_METHOD(swapPair);
    JSG_METHOD(makeNumber);
    JSG_METHOD(readNumber);
    JSG_METHOD(readDelegated);
    JSG_METHOD(readObjectLike);
  }
};
JSG_DECLARE_ISOLATE_TYPE(SelfConvertibleIsolate, SelfConvertibleContext, DelegateTarget);

KJ_TEST("SelfConvertible basic wrap/unwrap") {
  Evaluator<SelfConvertibleContext, SelfConvertibleIsolate> e(v8System);
  // Round-trip through C++.
  e.expectEval("doubleIt(21)", "number", "42");
  // Wrapping only.
  e.expectEval("makeNumber(99)", "number", "99");
  // Unwrapping only.
  e.expectEval("readNumber(7.5)", "number", "7.5");
  // Type mismatch: string is not a number, tryUnwrap returns none, TypeError thrown.
  e.expectEval("readNumber('hello')", "throws",
      "TypeError: Failed to execute 'readNumber' on 'SelfConvertibleContext': "
      "parameter 1 is not of type 'SelfConvertibleNumber'.");
}

KJ_TEST("SelfConvertible with a resource RTTI delegate is named as its delegate in type errors") {
  Evaluator<SelfConvertibleContext, SelfConvertibleIsolate> e(v8System);
  e.expectEval("readDelegated(7.5)", "number", "7.5");
  e.expectEval("readDelegated('hello')", "throws",
      "TypeError: Failed to execute 'readDelegated' on 'SelfConvertibleContext': "
      "parameter 1 is not of type 'DelegateTarget'.");
}

KJ_TEST("SelfConvertible with a non-resource RTTI delegate keeps its own name in type errors") {
  Evaluator<SelfConvertibleContext, SelfConvertibleIsolate> e(v8System);
  e.expectEval("readObjectLike(7.5)", "number", "7.5");
  e.expectEval("readObjectLike('hello')", "throws",
      "TypeError: Failed to execute 'readObjectLike' on 'SelfConvertibleContext': "
      "parameter 1 is not of type 'SelfConvertibleObjectLike'.");
}

KJ_TEST("SelfConvertible with recursive typeWrapper usage") {
  Evaluator<SelfConvertibleContext, SelfConvertibleIsolate> e(v8System);
  // SelfConvertiblePair uses typeWrapper to convert inner kj::String and double.
  e.expectEval("var p = swapPair({first: '7.5', second: 42});\n"
               "p.first + ':' + p.second",
      "string", "42:7.5");
  e.expectEval("var p = swapPair({first: '3.14', second: 100});\n"
               "p.first + ':' + p.second",
      "string", "100:3.14");
}

}  // namespace
}  // namespace workerd::jsg::test
