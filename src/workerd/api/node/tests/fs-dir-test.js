// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import {
  deepStrictEqual,
  ok,
  match,
  rejects,
  strictEqual,
  throws,
} from 'node:assert';

import {
  existsSync,
  statSync,
  writeFileSync,
  mkdirSync,
  mkdtempSync,
  mkdtempDisposableSync,
  rmSync,
  rmdirSync,
  readdirSync,
  mkdtemp,
  mkdir,
  rm,
  rmdir,
  readdir,
  promises,
  opendirSync,
  opendir,
  symlinkSync,
} from 'node:fs';
import { basename } from 'node:path';
import { promisify } from 'node:util';

strictEqual(typeof existsSync, 'function');
strictEqual(typeof writeFileSync, 'function');
strictEqual(typeof mkdirSync, 'function');
strictEqual(typeof mkdtempSync, 'function');
strictEqual(typeof mkdtempDisposableSync, 'function');
strictEqual(typeof rmSync, 'function');
strictEqual(typeof rmdirSync, 'function');
strictEqual(typeof readdirSync, 'function');
strictEqual(typeof mkdtemp, 'function');
strictEqual(typeof mkdir, 'function');
strictEqual(typeof rm, 'function');
strictEqual(typeof rmdir, 'function');
strictEqual(typeof readdir, 'function');
strictEqual(typeof opendirSync, 'function');
strictEqual(typeof opendir, 'function');
strictEqual(typeof promises.mkdir, 'function');
strictEqual(typeof promises.mkdtemp, 'function');
strictEqual(typeof promises.mkdtempDisposable, 'function');
strictEqual(typeof promises.rm, 'function');
strictEqual(typeof promises.rmdir, 'function');
strictEqual(typeof promises.readdir, 'function');
strictEqual(typeof promises.opendir, 'function');

const kInvalidArgTypeError = { code: 'ERR_INVALID_ARG_TYPE' };
const kInvalidArgValueError = { code: 'ERR_INVALID_ARG_VALUE' };
const kEPermError = { code: 'EPERM' };
const kENoEntError = { code: 'ENOENT' };
const kEExistError = { code: 'EEXIST' };
const kENotDirError = { code: 'ENOTDIR' };
const kENotEmptyError = { code: 'ENOTEMPTY' };
const kELoopError = { code: 'ELOOP' };

export const mkdirSyncTest = {
  test() {
    throws(() => mkdirSync(), kInvalidArgTypeError);
    throws(() => mkdirSync(123), kInvalidArgTypeError);
    throws(() => mkdirSync('/tmp/testdir', 'hello'), kInvalidArgValueError);
    throws(
      () => mkdirSync('/tmp/testdir', { recursive: 123 }),
      kInvalidArgTypeError
    );

    // Make a directory.
    ok(!existsSync('/tmp/testdir'));
    strictEqual(mkdirSync('/tmp/testdir'), undefined);
    ok(existsSync('/tmp/testdir'));

    // Making a subdirectory in a non-existing path fails by default
    ok(!existsSync('/tmp/testdir/a/b/c'));
    throws(() => mkdirSync('/tmp/testdir/a/b/c'), kENoEntError);

    // But passing the recursive option allows the entire path to be created.
    ok(!existsSync('/tmp/testdir/a/b/c'));
    strictEqual(
      mkdirSync('/tmp/testdir/a/b/c', { recursive: true }),
      '/tmp/testdir/a'
    );
    ok(existsSync('/tmp/testdir/a/b/c'));

    // Cannot make a directory in a read-only location
    throws(() => mkdirSync('/bundle/a'), kEPermError);

    // Making a directory that already exists is a non-op
    mkdirSync('/tmp/testdir');

    // Attempting to create a directory that already exists as a file throws
    writeFileSync('/tmp/abc', 'Hello World');
    throws(() => mkdirSync('/tmp/abc'), kEExistError);

    // Attempting to create a directory recursively when a parent is a file
    // throws
    throws(() => mkdirSync('/tmp/abc/foo', { recursive: true }), kENotDirError);
  },
};

export const mkdirAsyncCallbackTest = {
  async test() {
    throws(() => mkdir(), kInvalidArgTypeError);
    throws(() => mkdir(123), kInvalidArgTypeError);
    throws(() => mkdir('/tmp/testdir', 'hello'), kInvalidArgValueError);
    throws(
      () => mkdir('/tmp/testdir', { recursive: 123 }),
      kInvalidArgTypeError
    );

    // Make a directory.
    ok(!existsSync('/tmp/testdir'));
    await new Promise((resolve, reject) => {
      mkdir('/tmp/testdir', (err) => {
        if (err) reject(err);
        else resolve();
      });
    });
    ok(existsSync('/tmp/testdir'));

    // Making a subdirectory in a non-existing path fails by default
    ok(!existsSync('/tmp/testdir/a/b/c'));
    await new Promise((resolve, reject) => {
      mkdir('/tmp/testdir/a/b/c', (err) => {
        if (err && err.code === kENoEntError.code) resolve();
        else reject(err);
      });
    });

    // But passing the recursive option allows the entire path to be created.
    ok(!existsSync('/tmp/testdir/a/b/c'));
    await new Promise((resolve, reject) => {
      mkdir('/tmp/testdir/a/b/c', { recursive: true }, (err) => {
        if (err) reject(err);
        else resolve();
      });
    });
    ok(existsSync('/tmp/testdir/a/b/c'));

    // Cannot make a directory in a read-only location
    await new Promise((resolve, reject) => {
      mkdir('/bundle/a', (err) => {
        if (err && err.code === kEPermError.code) resolve();
        else reject(err);
      });
    });

    // Making a directory that already exists is a non-op
    await new Promise((resolve, reject) => {
      mkdir('/tmp/testdir', (err) => {
        if (err) reject(err);
        else resolve();
      });
    });

    // Attempting to create a directory that already exists as a file throws
    writeFileSync('/tmp/abc', 'Hello World');
    await new Promise((resolve, reject) => {
      mkdir('/tmp/abc', (err) => {
        if (err && err.code === kEExistError.code) resolve();
        else reject(err);
      });
    });

    // Attempting to create a directory recursively when a parent is a file
    // throws
    await new Promise((resolve, reject) => {
      mkdir('/tmp/abc/foo', { recursive: true }, (err) => {
        if (err && err.code === kENotDirError.code) resolve();
        else reject(err);
      });
    });
  },
};

