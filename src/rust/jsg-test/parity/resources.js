// The subjects of resources.golden: each unwraps a resource, as an argument or as the receiver of
// a method or a prototype property's getter. `cppProbe` (ParityCppProbe) and `rustProbe`
// (ParityRustProbe) are globals. See runner.js for what a subject holds and what the kit gives.
({ labels, greeter, host, probeSubject }) => {
  const argument = ({ type, ...options }) =>
    probeSubject({ ...options, section: 'argument', names: { [type]: '<T>' } });

  // Calls `call(receiver)`, which reads the method or getter from the prototype of an instance
  // made beforehand, so that the receiver need not have it.
  const receiver = ({ side, make, other, call, expected, member, type }) => ({
    side,
    section: 'receiver',
    make,
    other,
    run: (args) => call(args.length === 0 ? undefined : args[0]),
    describe: (result, x) =>
      result === expected(labels.get(x)) ? 'the instance' : 'another value',
    names: { [member]: '<member>', [type]: '<T>' },
  });
  const greeterPrototype = Object.getPrototypeOf(greeter());
  const hostPrototype = Object.getPrototypeOf(host());
  const getter = (prototype, name) =>
    Object.getOwnPropertyDescriptor(prototype, name).get;

  return {
    'C++ jsg::Ref<T> argument': argument({
      side: 'cpp',
      make: greeter,
      other: host,
      probe: 'cppProbe',
      method: 'takeGreeter',
      type: 'TestCppGreeter',
    }),
    'Rust jsg_cpp::Ref<T> argument': argument({
      side: 'rust',
      make: greeter,
      other: host,
      probe: 'rustProbe',
      method: 'takeGreeter',
      type: 'TestCppGreeter',
    }),
    'Rust jsg::Rc<R> argument': argument({
      side: 'rust',
      make: host,
      other: greeter,
      probe: 'rustProbe',
      method: 'takeHost',
      type: 'Host',
    }),
    // A Rust resource that C++ takes, as C++ takes an `ExecutionContext`. Rust JSG decides
    // whether the value is one, so this is a Rust subject.
    'C++ jsg_cpp::RustRef<T> argument': argument({
      side: 'rust',
      make: host,
      other: greeter,
      probe: 'cppProbe',
      method: 'takeHost',
      type: 'Host',
    }),

    'C++ method receiver': receiver({
      side: 'cpp',
      make: greeter,
      other: host,
      call: (self) => greeterPrototype.greet.call(self, 'x'),
      expected: (label) => `${label}, x`,
      member: 'greet',
      type: 'TestCppGreeter',
    }),
    'C++ prototype property receiver': receiver({
      side: 'cpp',
      make: greeter,
      other: host,
      call: (self) => getter(greeterPrototype, 'greeting').call(self),
      expected: (label) => label,
      member: 'greeting',
      type: 'TestCppGreeter',
    }),
    'Rust method receiver': receiver({
      side: 'rust',
      make: host,
      other: greeter,
      call: (self) => hostPrototype.describe.call(self),
      expected: (label) => label,
      member: 'describe',
      type: 'Host',
    }),
    'Rust prototype property receiver': receiver({
      side: 'rust',
      make: host,
      other: greeter,
      call: (self) => getter(hostPrototype, 'label').call(self),
      expected: (label) => label,
      member: 'label',
      type: 'Host',
    }),
  };
};
