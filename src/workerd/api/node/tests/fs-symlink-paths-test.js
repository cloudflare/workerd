// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Paths that go through a symbolic link to a directory, as in a pnpm-style
// node_modules where every package is a link.
import { ok, rejects, strictEqual, throws } from 'node:assert';
import fs from 'node:fs';
import { promisify } from 'node:util';

const R = '/tmp/r';

// R/store/pkg/{package.json, main -> package.json}
// R/node_modules/pkg -> R/store/pkg
// R/again -> R/node_modules/pkg
function setup() {
  fs.rmSync(R, { recursive: true, force: true });
  fs.mkdirSync(`${R}/store/pkg`, { recursive: true });
  fs.writeFileSync(`${R}/store/pkg/package.json`, '{}');
  fs.symlinkSync(`${R}/store/pkg/package.json`, `${R}/store/pkg/main`);
  fs.mkdirSync(`${R}/node_modules`);
  fs.symlinkSync(`${R}/store/pkg`, `${R}/node_modules/pkg`);
  fs.symlinkSync(`${R}/node_modules/pkg`, `${R}/again`);
}

const pkg = `${R}/node_modules/pkg`;
const real = `${R}/store/pkg`;

export const lstatThroughLink = {
  test() {
    setup();
    ok(fs.lstatSync(`${pkg}/package.json`).isFile());
    ok(fs.lstatSync(`${pkg}/main`).isSymbolicLink());
    ok(fs.lstatSync(`${R}/again/main`).isSymbolicLink());
    // The last component is still not followed.
    ok(fs.lstatSync(pkg).isSymbolicLink());
    ok(fs.lstatSync(`${R}/again`).isSymbolicLink());
    strictEqual(
      fs.lstatSync(`${pkg}/missing`, { throwIfNoEntry: false }),
      undefined
    );
    throws(() => fs.lstatSync(`${pkg}/missing`), { code: 'ENOENT' });
  },
};

export const readlinkThroughLink = {
  test() {
    setup();
    strictEqual(fs.readlinkSync(`${pkg}/main`), `${real}/package.json`);
    strictEqual(fs.readlinkSync(`${R}/again/main`), `${real}/package.json`);
    throws(() => fs.readlinkSync(`${pkg}/package.json`), { code: 'EINVAL' });
    throws(() => fs.readlinkSync(`${pkg}/missing`), { code: 'ENOENT' });
  },
};

export const realpathThroughLinks = {
  test() {
    setup();
    strictEqual(fs.realpathSync(`${pkg}/package.json`), `${real}/package.json`);
    strictEqual(fs.realpathSync(`${R}/again`), real);
    strictEqual(fs.realpathSync(`${R}/again/main`), `${real}/package.json`);
    strictEqual(
      fs.realpathSync.native(`${R}/again/main`),
      `${real}/package.json`
    );
    // Paths with no links are unchanged.
    strictEqual(
      fs.realpathSync(`${real}/package.json`),
      `${real}/package.json`
    );
    strictEqual(fs.realpathSync(R), R);
    throws(() => fs.realpathSync(`${pkg}/missing`), { code: 'ENOENT' });
  },
};

export const danglingLinks = {
  test() {
    setup();
    fs.symlinkSync(`${R}/nowhere`, `${R}/dangling`);
    ok(fs.lstatSync(`${R}/dangling`).isSymbolicLink());
    strictEqual(fs.readlinkSync(`${R}/dangling`), `${R}/nowhere`);
    throws(() => fs.realpathSync(`${R}/dangling`), { code: 'ENOENT' });
    throws(() => fs.lstatSync(`${R}/dangling/x`), { code: 'ENOENT' });
    throws(() => fs.readlinkSync(`${R}/dangling/x`), { code: 'ENOENT' });
    throws(() => fs.realpathSync(`${R}/dangling/x`), { code: 'ENOENT' });
  },
};