// Like Node.js, a mode passed in place of the options may be an octal
// string, and is parsed the way chmod() parses it.
export const mkdirStringModeTest = {
  async test() {
    strictEqual(mkdirSync('/tmp/sync', '755'), undefined);
    ok(statSync('/tmp/sync').isDirectory());

    // Node.js' test-fs-mkdir-mode-mask.js passes bits above 0o777.
    mkdirSync('/tmp/sync-mask', '10644');
    ok(existsSync('/tmp/sync-mask'));

    await new Promise((resolve, reject) => {
      mkdir('/tmp/callback', '755', (err) => {
        if (err) reject(err);
        else resolve();
      });
    });
    ok(existsSync('/tmp/callback'));

    strictEqual(await promises.mkdir('/tmp/promise', '755'), undefined);
    ok(existsSync('/tmp/promise'));

    // Strings that aren't octal, or are out of range, still throw.
    throws(() => mkdirSync('/tmp/bad', '0o755'), kInvalidArgValueError);
    throws(() => mkdirSync('/tmp/bad', '8'), kInvalidArgValueError);
    throws(() => mkdirSync('/tmp/bad', ''), kInvalidArgValueError);
    throws(() => mkdirSync('/tmp/bad', '77777777777'), {
      code: 'ERR_OUT_OF_RANGE',
    });
    ok(!existsSync('/tmp/bad'));
  },
};

export const mkdirAsyncPromiseTest = {
  async test() {
    await rejects(promises.mkdir(), kInvalidArgTypeError);
    await rejects(promises.mkdir(123), kInvalidArgTypeError);
    await rejects(
      promises.mkdir('/tmp/testdir', 'hello'),
      kInvalidArgValueError
    );
    await rejects(
      promises.mkdir('/tmp/testdir', { recursive: 123 }),
      kInvalidArgTypeError
    );

    // Make a directory.
    ok(!existsSync('/tmp/testdir'));
    await promises.mkdir('/tmp/testdir');
    ok(existsSync('/tmp/testdir'));

    // Making a subdirectory in a non-existing path fails by default
    ok(!existsSync('/tmp/testdir/a/b/c'));
    await rejects(promises.mkdir('/tmp/testdir/a/b/c'), kENoEntError);

    // But passing the recursive option allows the entire path to be created.
    ok(!existsSync('/tmp/testdir/a/b/c'));
    await promises.mkdir('/tmp/testdir/a/b/c', { recursive: true });
    ok(existsSync('/tmp/testdir/a/b/c'));

    // Cannot make a directory in a read-only location
    await rejects(promises.mkdir('/bundle/a'), kEPermError);

    // Making a directory that already exists is a non-op
    await promises.mkdir('/tmp/testdir');

    // Attempting to create a directory that already exists as a file throws
    writeFileSync('/tmp/abc', 'Hello World');
    await rejects(promises.mkdir('/tmp/abc'), kEExistError);

    // Attempting to create a directory recursively when a parent is a file
    // throws
    await rejects(
      promises.mkdir('/tmp/abc/foo', { recursive: true }),
      kENotDirError
    );
  },
};

export const mkdtempSyncTest = {
  test() {
    throws(() => mkdtempSync(), kInvalidArgTypeError);
    const ret1 = mkdtempSync('/tmp/testdir-');
    const ret2 = mkdtempSync('/tmp/testdir-');
    match(ret1, /\/tmp\/testdir-\d+/);
    match(ret2, /\/tmp\/testdir-\d+/);
    ok(existsSync(ret1));
    ok(existsSync(ret2));
    throws(() => mkdtempSync('/bundle/testdir-'), kEPermError);
  },
};

// The prefix is only the start of a name, so it may name an existing
// directory or file. A prefix ending in '/' creates the directory inside it.
export const mkdtempExistingPrefixTest = {
  async test() {
    const base = mkdtempSync('/tmp/prefix-');
    mkdirSync(`${base}/dir`);
    writeFileSync(`${base}/file`, '');
    const assertTmpDir = (path, prefix) => {
      match(path, new RegExp(`^${prefix}\\d+$`));
      ok(statSync(path).isDirectory());
    };

    const inDir = mkdtempSync(`${base}/dir/`);
    assertTmpDir(inDir, `${base}/dir/`);
    deepStrictEqual(readdirSync(`${base}/dir`), [basename(inDir)]);
    assertTmpDir(mkdtempSync(`${base}/dir`), `${base}/dir`);
    assertTmpDir(mkdtempSync(`${base}/file`), `${base}/file`);

    assertTmpDir(await promises.mkdtemp(`${base}/dir/`), `${base}/dir/`);
    const viaCallback = await new Promise((resolve, reject) => {
      mkdtemp(`${base}/dir/`, (err, dir) => {
        if (err) reject(err);
        else resolve(dir);
      });
    });
    assertTmpDir(viaCallback, `${base}/dir/`);
    {
      using disposable = mkdtempDisposableSync(`${base}/dir/`);
      assertTmpDir(disposable.path, `${base}/dir/`);
    }

    throws(() => mkdtempSync(`${base}/file/`), kENotDirError);
    throws(() => mkdtempSync(`${base}/missing/`), kENoEntError);
    throws(() => mkdtempSync('/bundle/'), kEPermError);
  },
};

