// Runs every subject of a parity suite on every corpus value, and returns the outcomes as JSON:
// `[{name, side, section, outcomes: [[value id, outcome], ...]}, ...]`, in the order of the
// subjects and of the corpus.
//
// A suite's subjects file holds a function that takes the kit below and returns its subjects,
// each `{side, section, make, other, run, describe, names}`, which the kit's `probeSubject()`
// builds for a subject that calls a probe method:
// - `make` returns a new instance of the resource type the subject converts (or of some resource
//   type, if it converts none), and `other` one of an unrelated resource type;
// - `run(args)` runs the conversion with `args`, which is empty for `MISSING` and otherwise holds
//   the value;
// - `describe(result, x)` describes what `run` returned, given the instance `x` the value was
//   built from;
// - `names` maps the names in the subject's error messages that differ between the subjects of
//   a section (its method, its class, the resource type it expects) to the placeholders the
//   golden file uses in their place.
//
// An outcome is `returns <description>` or `throws <error>`, followed by the calls of user code
// the conversion made, in brackets, if it made any.
(corpus, defineSubjects) => {
  // Each resource the kit makes has its own label, so a description can tell the instance a value
  // was built from from any other.
  const labels = new WeakMap();
  let count = 0;
  const labelled = (make) => () => {
    const label = `resource ${count++}`;
    const value = make(label);
    labels.set(value, label);
    return value;
  };

  // A description of a value a conversion returned, given the instance `x` its argument was built
  // from.
  const describeValue = (value, x) => {
    if (value === x) return 'the instance';
    if (value === globalThis) return 'globalThis';
    if (labels.has(value)) return 'another resource';
    if (Array.isArray(value)) {
      return `[${value.map((element) => describeValue(element, x)).join(', ')}]`;
    }
    switch (typeof value) {
      case 'string':
        // Escaped beyond ASCII, so that U+FFFD and other characters a conversion may put in a
        // string can be told apart in the golden file.
        return JSON.stringify(value).replace(
          /[^\x20-\x7e]/g,
          (c) => `\\u${c.charCodeAt(0).toString(16).padStart(4, '0')}`
        );
      case 'number':
        return Object.is(value, -0) ? '-0' : String(value);
      case 'bigint':
        return `${value}n`;
      case 'object':
        return value === null ? 'null' : 'an object';
      case 'function':
        return 'a function';
      default:
        return String(value);
    }
  };

  const greeter = labelled((label) => cppProbe.newGreeter(label));
  const host = labelled((label) => rustProbe.newHost(label));

  // A subject that calls `method` of the global `probe` (`cppProbe` or `rustProbe`) with the
  // arguments. `run`, `describe`, `make` and `other` replace the defaults; `names` adds to the
  // placeholders for the method and the probe's class. Only the subject's own names are
  // replaced, so an error that names another subject's class still shows it.
  const probeSubject = ({
    side,
    section,
    probe,
    method,
    make = greeter,
    other = host,
    run = (args) => globalThis[probe][method](...args),
    describe = describeValue,
    names = {},
  }) => ({
    side,
    section,
    make,
    other,
    run,
    describe,
    names: {
      [method]: '<method>',
      [probe === 'cppProbe' ? 'ParityCppProbe' : 'ParityRustProbe']: '<probe>',
      ...names,
    },
  });

  // Merges groups of subjects, refusing a name two groups both use, which spreading them into one
  // object would let the later replace silently.
  const merge = (...groups) => {
    const merged = {};
    for (const group of groups) {
      for (const [name, subject] of Object.entries(group)) {
        if (name in merged) throw new Error(`two subjects are named ${name}`);
        merged[name] = subject;
      }
    }
    return merged;
  };

  const kit = { labels, describeValue, greeter, host, probeSubject, merge };
  const subjects = defineSubjects(kit);

  const describeError = (error, names) => {
    let text =
      error instanceof Error
        ? `${error.name}: ${error.message}`
        : `non-Error ${String(error)}`;
    // Longest first, so that a name inside another (`Host` in `takeHost`) is not replaced first.
    for (const name of Object.keys(names).sort((a, b) => b.length - a.length)) {
      text = text.split(name).join(names[name]);
    }
    // Escaped, so that a tab or a line break cannot break the golden file's lines, and a backslash
    // too, so that a line break and the two characters `\n` are told apart.
    return text.replace(/[\\\t\n\r]/g, (c) => JSON.stringify(c).slice(1, -1));
  };

  return JSON.stringify(
    Object.entries(subjects).map(([name, subject]) => {
      const outcomes = Object.entries(corpus.values).map(([id, build]) => {
        const calls = [];
        const x = subject.make();
        let value;
        try {
          value = build({
            x,
            other: subject.other,
            log: (call) => calls.push(call),
          });
        } catch (error) {
          return [id, `could not be built: ${describeError(error, {})}`];
        }
        const args = value === corpus.MISSING ? [] : [value];
        let outcome;
        try {
          outcome = `returns ${subject.describe(subject.run(args), x)}`;
        } catch (error) {
          outcome = `throws ${describeError(error, subject.names)}`;
        }
        return [
          id,
          calls.length > 0 ? `${outcome} [${calls.join(', ')}]` : outcome,
        ];
      });
      return { name, side: subject.side, section: subject.section, outcomes };
    })
  );
};
