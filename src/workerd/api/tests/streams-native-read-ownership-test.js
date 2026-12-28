// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { deepStrictEqual, rejects, strictEqual, throws } from 'node:assert';
import { RpcStub } from 'cloudflare:workers';

const isTsStreams =
  globalThis.Cloudflare.compatibilityFlags['typescript_implemented_streams'] ===
  true;

export const preventCancelKeepsNativeSourceUsable = {
  async test() {
    const stream = new FixedLengthStream(2);
    const writer = stream.writable.getWriter();
    const reason = new Error('destination failed');
    const destination = new WritableStream({
      write(chunk) {
        // A sink write proves the pipe's read completed. Pipe shutdown alone
        // does not acknowledge completion of an abandoned native read.
        deepStrictEqual(Array.from(chunk), [1]);
        throw reason;
      },
    });
    const piping = stream.readable.pipeTo(destination, { preventCancel: true });
    const pipeDone = rejects(piping, (error) => error === reason);
    await Promise.all([writer.write(new Uint8Array([1])), pipeDone]);
    strictEqual(stream.readable.locked, false);
    const reader = stream.readable.getReader();
    const next = reader.read();
    await writer.write(new Uint8Array([2]));
    const result = await next;
    strictEqual(result.done, false);
    deepStrictEqual(result.value, new Uint8Array([2]));
    const eof = reader.read();
    await writer.close();
    strictEqual((await eof).done, true);
  },
};

export const repeatedBodyTransferKeepsBytes = {
  async test() {
    let request = new Request('https://example.com', {
      method: 'POST',
      body: 'healthy',
    });
    // C++ streams need 10,000 transfers to catch recursive kj::Own nesting
    // on destruction. TypeScript streams pass the same native source handle
    // directly in detachForExtraction() and construct a fresh JS
    // ReadableStream per iteration; 10,000 iterations can exceed the 15s
    // medium timeout under arm64 debug + @all-autogates GC verification.
    const transfers = isTsStreams ? 1000 : 10000;
    for (let i = 0; i < transfers; i++) request = new Request(request);
    strictEqual(await request.text(), 'healthy');
  },
};

export const abandonedPreventCancelPipeReadWithPartialWriteAndRpcWritable = {
  async test() {
    const src = new FixedLengthStream(1);
    const input = src.readable;
    const writer = src.writable.getWriter();
    const gate = Promise.withResolvers();
    const jsDestination = new WritableStream({
      async write() {
        await gate.promise;
      },
    });

    const stub = new RpcStub({
      async visit(rpcDestination) {
        let sinkController;
        const firstDestination = new WritableStream({
          start(controller) {
            sinkController = controller;
          },
        });
        await Promise.resolve();
        const firstPipe = input
          .pipeTo(firstDestination, { preventCancel: true })
          .catch(() => {});
        sinkController.error(new Error('destination failed'));
        await Promise.resolve();
        strictEqual(input.locked, false);

        // Write one byte past the 4096-byte internal read buffer so the abandoned read is
        // fulfilled and a 1-byte write remains staged in the same synchronous turn before
        // starting a pipe to the RPC-transferred native WritableStream.
        const writing = writer
          .write(new Uint8Array(4097).fill(101))
          .catch((err) => err);
        const secondPipeRejected = rejects(
          input.pipeTo(rpcDestination),
          /too many bytes/
        );
        await writer.close().catch(() => {});
        gate.resolve();

        await Promise.all([firstPipe, secondPipeRejected]);
        await rpcDestination.close().catch(() => {});
        const writeResult = await writing;
        if (writeResult !== undefined) {
          strictEqual(
            writeResult instanceof RangeError ||
              writeResult instanceof TypeError,
            true
          );
        }
      },
    });

    try {
      await stub.visit(jsDestination);
    } finally {
      stub[Symbol.dispose]();
    }
  },
};

export const teeAfterAbandonedPreventCancelPipeReadDoesNotCrash = {
  async test() {
    const src = new FixedLengthStream(3);
    const input = src.readable;
    const writer = src.writable.getWriter();

    let sinkController;
    const destination = new WritableStream({
      start(controller) {
        sinkController = controller;
      },
    });

    await Promise.resolve();
    const firstPipe = input
      .pipeTo(destination, { preventCancel: true })
      .catch(() => {});
    sinkController.error(new Error('destination failed'));
    await Promise.resolve();
    strictEqual(input.locked, false);

    // Legacy internal streams start the native read synchronously in pipeTo(), so tee()
    // rejects while that abandoned read is still pending. TypeScript-implemented streams
    // start pumping in a promise reaction after destination has already errored, so input
    // is idle here and tee() succeeds.
    if (isTsStreams) {
      const branches = input.tee();
      await Promise.all([branches[0].cancel(), branches[1].cancel()]);
    } else {
      throws(() => input.tee(), {
        name: 'TypeError',
        message: /single pending read request at a time/,
      });
    }

    await writer.write(new Uint8Array([1, 2, 3])).catch(() => {});
    await writer.close().catch(() => {});
    await firstPipe;
  },
};