export const mkdtempDisposableSyncTest = {
  test() {
    throws(() => mkdtempDisposableSync(), kInvalidArgTypeError);
    throws(() => mkdtempDisposableSync('/bundle/testdir-'), kEPermError);

    const result = mkdtempDisposableSync('/tmp/disposable-');
    deepStrictEqual(Object.keys(result), ['path', 'remove']);
    strictEqual(Object.getPrototypeOf(result), Object.prototype);
    match(result.path, /^\/tmp\/disposable-\d+$/);
    ok(existsSync(result.path));

    // remove() deletes the directory with everything in it.
    mkdirSync(`${result.path}/sub`);
    writeFileSync(`${result.path}/sub/file.txt`, 'hello');
    strictEqual(result.remove(), undefined);
    ok(!existsSync(result.path));
    // A second removal does not throw.
    result.remove();

    let path;
    {
      using disposable = mkdtempDisposableSync('/tmp/disposable-');
      path = disposable.path;
      writeFileSync(`${path}/file.txt`, 'hello');
      ok(existsSync(path));
    }
    ok(!existsSync(path));

    const other = mkdtempDisposableSync('/tmp/disposable-');
    other[Symbol.dispose]();
    ok(!existsSync(other.path));
    other[Symbol.dispose]();

    // Removing a directory whose parent is already gone does not throw.
    const base = mkdtempDisposableSync('/tmp/disposable-');
    const child = mkdtempDisposableSync(`${base.path}/child-`);
    base.remove();
    ok(!existsSync(child.path));
    child.remove();
  },
};

export const mkdtempDisposableAsyncTest = {
  async test() {
    await rejects(promises.mkdtempDisposable(), kInvalidArgTypeError);
    await rejects(promises.mkdtempDisposable('/bundle/testdir-'), kEPermError);

    const result = await promises.mkdtempDisposable('/tmp/disposable-');
    deepStrictEqual(Object.keys(result), ['path', 'remove']);
    strictEqual(Object.getPrototypeOf(result).toString, undefined);
    match(result.path, /^\/tmp\/disposable-\d+$/);
    ok(existsSync(result.path));

    mkdirSync(`${result.path}/sub`);
    writeFileSync(`${result.path}/sub/file.txt`, 'hello');
    const removed = result.remove();
    ok(removed instanceof Promise);
    strictEqual(await removed, undefined);
    ok(!existsSync(result.path));
    await result.remove();

    let path;
    {
      await using disposable =
        await promises.mkdtempDisposable('/tmp/disposable-');
      path = disposable.path;
      writeFileSync(`${path}/file.txt`, 'hello');
      ok(existsSync(path));
    }
    ok(!existsSync(path));

    const other = await promises.mkdtempDisposable('/tmp/disposable-');
    await other[Symbol.asyncDispose]();
    ok(!existsSync(other.path));
    await other[Symbol.asyncDispose]();

    const base = await promises.mkdtempDisposable('/tmp/disposable-');
    const child = await promises.mkdtempDisposable(`${base.path}/child-`);
    await base.remove();
    ok(!existsSync(child.path));
    await child.remove();
  },
};

export const mkdtempAsyncCallbackTest = {
  async test() {
    throws(() => mkdtemp(), kInvalidArgTypeError);
    const ret1 = await new Promise((resolve, reject) => {
      mkdtemp('/tmp/testdir-', (err, dir) => {
        if (err) reject(err);
        else resolve(dir);
      });
    });
    const ret2 = await new Promise((resolve, reject) => {
      mkdtemp('/tmp/testdir-', (err, dir) => {
        if (err) reject(err);
        else resolve(dir);
      });
    });
    match(ret1, /\/tmp\/testdir-\d+/);
    match(ret2, /\/tmp\/testdir-\d+/);
    ok(existsSync(ret1));
    ok(existsSync(ret2));
    await new Promise((resolve, reject) => {
      mkdtemp('/bundle/testdir-', (err) => {
        if (err && err.code === kEPermError.code) resolve();
        else reject(err);
      });
    });
  },
};

export const mkdtempAsyncPromiseTest = {
  async test() {
    await rejects(promises.mkdtemp(), kInvalidArgTypeError);
    const ret1 = await promises.mkdtemp('/tmp/testdir-');
    const ret2 = await promises.mkdtemp('/tmp/testdir-');
    match(ret1, /\/tmp\/testdir-\d+/);
    match(ret2, /\/tmp\/testdir-\d+/);
    ok(existsSync(ret1));
    ok(existsSync(ret2));
    await rejects(promises.mkdtemp('/bundle/testdir-'), kEPermError);
  },
};

export const rmSyncTest = {
  test() {
    // Passing incorrect types for options throws
    throws(
      () => rmSync('/tmp/testdir', { recursive: 'yes' }),
      kInvalidArgTypeError
    );
    throws(() => rmSync('/tmp/testdir', 'abc'), kInvalidArgTypeError);
    throws(
      () => rmSync('/tmp/testdir', { force: 'yes' }),
      kInvalidArgTypeError
    );
    throws(
      () => rmSync('/tmp/testdir', { maxRetries: 'yes' }),
      kInvalidArgTypeError
    );
    throws(
      () => rmSync('/tmp/testdir', { retryDelay: 'yes' }),
      kInvalidArgTypeError
    );
    throws(
      () => rmSync('/tmp/testdir', { maxRetries: 1, retryDelay: 'yes' }),
      kInvalidArgTypeError
    );
    throws(
      () => rmSync('/tmp/testdir', { maxRetries: 'yes', retryDelay: 1 }),
      kInvalidArgTypeError
    );
    throws(
      () =>
        rmSync('/tmp/testdir', { maxRetries: 1, retryDelay: 1, force: 'yes' }),
      kInvalidArgTypeError
    );

    throws(
      () => rmdirSync('/tmp/testdir', { recursive: 'yes' }),
      kInvalidArgTypeError
    );
    throws(() => rmdirSync('/tmp/testdir', 'abc'), kInvalidArgTypeError);
    throws(
      () => rmdirSync('/tmp/testdir', { maxRetries: 'yes' }),
      kInvalidArgTypeError
    );
    throws(
      () => rmdirSync('/tmp/testdir', { retryDelay: 'yes' }),
      kInvalidArgTypeError
    );
    throws(
      () => rmdirSync('/tmp/testdir', { maxRetries: 1, retryDelay: 'yes' }),
      kInvalidArgTypeError
    );
    throws(
      () => rmdirSync('/tmp/testdir', { maxRetries: 'yes', retryDelay: 1 }),
      kInvalidArgTypeError
    );

    ok(!existsSync('/tmp/testdir'));
    mkdirSync('/tmp/testdir');
    writeFileSync('/tmp/testdir/a.txt', 'Hello World');

    // When the recusive option is not set, then removing a directory
    // with children throws...
    throws(() => rmdirSync('/tmp/testdir'), kENotEmptyError);
    ok(existsSync('/tmp/testdir'));

    // But works when the recursive option is set
    rmdirSync('/tmp/testdir', { recursive: true });
    ok(!existsSync('/tmp/testdir'));

    mkdirSync('/tmp/testdir');
    writeFileSync('/tmp/testdir/a.txt', 'Hello World');
    writeFileSync('/tmp/testdir/b.txt', 'Hello World');
    ok(existsSync('/tmp/testdir/a.txt'));

    // trying to remove a file with rmdir throws
    throws(() => rmdirSync('/tmp/testdir/a.txt'), kENotDirError);

    // removing a file with rm works
    rmSync('/tmp/testdir/a.txt');
    ok(!existsSync('/tmp/testdir/a.txt'));

    // Calling rmSync when the directory is not empty throws
    throws(() => rmSync('/tmp/testdir'), kENotEmptyError);
    ok(existsSync('/tmp/testdir'));

    // But works when the recursive option is set
    throws(() => rmSync('/tmp/testdir'));
    rmSync('/tmp/testdir', { recursive: true });
    ok(!existsSync('/tmp/testdir'));
  },
};

