// The subjects of arrays.golden: each converts an array argument, C++ JSG's kj::Array<T> or Rust
// JSG's Vec<T>, and returns it. See runner.js for what a subject holds and what the kit gives.
//
// C++ JSG's jsg::Sequence<T>, which takes any iterable, has no Rust counterpart by design: a
// TypeScript facade over a Rust handle converts a sequence with the bootstrap's
// tryConvertSequence() (src/per_isolate/jsg-sequence.ts) before it calls the handle, and
// src/workerd/api/jsg-sequence-bootstrap-test.c++ holds that to C++ JSG.
({ probeSubject, merge }) => {
  const both = (name, section, method) => ({
    [`C++ kj::Array<${name}>`]: probeSubject({
      side: 'cpp',
      section,
      probe: 'cppProbe',
      method,
    }),
    [`Rust Vec<${name}>`]: probeSubject({
      side: 'rust',
      section,
      probe: 'rustProbe',
      method,
    }),
  });

  return merge(
    both('string', 'array of strings', 'takeStrings'),
    both('number', 'array of numbers', 'takeNumbers')
  );
};
