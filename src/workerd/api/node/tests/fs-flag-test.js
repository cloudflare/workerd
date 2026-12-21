// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import { ok, rejects, strictEqual, throws } from 'node:assert';
import {
  closeSync,
  constants,
  existsSync,
  openSync,
  readFile,
  readFileSync,
  rmSync,
  writeFile,
  writeFileSync,
  writeSync,
  promises,
} from 'node:fs';

// readFile and writeFile open the file with options.flag, as Node.js does,
// so the flag decides whether the file is created, truncated or refused.

const kPath = '/tmp/flag-test.txt';

// Calls a callback-style fs function and resolves with its result.
function call(fn, ...args) {
  const { promise, resolve, reject } = Promise.withResolvers();
  fn(...args, (err, result) => (err ? reject(err) : resolve(result)));
  return promise;
}

// readFile in its sync, callback and promise forms, each returning a promise.
const readFiles = {
  sync: async (path, options) => readFileSync(path, options),
  callback: (path, options) => call(readFile, path, options),
  promises: (path, options) => promises.readFile(path, options),
};

const writeFiles = {
  sync: async (path, data, options) => {
    writeFileSync(path, data, options);
  },
  callback: async (path, data, options) => {
    await call(writeFile, path, data, options);
  },
  promises: (path, data, options) => promises.writeFile(path, data, options),
};

function reset(content) {
  rmSync(kPath, { force: true });
  if (content !== undefined) writeFileSync(kPath, content);
}

const content = () => readFileSync(kPath, 'utf8');

export const readFileCreatingFlags = {
  async test() {
    for (const [form, read] of Object.entries(readFiles)) {
      for (const flag of ['a+', 'as+', 'ax+', 'w+', 'wx+']) {
        reset();
        strictEqual(
          await read(kPath, { flag, encoding: 'utf8' }),
          '',
          `${form} ${flag}`
        );
        ok(existsSync(kPath), `${form} ${flag} creates the file`);
      }
      // Without a creating flag, a missing file is still an error.
      for (const flag of ['r', 'r+', 'rs+']) {
        reset();
        await rejects(read(kPath, { flag }), { code: 'ENOENT' });
        ok(!existsSync(kPath), `${form} ${flag}`);
      }
    }
  },
};

export const readFileExistingFile = {
  async test() {
    for (const [form, read] of Object.entries(readFiles)) {
      // Flags that read and don't truncate return the content.
      for (const flag of ['r', 'rs', 'r+', 'a+', 'as+']) {
        reset('hello');
        strictEqual(
          await read(kPath, { flag, encoding: 'utf8' }),
          'hello',
          `${form} ${flag}`
        );
        strictEqual(content(), 'hello');
      }
      // w+ truncates before reading.
      for (const flag of ['w+', constants.O_RDWR | constants.O_TRUNC]) {
        reset('hello');
        strictEqual(await read(kPath, { flag, encoding: 'utf8' }), '');
        strictEqual(content(), '', `${form} ${flag}`);
      }
      // The exclusive flags refuse an existing file and leave it alone.
      for (const flag of ['wx', 'wx+', 'ax', 'ax+']) {
        reset('hello');
        await rejects(read(kPath, { flag }), { code: 'EEXIST' });
        strictEqual(content(), 'hello', `${form} ${flag}`);
      }
    }
  },
};

export const readFileWriteOnlyFlags = {
  async test() {
    for (const [form, read] of Object.entries(readFiles)) {
      // The file is opened, so w truncates it and a leaves it, and then the
      // read fails because the fd can't be read.
      for (const [flag, after] of [
        ['w', ''],
        ['a', 'hello'],
        ['as', 'hello'],
      ]) {
        reset('hello');
        await rejects(read(kPath, { flag }), { code: 'EBADF' });
        strictEqual(content(), after, `${form} ${flag}`);
      }
      for (const flag of ['w', 'wx', 'a', 'ax']) {
        reset();
        await rejects(read(kPath, { flag }), { code: 'EBADF' });
        ok(existsSync(kPath), `${form} ${flag} creates the file`);
      }
    }
  },
};

export const readFileFdIgnoresFlag = {
  async test() {
    reset('hello');
    const fd = openSync(kPath, 'r');
    try {
      strictEqual(readFileSync(fd, { flag: 'w', encoding: 'utf8' }), 'hello');
    } finally {
      closeSync(fd);
    }
    strictEqual(content(), 'hello');
  },
};

export const writeFileInPlaceFlags = {
  async test() {
    const { O_WRONLY, O_CREAT } = constants;
    for (const [form, write] of Object.entries(writeFiles)) {
      // r+ and a creating flag without O_TRUNC write over the start of the
      // file without truncating it.
      for (const flag of ['r+', 'rs+', O_WRONLY | O_CREAT]) {
        reset('hello');
        await write(kPath, 'XY', { flag });
        strictEqual(content(), 'XYllo', `${form} ${flag}`);
      }
      // Without O_CREAT, a missing file isn't created.
      for (const flag of ['r+', 'rs+']) {
        reset();
        await rejects(write(kPath, 'XY', { flag }), { code: 'ENOENT' });
        ok(!existsSync(kPath), `${form} ${flag}`);
      }
      // A creating flag without O_TRUNC creates a missing file.
      reset();
      await write(kPath, 'XY', { flag: O_WRONLY | O_CREAT });
      strictEqual(content(), 'XY', form);
    }
  },
};

export const writeFileReadOnlyFlags = {
  async test() {
    for (const [form, write] of Object.entries(writeFiles)) {
      for (const flag of ['r', 'rs']) {
        reset('hello');
        await rejects(write(kPath, 'XY', { flag }), { code: 'EBADF' });
        strictEqual(content(), 'hello', `${form} ${flag}`);
        reset();
        await rejects(write(kPath, 'XY', { flag }), { code: 'ENOENT' });
        ok(!existsSync(kPath), `${form} ${flag}`);
      }
    }
  },
};

export const writeFileUsualFlags = {
  async test() {
    // The flags that create and truncate or append behave as before.
    for (const [form, write] of Object.entries(writeFiles)) {
      for (const [flag, after] of [
        ['w', 'XY'],
        ['w+', 'XY'],
        ['a', 'helloXY'],
        ['a+', 'helloXY'],
      ]) {
        reset('hello');
        await write(kPath, 'XY', { flag });
        strictEqual(content(), after, `${form} ${flag}`);
      }
      reset('hello');
      await rejects(write(kPath, 'XY', { flag: 'wx' }), { code: 'EEXIST' });
      strictEqual(content(), 'hello', form);
    }
  },
};

export const writeToReadOnlyFd = {
  test() {
    reset('hello');
    for (const flag of ['r', 'rs']) {
      const fd = openSync(kPath, flag);
      try {
        throws(() => writeSync(fd, 'XY'), { code: 'EBADF' });
      } finally {
        closeSync(fd);
      }
    }
    strictEqual(content(), 'hello');
  },
};