export const rmAsyncCallbackTest = {
  async test() {
    // Passing incorrect types for options throws
    throws(
      () => rm('/tmp/testdir', { recursive: 'yes' }),
      kInvalidArgTypeError
    );
    throws(() => rm('/tmp/testdir', 'abc'), kInvalidArgTypeError);
    throws(() => rm('/tmp/testdir', { force: 'yes' }), kInvalidArgTypeError);
    throws(
      () => rm('/tmp/testdir', { maxRetries: 'yes' }),
      kInvalidArgTypeError
    );
    throws(
      () => rm('/tmp/testdir', { retryDelay: 'yes' }),
      kInvalidArgTypeError
    );
    throws(
      () => rm('/tmp/testdir', { maxRetries: 1, retryDelay: 'yes' }),
      kInvalidArgTypeError
    );
    throws(
      () => rm('/tmp/testdir', { maxRetries: 'yes', retryDelay: 1 }),
      kInvalidArgTypeError
    );
    throws(
      () => rm('/tmp/testdir', { maxRetries: 1, retryDelay: 1, force: 'yes' }),
      kInvalidArgTypeError
    );

    throws(
      () => rmdir('/tmp/testdir', { recursive: 'yes' }),
      kInvalidArgTypeError
    );
    throws(() => rmdir('/tmp/testdir', 'abc'), kInvalidArgTypeError);
    throws(
      () => rmdir('/tmp/testdir', { maxRetries: 'yes' }),
      kInvalidArgTypeError
    );
    throws(
      () => rmdir('/tmp/testdir', { retryDelay: 'yes' }),
      kInvalidArgTypeError
    );
    throws(
      () => rmdir('/tmp/testdir', { maxRetries: 1, retryDelay: 'yes' }),
      kInvalidArgTypeError
    );
    throws(
      () => rmdir('/tmp/testdir', { maxRetries: 'yes', retryDelay: 1 }),
      kInvalidArgTypeError
    );

    ok(!existsSync('/tmp/testdir'));
    mkdirSync('/tmp/testdir');
    writeFileSync('/tmp/testdir/a.txt', 'Hello World');

    // When the recusive option is not set, then removing a directory
    // with children throws...
    await new Promise((resolve, reject) => {
      rmdir('/tmp/testdir', (err) => {
        if (err && err.code === kENotEmptyError.code) resolve();
        else reject(err);
      });
    });

    ok(existsSync('/tmp/testdir'));
    // But works when the recursive option is set
    await new Promise((resolve, reject) => {
      rmdir('/tmp/testdir', { recursive: true }, (err) => {
        if (err) reject(err);
        else resolve();
      });
    });
    ok(!existsSync('/tmp/testdir'));
    mkdirSync('/tmp/testdir');
    writeFileSync('/tmp/testdir/a.txt', 'Hello World');
    writeFileSync('/tmp/testdir/b.txt', 'Hello World');

    ok(existsSync('/tmp/testdir/a.txt'));
    // trying to remove a file with rmdir throws
    await new Promise((resolve, reject) => {
      rmdir('/tmp/testdir/a.txt', (err) => {
        if (err && err.code === kENotDirError.code) resolve();
        else reject(err);
      });
    });
    // removing a file with rm works
    await new Promise((resolve, reject) => {
      rm('/tmp/testdir/a.txt', (err) => {
        if (err) reject(err);
        else resolve();
      });
    });
    ok(!existsSync('/tmp/testdir/a.txt'));
    // Calling rm when the directory is not empty throws
    await new Promise((resolve, reject) => {
      rm('/tmp/testdir', (err) => {
        if (err && err.code === kENotEmptyError.code) resolve();
        else reject(err);
      });
    });
    ok(existsSync('/tmp/testdir'));
    // But works when the recursive option is set
    await new Promise((resolve, reject) => {
      rm('/tmp/testdir', { recursive: true }, (err) => {
        if (err) reject(err);
        else resolve();
      });
    });
    ok(!existsSync('/tmp/testdir'));
  },
};

