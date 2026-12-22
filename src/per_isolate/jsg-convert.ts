'use strict';

// C++ JSG's conversions of an argument or a dictionary member to some C++
// types (jsg/value.h), for a bootstrap module that takes over an API whose
// C++ method takes one: each runs user code when and as JSG does, and throws
// JSG's error. jsg-sequence.ts has the conversion to a jsg::Sequence.

const {
  MathTrunc,
  NumberIsFinite,
  StringPrototypeToWellFormed,
  TypeError: TypeErrorCtor,
} = primordials;

const kIntOutOfRange =
  'Value out of range. Must be between -2147483648 and 2147483647 ' +
  '(inclusive).';

// `int`: ToNumber, which throws for a Symbol or a BigInt; NaN and the
// infinities become 0, and anything else is truncated, and must then be in
// range. -0 becomes 0.
function convertInt(value: unknown): number {
  const number = +(value as number);
  if (!NumberIsFinite(number)) return 0;
  const truncated = MathTrunc(number);
  if (truncated > 2147483647 || truncated < -2147483648) {
    throw new TypeErrorCtor(kIntOutOfRange);
  }
  return truncated | 0;
}

// `jsg::USVString`: ToString, which throws for a Symbol, with each lone
// surrogate replaced by U+FFFD.
function convertUSVString(value: unknown): string {
  return StringPrototypeToWellFormed(`${value as string}`);
}

export type JsgConversions = {
  convertInt: typeof convertInt;
  convertUSVString: typeof convertUSVString;
};

module.exports = {
  convertInt,
  convertUSVString,
};
