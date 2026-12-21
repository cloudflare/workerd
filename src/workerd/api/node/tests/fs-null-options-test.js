// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Node treats null options as no options, a null encoding as the default
// encoding, and a null flag or mode as the default one.

import { deepStrictEqual, ok, rejects, strictEqual, throws } from 'node:assert';
import { promisify } from 'node:util';
import fs from 'node:fs';

const { promises } = fs;

// Calls a callback-style fs function and returns its result as a promise,
// without the custom promisify of functions like fs.exists.
function call(fn, ...args) {
  return new Promise((resolve, reject) => {
    fn(...args, (err, value) => (err ? reject(err) : resolve(value)));
  });
}

function setup() {
  fs.mkdirSync('/tmp/null-options', { recursive: true });
  fs.writeFileSync('/tmp/null-options/file.txt', 'abc');
  if (!fs.existsSync('/tmp/null-options/link')) {
    fs.symlinkSync('/tmp/null-options/file.txt', '/tmp/null-options/link');
  }
}

export const writeFileNullOptions = {
  async test() {
    setup();
    const path = '/tmp/null-options/write.txt';
    for (const options of [null, { encoding: null }, { flag: null }]) {
      fs.writeFileSync(path, 'old');
      fs.writeFileSync(path, 'x', options);
      strictEqual(fs.readFileSync(path, 'utf8'), 'x');

      fs.writeFileSync(path, 'old');
      await call(fs.writeFile, path, 'y', options);
      strictEqual(fs.readFileSync(path, 'utf8'), 'y');

      fs.writeFileSync(path, 'old');
      await promises.writeFile(path, 'z', options);
      strictEqual(fs.readFileSync(path, 'utf8'), 'z');
    }

    // A Buffer with a null encoding is written as is.
    fs.writeFileSync(path, Buffer.from([0xff]), { encoding: null });
    deepStrictEqual(fs.readFileSync(path), Buffer.from([0xff]));

    // Options that were invalid before are still invalid.
    throws(() => fs.writeFileSync(path, 'x', 1), {
      code: 'ERR_INVALID_ARG_TYPE',
    });
    throws(() => fs.writeFileSync(path, 'x', { encoding: 'bogus' }), {
      code: 'ERR_INVALID_ARG_VALUE',
      message: "The property 'options.encoding' is invalid. Received 'bogus'",
    });
    throws(() => fs.writeFileSync(path, 'x', { flag: 'bogus' }), {
      code: 'ERR_INVALID_ARG_VALUE',
    });
  },
};

export const appendFileAppends = {
  async test() {
    setup();
    const path = '/tmp/null-options/append.txt';
    const optionsList = [
      null,
      undefined,
      'utf8',
      {},
      { encoding: null },
      { flag: null },
    ];
    for (const options of optionsList) {
      fs.writeFileSync(path, 'a');
      fs.appendFileSync(path, 'b', options);
      strictEqual(fs.readFileSync(path, 'utf8'), 'ab');

      fs.writeFileSync(path, 'a');
      await call(fs.appendFile, path, 'b', options);
      strictEqual(fs.readFileSync(path, 'utf8'), 'ab');

      fs.writeFileSync(path, 'a');
      await promises.appendFile(path, 'b', options);
      strictEqual(fs.readFileSync(path, 'utf8'), 'ab');
    }

    fs.writeFileSync(path, 'a');
    await call(fs.appendFile, path, 'b');
    strictEqual(fs.readFileSync(path, 'utf8'), 'ab');

    // An explicit flag is still used.
    fs.writeFileSync(path, 'a');
    await call(fs.appendFile, path, 'b', { flag: 'w' });
    strictEqual(fs.readFileSync(path, 'utf8'), 'b');

    throws(() => fs.appendFile(path, 'b', 1, () => {}), {
      code: 'ERR_INVALID_ARG_TYPE',
    });
    throws(() => fs.appendFile(path, 'b', { encoding: 'bogus' }, () => {}), {
      code: 'ERR_INVALID_ARG_VALUE',
    });
  },
};

