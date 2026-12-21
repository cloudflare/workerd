// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import { rejects, strictEqual, throws } from 'node:assert';
import {
  openSync,
  closeSync,
  readFileSync,
  writeFileSync,
  readSync,
  readvSync,
  writeSync,
  writevSync,
  read,
  readv,
  write,
  writev,
  promises,
} from 'node:fs';

// Node.js reads or writes at the fd's current position, and moves it on,
// when the position is null or negative (read() and readSync() take only
// -1 there).

// Calls a callback-style fs function and resolves with its first result.
function call(fn, ...args) {
  const { promise, resolve, reject } = Promise.withResolvers();
  fn(...args, (err, result) => (err ? reject(err) : resolve(result)));
  return promise;
}

export const writeSyncNegativePosition = {
  test() {
    for (const position of [-1, -2, -1n]) {
      const path = '/tmp/write-sync.txt';
      const fd = openSync(path, 'w+');
      strictEqual(writeSync(fd, Buffer.from('ab'), 0, 2, position), 2);
      strictEqual(writeSync(fd, Buffer.from('cd'), { position }), 2);
      strictEqual(writeSync(fd, 'ef', position), 2);
      strictEqual(writevSync(fd, [Buffer.from('gh')], position), 2);
      closeSync(fd);
      strictEqual(readFileSync(path, 'latin1'), 'abcdefgh');
    }
  },
};

export const writeNegativePosition = {
  async test() {
    const path = '/tmp/write-cb.txt';
    const fd = openSync(path, 'w+');
    strictEqual(await call(write, fd, Buffer.from('ab'), 0, 2, -1), 2);
    strictEqual(await call(writev, fd, [Buffer.from('cd')], -1), 2);
    closeSync(fd);
    strictEqual(readFileSync(path, 'latin1'), 'abcd');
  },
};

export const readSyncNegativePosition = {
  test() {
    writeFileSync('/tmp/read-sync.txt', 'abcdefgh');
    const buf = Buffer.alloc(2);
    for (const position of [-1, -1n]) {
      const fd = openSync('/tmp/read-sync.txt', 'r');
      strictEqual(readSync(fd, buf, 0, 2, position), 2);
      strictEqual(buf.toString(), 'ab');
      // A read at an explicit position doesn't move the fd's position.
      strictEqual(readSync(fd, buf, 0, 2, 6), 2);
      strictEqual(readSync(fd, buf, { position }), 2);
      strictEqual(buf.toString(), 'cd');
      strictEqual(readvSync(fd, [buf], position), 2);
      strictEqual(buf.toString(), 'ef');
      closeSync(fd);
    }

    const fd = openSync('/tmp/read-sync.txt', 'r');
    for (const position of [-2, -2n]) {
      throws(() => readSync(fd, buf, 0, 2, position), {
        code: 'ERR_OUT_OF_RANGE',
      });
    }
    closeSync(fd);
  },
};

export const readNegativePosition = {
  async test() {
    writeFileSync('/tmp/read-cb.txt', 'abcdef');
    const fd = openSync('/tmp/read-cb.txt', 'r');
    const buf = Buffer.alloc(2);
    // fs.read() used to reject a null position here.
    strictEqual(await call(read, fd, buf, 0, 2, null), 2);
    strictEqual(buf.toString(), 'ab');
    strictEqual(await call(read, fd, buf, 0, 2, -1), 2);
    strictEqual(buf.toString(), 'cd');
    strictEqual(await call(readv, fd, [buf], -1), 2);
    strictEqual(buf.toString(), 'ef');
    closeSync(fd);
  },
};

export const fileHandleNegativePosition = {
  async test() {
    const out = await promises.open('/tmp/filehandle.txt', 'w+');
    await out.write(Buffer.from('ab'), 0, 2, -1);
    await out.writev([Buffer.from('cd')], -1);
    await out.write(Buffer.from('ef'), { position: -1 });
    await out.close();
    strictEqual(readFileSync('/tmp/filehandle.txt', 'latin1'), 'abcdef');

    const fh = await promises.open('/tmp/filehandle.txt', 'r');
    const buf = Buffer.alloc(2);
    await fh.read(buf, 0, 2, -1);
    strictEqual(buf.toString(), 'ab');
    await fh.read({ buffer: buf, position: -1 });
    strictEqual(buf.toString(), 'cd');
    await fh.readv([buf], -1);
    strictEqual(buf.toString(), 'ef');
    await fh.close();
  },
};

