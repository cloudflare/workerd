'use strict';

const {
  GlobalThis,
  ObjectGetOwnPropertyDescriptor,
  ObjectHasOwn,
  ReflectSet,
  SafeMap,
} = primordials;
const { getBuffer, getProcess } = nativeOps('globals');
const target: { Buffer?: unknown; process?: unknown } = GlobalThis;
type Key = 'Buffer' | 'process';

// A native data property's descriptor calls its getter. Return a private
// marker during that call to distinguish our property from a replacement.
const marker = {};
let probing = false;
function hasOriginalProperty(key: Key): boolean {
  probing = true;
  try {
    const desc = ObjectGetOwnPropertyDescriptor(target, key);
    return (
      desc !== undefined && ObjectHasOwn(desc, 'value') && desc.value === marker
    );
  } finally {
    probing = false;
  }
}

// If the global is frozen before first read, ReflectSet returns false and the
// native property stays installed. Cache the resolved value per key so later
// reads avoid re-resolving and re-probing.
const frozenCache: Map<Key, unknown> = new SafeMap();

// V8's replace-on-read lazy property aborts if module evaluation modifies or
// deletes the property before the getter returns. Use a native data property
// instead and write the resolved value back only if our property survived.
function read(key: Key): unknown {
  if (probing) return marker;
  if (frozenCache.has(key)) return frozenCache.get(key);
  const value = key === 'Buffer' ? getBuffer() : getProcess();
  if (!hasOriginalProperty(key)) {
    return key in target ? target[key] : value;
  }
  if (!ReflectSet(target, key, value)) {
    frozenCache.set(key, value);
  }
  return value;
}

module.exports = {
  get Buffer(): unknown {
    return read('Buffer');
  },
  get process(): unknown {
    return read('process');
  },
};