export const encodingNullReturnsStrings = {
  async test() {
    setup();
    const link = '/tmp/null-options/link';
    const dir = '/tmp/null-options';
    for (const options of [null, { encoding: null }]) {
      strictEqual(fs.readlinkSync(link, options), '/tmp/null-options/file.txt');
      strictEqual(
        await call(fs.readlink, link, options),
        '/tmp/null-options/file.txt'
      );
      strictEqual(
        await promises.readlink(link, options),
        '/tmp/null-options/file.txt'
      );

      strictEqual(fs.realpathSync(link, options), '/tmp/null-options/file.txt');
      strictEqual(
        await call(fs.realpath, link, options),
        '/tmp/null-options/file.txt'
      );
      strictEqual(
        await promises.realpath(link, options),
        '/tmp/null-options/file.txt'
      );

      for (const name of [
        fs.mkdtempSync(`${dir}/tmp-`, options),
        await call(fs.mkdtemp, `${dir}/tmp-`, options),
        await promises.mkdtemp(`${dir}/tmp-`, options),
      ]) {
        strictEqual(typeof name, 'string');
        ok(name.startsWith(`${dir}/tmp-`));
        ok(fs.statSync(name).isDirectory());
      }

      for (const names of [
        fs.readdirSync(dir, options),
        await call(fs.readdir, dir, options),
        await promises.readdir(dir, options),
      ]) {
        ok(names.includes('file.txt'));
        ok(names.every((name) => typeof name === 'string'));
      }
      const dirents = fs.readdirSync(dir, {
        encoding: null,
        withFileTypes: true,
      });
      ok(dirents.some((dirent) => dirent.name === 'file.txt'));

      for (const d of [
        fs.opendirSync(dir, options),
        await call(fs.opendir, dir, options),
        await promises.opendir(dir, options),
      ]) {
        strictEqual(typeof d.readSync().name, 'string');
        d.closeSync();
      }
    }

    // readFile keeps returning a Buffer for a null encoding.
    ok(Buffer.isBuffer(fs.readFileSync(`${dir}/file.txt`, null)));
    ok(Buffer.isBuffer(fs.readFileSync(`${dir}/file.txt`, { encoding: null })));

    // Options that were invalid before are still invalid.
    throws(() => fs.readlinkSync(link, 1), { code: 'ERR_INVALID_ARG_TYPE' });
    throws(() => fs.readdirSync(dir, 1), { code: 'ERR_INVALID_ARG_TYPE' });
    throws(() => fs.mkdtempSync(`${dir}/tmp-`, { encoding: 'bogus' }), {
      code: 'ERR_INVALID_ARG_VALUE',
    });
    throws(() => fs.realpathSync(link, { encoding: 'bogus' }), {
      code: 'ERR_INVALID_ARG_VALUE',
    });
    throws(() => fs.opendirSync(dir, { encoding: 'bogus' }), {
      code: 'ERR_INVALID_ARG_VALUE',
    });
    await rejects(promises.readdir(dir, { encoding: 'bogus' }), {
      code: 'ERR_INVALID_ARG_VALUE',
    });
  },
};

export const mkdirNullOptions = {
  async test() {
    setup();
    const dir = '/tmp/null-options/mkdir';
    fs.mkdirSync(`${dir}-sync`, null);
    await call(fs.mkdir, `${dir}-cb-null`, null);
    await call(fs.mkdir, `${dir}-cb-undefined`, undefined);
    await promises.mkdir(`${dir}-promise`, null);
    for (const suffix of ['sync', 'cb-null', 'cb-undefined', 'promise']) {
      ok(fs.statSync(`${dir}-${suffix}`).isDirectory());
    }

    throws(() => fs.mkdirSync(`${dir}-bad`, { recursive: 1 }), {
      code: 'ERR_INVALID_ARG_TYPE',
    });
  },
};

export const openNullMode = {
  async test() {
    setup();
    const path = '/tmp/null-options/file.txt';
    fs.closeSync(fs.openSync(path, 'r', null));
    fs.closeSync(await call(fs.open, path, 'r', null));
    await (await promises.open(path, 'r', null)).close();
    fs.closeSync(await promisify(fs.open)(path, 'r', null));

    throws(() => fs.open(path, 'r', 'bogus', () => {}), {
      code: 'ERR_INVALID_ARG_VALUE',
    });
  },
};
