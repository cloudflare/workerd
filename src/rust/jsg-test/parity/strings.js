// The subjects of strings.golden: each converts a string argument and returns it, so the outcome
// shows both what the conversion read and how the string converts back. See runner.js for what a
// subject holds and what the kit gives.
({ probeSubject }) => {
  return {
    'C++ kj::String': probeSubject({
      side: 'cpp',
      section: 'string',
      probe: 'cppProbe',
      method: 'takeString',
    }),
    'Rust jsg::Wtf8String': probeSubject({
      side: 'rust',
      section: 'string',
      probe: 'rustProbe',
      method: 'takeWtf8String',
    }),
    // jsg::USVString replaces each lone surrogate with U+FFFD, as Rust's String does, so String
    // is its counterpart, and is held to it alone; jsg::Wtf8String is kj::String's.
    'C++ jsg::USVString': probeSubject({
      side: 'cpp',
      section: 'USVString',
      probe: 'cppProbe',
      method: 'takeUsvString',
    }),
    'Rust String': probeSubject({
      side: 'rust',
      section: 'USVString',
      probe: 'rustProbe',
      method: 'takeString',
    }),
  };
};