export const rmAsyncPromiseTest = {
  async test() {
    // Passing incorrect types for options throws
    await rejects(
      promises.rm('/tmp/testdir', { recursive: 'yes' }),
      kInvalidArgTypeError
    );
    await rejects(promises.rm('/tmp/testdir', 'abc'), kInvalidArgTypeError);
    await rejects(
      promises.rm('/tmp/testdir', { force: 'yes' }),
      kInvalidArgTypeError
    );
    await rejects(
      promises.rm('/tmp/testdir', { maxRetries: 'yes' }),
      kInvalidArgTypeError
    );
    await rejects(
      promises.rm('/tmp/testdir', { retryDelay: 'yes' }),
      kInvalidArgTypeError
    );
    await rejects(
      promises.rm('/tmp/testdir', { maxRetries: 1, retryDelay: 'yes' }),
      kInvalidArgTypeError
    );
    await rejects(
      promises.rm('/tmp/testdir', { maxRetries: 'yes', retryDelay: 1 }),
      kInvalidArgTypeError
    );
    await rejects(
      promises.rm('/tmp/testdir', {
        maxRetries: 1,
        retryDelay: 1,
        force: 'yes',
      }),
      kInvalidArgTypeError
    );

    await rejects(
      promises.rmdir('/tmp/testdir', { recursive: 'yes' }),
      kInvalidArgTypeError
    );
    await rejects(promises.rmdir('/tmp/testdir', 'abc'), kInvalidArgTypeError);
    await rejects(
      promises.rmdir('/tmp/testdir', { maxRetries: 'yes' }),
      kInvalidArgTypeError
    );
    await rejects(
      promises.rmdir('/tmp/testdir', { retryDelay: 'yes' }),
      kInvalidArgTypeError
    );
    await rejects(
      promises.rmdir('/tmp/testdir', { maxRetries: 1, retryDelay: 'yes' }),
      kInvalidArgTypeError
    );
    await rejects(
      promises.rmdir('/tmp/testdir', { maxRetries: 'yes', retryDelay: 1 }),
      kInvalidArgTypeError
    );

    ok(!existsSync('/tmp/testdir'));
    mkdirSync('/tmp/testdir');
    writeFileSync('/tmp/testdir/a.txt', 'Hello World');

    // When the recusive option is not set, then removing a directory
    // with children throws...
    await rejects(promises.rmdir('/tmp/testdir'), kENotEmptyError);

    ok(existsSync('/tmp/testdir'));
    // But works when the recursive option is set
    await promises.rmdir('/tmp/testdir', { recursive: true });
    ok(!existsSync('/tmp/testdir'));
    mkdirSync('/tmp/testdir');
    writeFileSync('/tmp/testdir/a.txt', 'Hello World');
    writeFileSync('/tmp/testdir/b.txt', 'Hello World');
    ok(existsSync('/tmp/testdir/a.txt'));
    // trying to remove a file with rmdir throws
    await rejects(promises.rmdir('/tmp/testdir/a.txt'), kENotDirError);
    // removing a file with rm works
    await promises.rm('/tmp/testdir/a.txt');
    ok(!existsSync('/tmp/testdir/a.txt'));
    // Calling rm when the directory is not empty throws
    await rejects(promises.rm('/tmp/testdir'), kENotEmptyError);
    ok(existsSync('/tmp/testdir'));
    // But works when the recursive option is set
    await promises.rm('/tmp/testdir', { recursive: true });
    ok(!existsSync('/tmp/testdir'));
  },
};

export const readdirSyncTest = {
  test() {
    throws(() => readdirSync(), kInvalidArgTypeError);
    throws(() => readdirSync(123), kInvalidArgTypeError);
    throws(
      () => readdirSync('/tmp/testdir', { withFileTypes: 123 }),
      kInvalidArgTypeError
    );
    throws(
      () => readdirSync('/tmp/testdir', { recursive: 123 }),
      kInvalidArgTypeError
    );
    throws(
      () =>
        readdirSync('/tmp/testdir', { withFileTypes: true, recursive: 123 }),
      kInvalidArgTypeError
    );

    deepStrictEqual(readdirSync('/'), ['bundle', 'tmp', 'dev']);

    deepStrictEqual(readdirSync('/', 'buffer'), [
      Buffer.from('bundle'),
      Buffer.from('tmp'),
      Buffer.from('dev'),
    ]);

    {
      const ents = readdirSync('/', { withFileTypes: true });
      strictEqual(ents.length, 3);

      strictEqual(ents[0].name, 'bundle');
      strictEqual(ents[0].isDirectory(), true);
      strictEqual(ents[0].isFile(), false);
      strictEqual(ents[0].isBlockDevice(), false);
      strictEqual(ents[0].isCharacterDevice(), false);
      strictEqual(ents[0].isFIFO(), false);
      strictEqual(ents[0].isSocket(), false);
      strictEqual(ents[0].isSymbolicLink(), false);
      strictEqual(ents[0].parentPath, '/');
    }

    {
      const ents = readdirSync('/', {
        withFileTypes: true,
        encoding: 'buffer',
      });
      strictEqual(ents.length, 3);

      deepStrictEqual(ents[0].name, Buffer.from('bundle'));
      strictEqual(ents[0].isDirectory(), true);
      strictEqual(ents[0].isFile(), false);
      strictEqual(ents[0].isBlockDevice(), false);
      strictEqual(ents[0].isCharacterDevice(), false);
      strictEqual(ents[0].isFIFO(), false);
      strictEqual(ents[0].isSocket(), false);
      strictEqual(ents[0].isSymbolicLink(), false);
      strictEqual(ents[0].parentPath, '/');
    }

    {
      const ents = readdirSync('/', { withFileTypes: true, recursive: true });
      strictEqual(ents.length, 8);

      strictEqual(ents[0].name, 'bundle');
      strictEqual(ents[0].isDirectory(), true);
      strictEqual(ents[0].isFile(), false);
      strictEqual(ents[0].isBlockDevice(), false);
      strictEqual(ents[0].isCharacterDevice(), false);
      strictEqual(ents[0].isFIFO(), false);
      strictEqual(ents[0].isSocket(), false);
      strictEqual(ents[0].isSymbolicLink(), false);
      strictEqual(ents[0].parentPath, '/');

      strictEqual(ents[1].name, 'worker');
      strictEqual(ents[1].isDirectory(), false);
      strictEqual(ents[1].isFile(), true);
      strictEqual(ents[1].isBlockDevice(), false);
      strictEqual(ents[1].isCharacterDevice(), false);
      strictEqual(ents[1].isFIFO(), false);
      strictEqual(ents[1].isSocket(), false);
      strictEqual(ents[1].isSymbolicLink(), false);
      strictEqual(ents[1].parentPath, '/bundle');

      strictEqual(ents[4].name, 'null');
      strictEqual(ents[4].isDirectory(), false);
      strictEqual(ents[4].isFile(), false);
      strictEqual(ents[4].isBlockDevice(), false);
      strictEqual(ents[4].isCharacterDevice(), true);
      strictEqual(ents[4].isFIFO(), false);
      strictEqual(ents[4].isSocket(), false);
      strictEqual(ents[4].isSymbolicLink(), false);
      strictEqual(ents[4].parentPath, '/dev');
    }
  },
};

