// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import {
  ok,
  notStrictEqual,
  strictEqual,
  deepStrictEqual,
  rejects,
} from 'node:assert';

// sync and datasync are generally non-ops. The most they do is
// verify that the file descriptor is valid.

import { promises } from 'node:fs';
import { Buffer } from 'node:buffer';

export const openCloseTest = {
  async test() {
    const fileHandle = await promises.open('/tmp/test.txt', 'w+');
    strictEqual(fileHandle.constructor.name, 'FileHandle');

    // If the FileHandle is opened successfully, stat should work.
    const stat = await fileHandle.stat();
    ok(stat.isFile());

    // Close the file handle
    await fileHandle.close();

    // Verify that the file handle is closed
    await rejects(fileHandle.stat(), {
      code: 'EBADF',
    });
  },
};

export const chmodChownTest = {
  async test() {
    await using fileHandle = await promises.open('/tmp/test.txt', 'w+');

    const stat = await fileHandle.stat();
    ok(stat.isFile());

    // Change the file mode
    await fileHandle.chmod(0o644);

    // Verify the mode has not changed since chmod is a no-op
    const newStat = await fileHandle.stat();
    strictEqual(newStat.mode, stat.mode);

    // Change the file ownership
    await fileHandle.chown(1000, 1000);
    // Verify the ownership has not changed since chown is a no-op
    const newStat2 = await fileHandle.stat();
    strictEqual(newStat2.uid, stat.uid);
    strictEqual(newStat2.gid, stat.gid);
  },
};

export const syncTest = {
  async test() {
    await using fileHandle = await promises.open('/tmp/test.txt', 'w+');
    strictEqual(fileHandle.constructor.name, 'FileHandle');

    // If the FileHandle is opened successfully, stat should work.
    const stat = await fileHandle.stat();
    ok(stat.isFile());

    // These are non-ops with no testable side effect. Just make
    // sure they don't reject.
    await fileHandle.sync();
    await fileHandle.datasync();
  },
};

export const writeAppendReadFileTest = {
  async test() {
    await using fileHandle = await promises.open('/tmp/test.txt', 'a+');
    strictEqual(fileHandle.constructor.name, 'FileHandle');

    await fileHandle.writeFile('Hello, World');

    // Append some data to the file
    await fileHandle.appendFile('!!!!\n');

    // Read the file back
    const data = await fileHandle.readFile('utf8');
    strictEqual(data, 'Hello, World!!!!\n');
  },
};

export const writeReadTest = {
  async test() {
    // Note that we're opening the file in append mode...
    await using fileHandle = await promises.open('/tmp/test.txt', 'a+');
    strictEqual(fileHandle.constructor.name, 'FileHandle');

    // Write some data to the file
    await fileHandle.write('Hello, World');

    // Append some data to the file
    await fileHandle.write('!!!!\n');

    // Read the file back
    const buffer = Buffer.alloc(100);
    const { bytesRead } = await fileHandle.read(buffer, 0, buffer.length, 0);
    strictEqual(bytesRead, 17);
    strictEqual(buffer.toString('utf8', 0, bytesRead), 'Hello, World!!!!\n');

    // Use readv
    const buffer2 = Buffer.alloc(10);
    const buffer3 = Buffer.alloc(10);
    const { bytesRead: bytesRead2 } = await fileHandle.readv(
      [buffer2, buffer3],
      0
    );
    strictEqual(bytesRead2, 17);
    const buffer4 = Buffer.concat([buffer2, buffer3]);
    strictEqual(buffer4.toString('utf8', 0, bytesRead2), 'Hello, World!!!!\n');

    await fileHandle.writev(
      [Buffer.from('More data'), Buffer.from(' to write\n')],
      0
    );
    // Read the file back again
    const buffer5 = Buffer.alloc(100);
    const { bytesRead: bytesRead3 } = await fileHandle.read(
      buffer5,
      0,
      buffer5.length,
      0
    );
    strictEqual(bytesRead3, 36);
    strictEqual(
      buffer5.toString('utf8', 0, bytesRead3),
      'Hello, World!!!!\nMore data to write\n'
    );
  },
};

