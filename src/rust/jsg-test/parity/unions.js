// The subjects of unions.golden: each converts a union argument (C++ JSG's kj::OneOf, Rust JSG's
// #[jsg_oneof]) whose variants are declared in the same order on both sides. The probe method
// returns `[variant, payload]`: the name of the variant that took the value, and what it holds,
// as a JavaScript value (a buffer as its length, a struct as its field). See runner.js for what a
// subject holds and what the kit gives.
({ describeValue, greeter, host, probeSubject, merge }) => {
  // The resource type a union of the section takes is the one `make` makes.
  const union = (options) =>
    probeSubject({
      ...options,
      describe: ([variant, payload], x) =>
        `${variant} ${describeValue(payload, x)}`,
      names: { [options.make === host ? 'Host' : 'TestCppGreeter']: '<T>' },
    });
  // A C++ subject and a Rust subject of the same union.
  const both = (name, section, method, extra = {}) => ({
    [`C++ ${name}`]: union({
      side: 'cpp',
      section,
      probe: 'cppProbe',
      method,
      ...extra,
    }),
    [`Rust ${name}`]: union({
      side: 'rust',
      section,
      probe: 'rustProbe',
      method,
      ...extra,
    }),
  });

  return merge(
    both(
      'string | number | boolean',
      'string or number or boolean',
      'pickStringNumberBoolean'
    ),
    both('number | boolean', 'number or boolean', 'pickNumberBoolean'),
    // The C++ subject takes jsg::Ref<TestCppGreeter> and the Rust one jsg_cpp::Ref<..>.
    both('C++ resource | string', 'resource or string', 'pickGreeterOrString'),
    // A Rust resource: C++ takes jsg_cpp::RustRef<..>, which Rust JSG decides, so that subject is
    // a Rust one too; Rust takes jsg::Rc<Host>.
    {
      'C++ jsg_cpp::RustRef | string': union({
        side: 'rust',
        section: 'resource or string',
        make: host,
        other: greeter,
        probe: 'cppProbe',
        method: 'pickHostOrString',
      }),
      'Rust jsg::Rc | string': union({
        side: 'rust',
        section: 'resource or string',
        make: host,
        other: greeter,
        probe: 'rustProbe',
        method: 'pickHostOrString',
      }),
    },
    both('struct | string', 'struct or string', 'pickStructOrString'),
    both('array of strings | string', 'array or string', 'pickArrayOrString'),
    // C++ takes kj::Array<kj::byte> and Rust jsg::Bytes.
    both('bytes | string', 'bytes or string', 'pickBytesOrString')
  );
};
