// The subjects of structs.golden: each converts a struct whose fields are named `type`, `class`
// and `two_words` in JavaScript, and returns it. C++ JSG writes them `type`, `$class` (a C++
// keyword, whose `$` JSG drops) and `two_words`; Rust JSG `r#type` (a Rust keyword), `class` and
// `two_words`. The outcome shows which names the conversion read, in what order, and which names
// the returned object has. See runner.js for what a subject holds and what the kit gives.
({ describeValue, probeSubject }) => {
  const describeStruct = (result, x) => {
    if (typeof result !== 'object' || result === null) {
      return describeValue(result, x);
    }
    const fields = Object.entries(result).map(
      ([name, value]) => `${name}: ${describeValue(value, x)}`
    );
    return `{${fields.join(', ')}}`;
  };
  const fields = ({ side, probe }) =>
    probeSubject({
      side,
      section: 'renamed fields',
      probe,
      method: 'takeFields',
      describe: describeStruct,
    });

  return {
    'C++ JSG_STRUCT': fields({ side: 'cpp', probe: 'cppProbe' }),
    'Rust #[jsg_struct]': fields({ side: 'rust', probe: 'rustProbe' }),
  };
};