export const readdirAsyncCallbackTest = {
  async test() {
    deepStrictEqual(
      await new Promise((resolve, reject) => {
        readdir('/', (err, files) => {
          if (err) reject(err);
          else resolve(files);
        });
      }),
      ['bundle', 'tmp', 'dev']
    );

    {
      const ents = await new Promise((resolve, reject) => {
        readdir('/', { withFileTypes: true }, (err, files) => {
          if (err) reject(err);
          else resolve(files);
        });
      });
      strictEqual(ents.length, 3);

      strictEqual(ents[0].name, 'bundle');
      strictEqual(ents[0].isDirectory(), true);
      strictEqual(ents[0].isFile(), false);
      strictEqual(ents[0].isBlockDevice(), false);
      strictEqual(ents[0].isCharacterDevice(), false);
      strictEqual(ents[0].isFIFO(), false);
      strictEqual(ents[0].isSocket(), false);
      strictEqual(ents[0].isSymbolicLink(), false);
      strictEqual(ents[0].parentPath, '/');
    }

    {
      const ents = await new Promise((resolve, reject) => {
        readdir(
          '/',
          { withFileTypes: true, encoding: 'buffer' },
          (err, files) => {
            if (err) reject(err);
            else resolve(files);
          }
        );
      });
      strictEqual(ents.length, 3);

      deepStrictEqual(ents[0].name, Buffer.from('bundle'));
      strictEqual(ents[0].isDirectory(), true);
      strictEqual(ents[0].isFile(), false);
      strictEqual(ents[0].isBlockDevice(), false);
      strictEqual(ents[0].isCharacterDevice(), false);
      strictEqual(ents[0].isFIFO(), false);
      strictEqual(ents[0].isSocket(), false);
      strictEqual(ents[0].isSymbolicLink(), false);
      strictEqual(ents[0].parentPath, '/');
    }

    {
      const ents = await new Promise((resolve, reject) => {
        readdir('/', { withFileTypes: true, recursive: true }, (err, files) => {
          if (err) reject(err);
          else resolve(files);
        });
      });
      strictEqual(ents.length, 8);

      strictEqual(ents[0].name, 'bundle');
      strictEqual(ents[0].isDirectory(), true);
      strictEqual(ents[0].isFile(), false);
      strictEqual(ents[0].isBlockDevice(), false);
      strictEqual(ents[0].isCharacterDevice(), false);
      strictEqual(ents[0].isFIFO(), false);
      strictEqual(ents[0].isSocket(), false);
      strictEqual(ents[0].isSymbolicLink(), false);
      strictEqual(ents[0].parentPath, '/');

      strictEqual(ents[1].name, 'worker');
      strictEqual(ents[1].isDirectory(), false);
      strictEqual(ents[1].isFile(), true);
      strictEqual(ents[1].isBlockDevice(), false);
      strictEqual(ents[1].isCharacterDevice(), false);
      strictEqual(ents[1].isFIFO(), false);
      strictEqual(ents[1].isSocket(), false);
      strictEqual(ents[1].isSymbolicLink(), false);
      strictEqual(ents[1].parentPath, '/bundle');

      strictEqual(ents[4].name, 'null');
      strictEqual(ents[4].isDirectory(), false);
      strictEqual(ents[4].isFile(), false);
      strictEqual(ents[4].isBlockDevice(), false);
      strictEqual(ents[4].isCharacterDevice(), true);
      strictEqual(ents[4].isFIFO(), false);
      strictEqual(ents[4].isSocket(), false);
      strictEqual(ents[4].isSymbolicLink(), false);
      strictEqual(ents[4].parentPath, '/dev');
    }
  },
};

export const readdirAsyncPromiseTest = {
  async test() {
    deepStrictEqual(await promises.readdir('/'), ['bundle', 'tmp', 'dev']);

    {
      const ents = await promises.readdir('/', { withFileTypes: true });
      strictEqual(ents.length, 3);

      strictEqual(ents[0].name, 'bundle');
      strictEqual(ents[0].isDirectory(), true);
      strictEqual(ents[0].isFile(), false);
      strictEqual(ents[0].isBlockDevice(), false);
      strictEqual(ents[0].isCharacterDevice(), false);
      strictEqual(ents[0].isFIFO(), false);
      strictEqual(ents[0].isSocket(), false);
      strictEqual(ents[0].isSymbolicLink(), false);
      strictEqual(ents[0].parentPath, '/');
    }

    {
      const ents = await promises.readdir('/', {
        withFileTypes: true,
        encoding: 'buffer',
      });
      strictEqual(ents.length, 3);

      deepStrictEqual(ents[0].name, Buffer.from('bundle'));
      strictEqual(ents[0].isDirectory(), true);
      strictEqual(ents[0].isFile(), false);
      strictEqual(ents[0].isBlockDevice(), false);
      strictEqual(ents[0].isCharacterDevice(), false);
      strictEqual(ents[0].isFIFO(), false);
      strictEqual(ents[0].isSocket(), false);
      strictEqual(ents[0].isSymbolicLink(), false);
      strictEqual(ents[0].parentPath, '/');
    }

    {
      const ents = await promises.readdir('/', {
        withFileTypes: true,
        recursive: true,
      });
      strictEqual(ents.length, 8);

      strictEqual(ents[0].name, 'bundle');
      strictEqual(ents[0].isDirectory(), true);
      strictEqual(ents[0].isFile(), false);
      strictEqual(ents[0].isBlockDevice(), false);
      strictEqual(ents[0].isCharacterDevice(), false);
      strictEqual(ents[0].isFIFO(), false);
      strictEqual(ents[0].isSocket(), false);
      strictEqual(ents[0].isSymbolicLink(), false);
      strictEqual(ents[0].parentPath, '/');

      strictEqual(ents[1].name, 'worker');
      strictEqual(ents[1].isDirectory(), false);
      strictEqual(ents[1].isFile(), true);
      strictEqual(ents[1].isBlockDevice(), false);
      strictEqual(ents[1].isCharacterDevice(), false);
      strictEqual(ents[1].isFIFO(), false);
      strictEqual(ents[1].isSocket(), false);
      strictEqual(ents[1].isSymbolicLink(), false);
      strictEqual(ents[1].parentPath, '/bundle');
      strictEqual(ents[4].name, 'null');
      strictEqual(ents[4].isDirectory(), false);
      strictEqual(ents[4].isFile(), false);
      strictEqual(ents[4].isBlockDevice(), false);
      strictEqual(ents[4].isCharacterDevice(), true);
      strictEqual(ents[4].isFIFO(), false);
      strictEqual(ents[4].isSocket(), false);
      strictEqual(ents[4].isSymbolicLink(), false);
      strictEqual(ents[4].parentPath, '/dev');
    }
  },
};