// filehandle.write(string[, position[, encoding]]): the second and third
// arguments are a file position and an encoding, not a buffer offset and
// length.
export const writeStringPositionEncodingTest = {
  async test() {
    const path = '/tmp/write-string.txt';
    async function writeTo(...args) {
      await promises.writeFile(path, 'XXXXXX');
      await using fh = await promises.open(path, 'r+');
      const result = await fh.write(...args);
      return { result, contents: await promises.readFile(path, 'latin1') };
    }

    let { result, contents } = await writeTo('line1\n', null, 'utf8');
    deepStrictEqual(result, { bytesWritten: 6, buffer: 'line1\n' });
    strictEqual(contents, 'line1\n');

    ({ result, contents } = await writeTo('abc', 1));
    deepStrictEqual(result, { bytesWritten: 3, buffer: 'abc' });
    strictEqual(contents, 'XabcXX');

    ({ result, contents } = await writeTo('abc', 2, 'latin1'));
    strictEqual(result.bytesWritten, 3);
    strictEqual(contents, 'XXabcX');

    ({ result, contents } = await writeTo('6869', 0, 'hex'));
    deepStrictEqual(result, { bytesWritten: 2, buffer: '6869' });
    strictEqual(contents, 'hiXXXX');

    ({ result, contents } = await writeTo('abc', undefined));
    strictEqual(result.bytesWritten, 3);
    strictEqual(contents, 'abcXXX');

    // An encoding that isn't a string means UTF-8.
    ({ result, contents } = await writeTo('1', undefined, 2));
    deepStrictEqual(result, { bytesWritten: 1, buffer: '1' });
    strictEqual(contents, '1XXXXX');

    ({ result, contents } = await writeTo('', 0));
    deepStrictEqual(result, { bytesWritten: 0, buffer: '' });
    strictEqual(contents, 'XXXXXX');

    // An options object is applied as the buffer form's options.
    ({ result, contents } = await writeTo('abc', { position: 1 }));
    deepStrictEqual(result, { bytesWritten: 3, buffer: 'abc' });
    strictEqual(contents, 'XabcXX');

    await rejects(writeTo('686', 0, 'hex'), {
      code: 'ERR_INVALID_ARG_VALUE',
    });
  },
};

export const truncateTest = {
  async test() {
    await using fileHandle = await promises.open('/tmp/test.txt', 'w+');
    strictEqual(fileHandle.constructor.name, 'FileHandle');

    // Write some data to the file
    await fileHandle.writeFile('Hello, World');

    // Truncate the file to 5 bytes
    await fileHandle.truncate(5);

    // Read the file back
    const data = await fileHandle.readFile('utf8');
    strictEqual(data, 'Hello');

    // Like Node.js, a negative size truncates to 0.
    await fileHandle.truncate(-1);
    strictEqual((await fileHandle.stat()).size, 0);
  },
};

export const utimesTest = {
  async test() {
    await using fileHandle = await promises.open('/tmp/test.txt', 'w+');
    strictEqual(fileHandle.constructor.name, 'FileHandle');

    // If the FileHandle is opened successfully, stat should work.
    const stat = await fileHandle.stat();
    ok(stat.isFile());

    // Update the access and modification times
    const now = new Date();
    await fileHandle.utimes(now, now);

    const newStat = await fileHandle.stat();

    // atime should not be changed, mtime should.
    strictEqual(newStat.atime.getTime(), stat.atime.getTime());
    notStrictEqual(newStat.mtime.getTime(), stat.mtime.getTime());
  },
};

export const promisesReadWriteAppendFileHandleTest = {
  async test() {
    const path = '/tmp/promises-filehandle.txt';
    {
      await using fh = await promises.open(path, 'w+');
      await promises.writeFile(fh, 'abc');
      await promises.appendFile(fh, Buffer.from('def'));
      await promises.appendFile(fh, 'ghi', 'utf8');
    }
    strictEqual(await promises.readFile(path, 'utf8'), 'abcdefghi');

    {
      await using fh = await promises.open(path, 'r');
      const buf = await promises.readFile(fh);
      ok(Buffer.isBuffer(buf));
      strictEqual(buf.toString(), 'abcdefghi');
    }
    {
      await using fh = await promises.open(path, 'r');
      strictEqual(
        await promises.readFile(fh, { encoding: 'utf8' }),
        'abcdefghi'
      );
    }

    const closed = await promises.open(path, 'r+');
    await closed.close();
    await rejects(promises.readFile(closed), { code: 'EBADF' });
    await rejects(promises.writeFile(closed, 'x'), { code: 'EBADF' });
    await rejects(promises.appendFile(closed, 'x'), { code: 'EBADF' });
    strictEqual(await promises.readFile(path, 'utf8'), 'abcdefghi');
  },
};