export const linkLoops = {
  test() {
    setup();
    fs.symlinkSync(`${R}/loop2`, `${R}/loop1`);
    fs.symlinkSync(`${R}/loop1`, `${R}/loop2`);
    ok(fs.lstatSync(`${R}/loop1`).isSymbolicLink());
    strictEqual(fs.readlinkSync(`${R}/loop1`), `${R}/loop2`);
    throws(() => fs.realpathSync(`${R}/loop1`), { code: 'ELOOP' });
    throws(() => fs.lstatSync(`${R}/loop1/x`), { code: 'ELOOP' });
    throws(() => fs.readlinkSync(`${R}/loop1/x`), { code: 'ELOOP' });
    throws(() => fs.realpathSync(`${R}/loop1/x`), { code: 'ELOOP' });
  },
};

export const linkToFileInThePath = {
  test() {
    setup();
    fs.symlinkSync(`${real}/package.json`, `${R}/filelink`);
    // Node.js gives ENOTDIR here. workerd gives ENOENT for any file in the
    // middle of a path, link or not, so the two cases agree.
    const code = 'ENOENT';
    throws(() => fs.lstatSync(`${real}/package.json/x`), { code });
    throws(() => fs.lstatSync(`${R}/filelink/x`), { code });
    throws(() => fs.readlinkSync(`${R}/filelink/x`), { code });
    throws(() => fs.realpathSync(`${R}/filelink/x`), { code });
    strictEqual(fs.realpathSync(`${R}/filelink`), `${real}/package.json`);
  },
};

export const callbackForms = {
  async test() {
    setup();
    ok((await promisify(fs.lstat)(`${pkg}/package.json`)).isFile());
    strictEqual(
      await promisify(fs.readlink)(`${pkg}/main`),
      `${real}/package.json`
    );
    strictEqual(
      await promisify(fs.realpath)(`${R}/again/main`),
      `${real}/package.json`
    );
    strictEqual(await promisify(fs.realpath.native)(`${R}/again`), real);
    await rejects(promisify(fs.lstat)(`${pkg}/missing`), { code: 'ENOENT' });
  },
};

export const promiseForms = {
  async test() {
    setup();
    ok((await fs.promises.lstat(`${pkg}/package.json`)).isFile());
    strictEqual(
      await fs.promises.readlink(`${pkg}/main`),
      `${real}/package.json`
    );
    strictEqual(
      await fs.promises.realpath(`${R}/again/main`),
      `${real}/package.json`
    );
    await rejects(fs.promises.realpath(`${R}/again/missing`), {
      code: 'ENOENT',
    });
  },
};

// Other calls that look up a path without following its last link.
export const otherNoFollowCalls = {
  test() {
    setup();
    const when = new Date(1_000_000_000_000);
    fs.lutimesSync(`${pkg}/package.json`, when, when);
    strictEqual(fs.statSync(`${real}/package.json`).mtimeMs, when.getTime());

    fs.linkSync(`${pkg}/package.json`, `${R}/hard`);
    strictEqual(fs.readFileSync(`${R}/hard`, 'utf8'), '{}');

    fs.writeFileSync(`${R}/new.json`, '{"new":true}');
    fs.renameSync(`${R}/new.json`, `${pkg}/package.json`);
    strictEqual(
      fs.readFileSync(`${real}/package.json`, 'utf8'),
      '{"new":true}'
    );
    strictEqual(fs.existsSync(`${R}/new.json`), false);

    // The same entry by two names: renaming it onto itself keeps it.
    fs.renameSync(`${real}/package.json`, `${pkg}/package.json`);
    fs.renameSync(`${pkg}/package.json`, `${real}/package.json`);
    strictEqual(
      fs.readFileSync(`${real}/package.json`, 'utf8'),
      '{"new":true}'
    );

    fs.mkdirSync(`${pkg}/sub`);
    ok(fs.statSync(`${real}/sub`).isDirectory());
    fs.mkdirSync(`${pkg}/sub`, { recursive: true });
    fs.renameSync(`${pkg}/sub`, `${real}/sub`);
    ok(fs.statSync(`${real}/sub`).isDirectory());

    fs.cpSync(`${pkg}/main`, `${pkg}/sub/main`, { verbatimSymlinks: true });
    strictEqual(fs.readlinkSync(`${real}/sub/main`), `${real}/package.json`);
  },
};