export const opendirSyncTest = {
  test() {
    throws(() => opendirSync(), kInvalidArgTypeError);
    throws(() => opendirSync(123), kInvalidArgTypeError);
    throws(() => opendirSync('/tmp', { encoding: 123 }), kInvalidArgValueError);

    const dir = opendirSync('/', { recursive: true });
    strictEqual(dir.path, '/');
    strictEqual(dir.readSync().name, 'bundle');
    strictEqual(dir.readSync().name, 'worker');
    strictEqual(dir.readSync().name, 'tmp');
    strictEqual(dir.readSync().name, 'dev');
    strictEqual(dir.readSync().name, 'null');
    strictEqual(dir.readSync().name, 'zero');
    strictEqual(dir.readSync().name, 'full');
    strictEqual(dir.readSync().name, 'random');
    strictEqual(dir.readSync(), null); // All done.
    dir.closeSync();

    // Closing again throws
    throws(() => dir.closeSync(), { code: 'ERR_DIR_CLOSED' });
    // Reading again throws
    throws(() => dir.readSync(), { code: 'ERR_DIR_CLOSED' });
  },
};

export const opendirSyncAndAsyncTest = {
  async test() {
    throws(() => opendir(), kInvalidArgTypeError);
    throws(() => opendir(123), kInvalidArgTypeError);
    throws(() => opendir('/tmp', { encoding: 123 }), kInvalidArgValueError);

    const { promise, resolve, reject } = Promise.withResolvers();
    opendir('/', { recursive: true }, (err, dir) => {
      if (err) reject(err);
      else resolve(dir);
    });

    await using dir = await promise;

    strictEqual((await dir.read()).name, 'bundle');
    strictEqual((await dir.read()).name, 'worker');
    strictEqual((await dir.read()).name, 'tmp');
    strictEqual((await dir.read()).name, 'dev');
    strictEqual((await dir.read()).name, 'null');
    strictEqual((await dir.read()).name, 'zero');
    strictEqual((await dir.read()).name, 'full');
    strictEqual((await dir.read()).name, 'random');
    strictEqual(await dir.read(), null); // All done.
  },
};

export const opendirSyncAndAsyncTest2 = {
  async test() {
    throws(() => opendir(), kInvalidArgTypeError);
    throws(() => opendir(123), kInvalidArgTypeError);
    throws(() => opendir('/tmp', { encoding: 123 }), kInvalidArgValueError);

    const { promise, resolve, reject } = Promise.withResolvers();
    opendir('/', { recursive: true }, (err, dir) => {
      if (err) reject(err);
      else resolve(dir);
    });

    await using dir = await promise;

    const entries = await Array.fromAsync(dir);

    strictEqual(entries.length, 8);
    strictEqual(entries[0].name, 'bundle');
    strictEqual(entries[1].name, 'worker');
    strictEqual(entries[2].name, 'tmp');
    strictEqual(entries[3].name, 'dev');
    strictEqual(entries[4].name, 'null');
    strictEqual(entries[5].name, 'zero');
    strictEqual(entries[6].name, 'full');
    strictEqual(entries[7].name, 'random');
  },
};

export const readdirRecursiveNamesAreRelative = {
  async test() {
    mkdirSync('/tmp/rd/sub', { recursive: true });
    writeFileSync('/tmp/rd/a.txt', 'a');
    writeFileSync('/tmp/rd/sub/b.txt', 'b');

    // Matches Node.js: strings are relative to the directory being read,
    // Dirent names are the entry's own name.
    const kNames = ['a.txt', 'sub', 'sub/b.txt'];
    const kEnts = [
      ['a.txt', '/tmp/rd'],
      ['b.txt', '/tmp/rd/sub'],
      ['sub', '/tmp/rd'],
    ];
    const toPairs = (ents) =>
      ents.map((e) => [e.name.toString(), e.parentPath]).sort();

    deepStrictEqual(readdirSync('/tmp/rd', { recursive: true }).sort(), kNames);
    deepStrictEqual(
      toPairs(readdirSync('/tmp/rd', { recursive: true, withFileTypes: true })),
      kEnts
    );
    deepStrictEqual(
      toPairs(
        readdirSync('/tmp/rd', {
          recursive: true,
          withFileTypes: true,
          encoding: 'buffer',
        })
      ),
      kEnts
    );

    const names = await new Promise((resolve, reject) => {
      readdir('/tmp/rd', { recursive: true }, (err, files) => {
        if (err) reject(err);
        else resolve(files);
      });
    });
    deepStrictEqual(names.sort(), kNames);

    deepStrictEqual(
      (await promises.readdir('/tmp/rd', { recursive: true })).sort(),
      kNames
    );
    deepStrictEqual(
      toPairs(
        await promises.readdir('/tmp/rd', {
          recursive: true,
          withFileTypes: true,
        })
      ),
      kEnts
    );

    const dir = opendirSync('/tmp/rd', { recursive: true });
    const dirEnts = [];
    for (let ent; (ent = dir.readSync()) !== null;) dirEnts.push(ent);
    dir.closeSync();
    deepStrictEqual(toPairs(dirEnts), kEnts);

    // A non-recursive read is unchanged.
    deepStrictEqual(readdirSync('/tmp/rd/sub'), ['b.txt']);

    rmSync('/tmp/rd', { recursive: true });
  },
};

