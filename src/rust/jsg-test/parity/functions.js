// The subjects of functions.golden: each converts a function, C++ JSG's jsg::Function or Rust
// JSG's jsg::Function, as an argument or as a struct's field, and calls it with no arguments,
// returning what it returned. The corpus's functions return `this`, so the outcome shows the
// receiver each side calls them with. See runner.js for what a subject holds and what the kit
// gives.
({ describeValue, probeSubject }) => {
  const argument = ({ side, probe }) =>
    probeSubject({
      side,
      section: 'function argument',
      probe,
      method: 'callFunction',
    });
  // Passes `{callback: value}`, or `{}` for MISSING, and describes a result that is that object
  // as `the struct object`.
  const field = ({ side, probe }) => {
    let holder;
    return probeSubject({
      side,
      section: 'function field',
      probe,
      method: 'callField',
      run: (args) => {
        holder = args.length === 0 ? {} : { callback: args[0] };
        return globalThis[probe].callField(holder);
      },
      describe: (result, x) =>
        result === holder ? 'the struct object' : describeValue(result, x),
    });
  };

  return {
    'C++ jsg::Function argument': argument({ side: 'cpp', probe: 'cppProbe' }),
    'Rust jsg::Function argument': argument({
      side: 'rust',
      probe: 'rustProbe',
    }),
    'C++ jsg::Function field': field({ side: 'cpp', probe: 'cppProbe' }),
    'Rust jsg::Function field': field({ side: 'rust', probe: 'rustProbe' }),
  };
};