// Node.js passes a write, writev or readv position to its binding
// unchecked, and the binding takes any number that isn't a safe integer,
// and any other type, as the fd's current position.
const ignoredPositions = [
  1.5,
  -1.5,
  NaN,
  Infinity,
  -Infinity,
  2 ** 53,
  '2',
  true,
  {},
];

// Opens a file holding 'abcdef' with the fd's position moved to 1.
function openAtOne(path) {
  writeFileSync(path, 'abcdef');
  const fd = openSync(path, 'r+');
  strictEqual(readSync(fd, Buffer.alloc(1), 0, 1, null), 1);
  return fd;
}

export const writeSyncIgnoredPosition = {
  test() {
    const path = '/tmp/write-sync-ignored.txt';
    for (const position of ignoredPositions) {
      const writes = [
        (fd) => writeSync(fd, Buffer.from('XY'), 0, 2, position),
        (fd) => writeSync(fd, Buffer.from('XY'), { position }),
        (fd) => writeSync(fd, 'XY', position),
        (fd) => writeSync(fd, 'XY', position, 'latin1'),
        (fd) => writevSync(fd, [Buffer.from('XY')], position),
      ];
      for (const write of writes) {
        const fd = openAtOne(path);
        strictEqual(write(fd), 2);
        closeSync(fd);
        strictEqual(readFileSync(path, 'latin1'), 'aXYdef');
      }
    }
  },
};

export const writeIgnoredPosition = {
  async test() {
    const path = '/tmp/write-cb-ignored.txt';
    for (const position of ignoredPositions) {
      const fd = openAtOne(path);
      strictEqual(await call(write, fd, Buffer.from('XY'), 0, 2, position), 2);
      strictEqual(await call(writev, fd, [Buffer.from('Z')], position), 1);
      closeSync(fd);
      strictEqual(readFileSync(path, 'latin1'), 'aXYZef');
    }
  },
};

export const readvIgnoredPosition = {
  async test() {
    const path = '/tmp/readv-ignored.txt';
    const buf = Buffer.alloc(2);
    for (const position of ignoredPositions) {
      const fd = openAtOne(path);
      strictEqual(readvSync(fd, [buf], position), 2);
      strictEqual(buf.toString(), 'bc');
      strictEqual(await call(readv, fd, [buf], position), 2);
      strictEqual(buf.toString(), 'de');
      closeSync(fd);
    }
  },
};

export const fileHandleIgnoredPosition = {
  async test() {
    const path = '/tmp/filehandle-ignored.txt';
    const buf = Buffer.alloc(1);
    for (const position of ignoredPositions) {
      // Like openAtOne(), but with a FileHandle.
      writeFileSync(path, 'abcdef');
      const fh = await promises.open(path, 'r+');
      await fh.read(buf, 0, 1, null);
      await fh.write(Buffer.from('X'), 0, 1, position);
      await fh.write(Buffer.from('Y'), { position });
      await fh.writev([Buffer.from('Z')], position);
      await fh.readv([buf], position);
      strictEqual(buf.toString(), 'e');
      await fh.close();
      strictEqual(readFileSync(path, 'latin1'), 'aXYZef');
    }
  },
};

export const readKeepsPositionValidation = {
  async test() {
    const path = '/tmp/read-strict.txt';
    writeFileSync(path, 'abcdef');
    const fd = openSync(path, 'r');
    const buf = Buffer.alloc(2);
    throws(() => readSync(fd, buf, 0, 2, 1.5), { code: 'ERR_OUT_OF_RANGE' });
    throws(() => readSync(fd, buf, 0, 2, '2'), {
      code: 'ERR_INVALID_ARG_TYPE',
    });
    closeSync(fd);
    const fh = await promises.open(path, 'r');
    await rejects(fh.read(buf, 0, 2, 1.5), { code: 'ERR_OUT_OF_RANGE' });
    await fh.close();
  },
};