// Builds base/dir, holding a file, a subdirectory and a link to another
// directory, and next to it links to base/dir with an absolute target, a
// relative target and a link to a link. It also adds a dangling link, a link
// to a file and a link to itself.
function makeLinkTree() {
  const base = mkdtempSync('/tmp/readdir-link-');
  mkdirSync(`${base}/dir/sub`, { recursive: true });
  writeFileSync(`${base}/dir/a.txt`, 'a');
  mkdirSync(`${base}/other`);
  writeFileSync(`${base}/other/o.txt`, 'o');
  symlinkSync(`${base}/other`, `${base}/dir/inner`);
  writeFileSync(`${base}/file`, 'f');
  symlinkSync(`${base}/dir`, `${base}/abs`);
  symlinkSync('dir', `${base}/rel`);
  symlinkSync('abs', `${base}/chain`);
  symlinkSync(`${base}/missing`, `${base}/dangling`);
  symlinkSync(`${base}/file`, `${base}/tofile`);
  symlinkSync(`${base}/loop`, `${base}/loop`);
  return base;
}

const kLinkNames = ['a.txt', 'inner', 'sub'];
const kLinks = ['abs', 'rel', 'chain'];

// The error a read of each bad link throws, as in Node.js.
function linkErrors(base) {
  return [
    ['dangling', kENoEntError],
    ['tofile', kENotDirError],
    ['loop', kELoopError],
  ].map(([name, err]) => [
    `${base}/${name}`,
    { ...err, path: `${base}/${name}` },
  ]);
}

// [name, parentPath, type] for each entry, sorted.
function direntSummary(ents) {
  return ents
    .map((e) => {
      let type = 'other';
      if (e.isSymbolicLink()) type = 'link';
      else if (e.isDirectory()) type = 'dir';
      else if (e.isFile()) type = 'file';
      return [e.name, e.parentPath, type];
    })
    .sort(([a], [b]) => (a < b ? -1 : a > b ? 1 : 0));
}

function expectedDirents(path) {
  return [
    ['a.txt', path, 'file'],
    ['inner', path, 'link'],
    ['sub', path, 'dir'],
  ];
}

export const readdirSyncSymlinkTest = {
  test() {
    const base = makeLinkTree();
    for (const link of kLinks) {
      const path = `${base}/${link}`;
      deepStrictEqual(readdirSync(path).sort(), kLinkNames);
      deepStrictEqual(
        readdirSync(path, 'buffer')
          .map((b) => b.toString())
          .sort(),
        kLinkNames
      );
      deepStrictEqual(
        direntSummary(readdirSync(path, { withFileTypes: true })),
        expectedDirents(path)
      );
      // A trailing slash reads the same directory.
      deepStrictEqual(readdirSync(`${path}/`).sort(), kLinkNames);
      // A link in the middle of the path is followed too.
      deepStrictEqual(readdirSync(`${path}/sub`), []);
      // Links found while recursing were already followed.
      deepStrictEqual(readdirSync(path, { recursive: true }).sort(), [
        'a.txt',
        'inner',
        'inner/o.txt',
        'sub',
      ]);
    }
    for (const [path, err] of linkErrors(base)) {
      throws(() => readdirSync(path), err);
      throws(() => readdirSync(path, { withFileTypes: true }), err);
      throws(() => readdirSync(path, { recursive: true }), err);
    }
    // The links themselves are untouched.
    deepStrictEqual(readdirSync(base).sort(), [
      'abs',
      'chain',
      'dangling',
      'dir',
      'file',
      'loop',
      'other',
      'rel',
      'tofile',
    ]);
    rmSync(base, { recursive: true });
  },
};

const readdirCallback = promisify(readdir);

export const readdirAsyncSymlinkTest = {
  async test() {
    const base = makeLinkTree();
    for (const link of kLinks) {
      const path = `${base}/${link}`;
      deepStrictEqual((await readdirCallback(path, {})).sort(), kLinkNames);
      deepStrictEqual((await promises.readdir(path)).sort(), kLinkNames);
      deepStrictEqual(
        direntSummary(await readdirCallback(path, { withFileTypes: true })),
        expectedDirents(path)
      );
      deepStrictEqual(
        direntSummary(await promises.readdir(path, { withFileTypes: true })),
        expectedDirents(path)
      );
      deepStrictEqual(await readdirCallback(`${path}/sub`, {}), []);
      deepStrictEqual(await promises.readdir(`${path}/sub`), []);
    }
    for (const [path, err] of linkErrors(base)) {
      await rejects(readdirCallback(path, {}), err);
      await rejects(promises.readdir(path), err);
      await rejects(promises.readdir(path, { withFileTypes: true }), err);
    }
    rmSync(base, { recursive: true });
  },
};

const opendirCallback = promisify(opendir);

export const opendirSymlinkTest = {
  async test() {
    const base = makeLinkTree();
    for (const link of kLinks) {
      const path = `${base}/${link}`;

      const dir = opendirSync(path);
      strictEqual(dir.path, path);
      const syncEnts = [];
      for (let ent; (ent = dir.readSync()) !== null;) syncEnts.push(ent);
      dir.closeSync();
      deepStrictEqual(direntSummary(syncEnts), expectedDirents(path));

      const callbackDir = await opendirCallback(path);
      const callbackEnts = [];
      for await (const ent of callbackDir) callbackEnts.push(ent);
      deepStrictEqual(direntSummary(callbackEnts), expectedDirents(path));

      const promiseDir = await promises.opendir(path);
      strictEqual(promiseDir.path, path);
      const promiseEnts = [];
      for await (const ent of promiseDir) promiseEnts.push(ent);
      deepStrictEqual(direntSummary(promiseEnts), expectedDirents(path));
    }
    for (const [path, { code }] of linkErrors(base)) {
      throws(() => opendirSync(path), { code });
      await rejects(opendirCallback(path), { code });
      await rejects(promises.opendir(path), { code });
    }
    rmSync(base, { recursive: true });
  },
};
