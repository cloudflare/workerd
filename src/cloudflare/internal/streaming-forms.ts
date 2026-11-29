// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

const CRLF = '\r\n';

function isReadableStream(obj: unknown): obj is ReadableStream {
  return !!(
    obj &&
    typeof obj === 'object' &&
    'getReader' in obj &&
    typeof obj.getReader === 'function'
  );
}

function chainStreams<T>(streams: ReadableStream<T>[]): ReadableStream<T> {
  let nextStream = 0;
  let activeReader: ReadableStreamDefaultReader<T> | undefined;
  let canceled = false;

  async function cancel(reason: unknown): Promise<void> {
    canceled = true;
    const reader = activeReader;
    activeReader = undefined;
    const cancellations = streams
      .splice(nextStream)
      .map(async (stream) => stream.cancel(reason));
    if (reader !== undefined) {
      cancellations.push(
        reader.cancel(reason).finally(() => {
          reader.releaseLock();
        })
      );
    }
    await Promise.all(cancellations);
  }

  return new ReadableStream<T>(
    {
      async pull(controller): Promise<void> {
        try {
          for (;;) {
            if (activeReader === undefined) {
              const stream = streams[nextStream];
              if (stream === undefined) {
                controller.close();
                return;
              }
              activeReader = stream.getReader();
              nextStream++;
            }

            const { done, value } = await activeReader.read();
            if (canceled) return;

            if (done) {
              activeReader.releaseLock();
              activeReader = undefined;
            } else if (value !== undefined) {
              controller.enqueue(value);
              return;
            }
          }
        } catch (error) {
          if (canceled) return;
          controller.error(error);
          await cancel(error).catch(() => undefined);
        }
      },
      cancel,
    },
    { highWaterMark: 0 }
  );
}

type EntryOptions = { type: 'file' | 'string' };

export class StreamableFormData {
  #entries: {
    field: string;
    value: ReadableStream;
    options: EntryOptions;
  }[];
  #boundary: string;

  constructor() {
    this.#entries = [];

    this.#boundary = '--------------------------';
    for (let i = 0; i < 24; i++) {
      this.#boundary += Math.floor(Math.random() * 10).toString(16);
    }
  }

  append(
    field: string,
    value: ReadableStream | string,
    options?: EntryOptions
  ): void {
    let valueStream: ReadableStream;
    if (isReadableStream(value)) {
      valueStream = value;
    } else {
      valueStream = new Blob([value]).stream();
    }

    this.#entries.push({
      field,
      value: valueStream,
      options: options || { type: 'string' },
    });
  }

  #multipartBoundary(): ReadableStream {
    return new Blob(['--', this.#boundary, CRLF]).stream();
  }

  #multipartHeader(name: string, type: 'file' | 'string'): ReadableStream {
    let filenamePart;

    if (type === 'file') {
      filenamePart = `; filename="${name}"`;
    } else {
      filenamePart = '';
    }

    return new Blob([
      `content-disposition: form-data; name="${name}"${filenamePart}`,
      CRLF,
      CRLF,
    ]).stream();
  }

  #multipartFooter(): ReadableStream {
    return new Blob(['--', this.#boundary, '--', CRLF]).stream();
  }

  contentType(): string {
    return `multipart/form-data; boundary=${this.#boundary}`;
  }

  stream(): ReadableStream {
    const streams: ReadableStream[] = [this.#multipartBoundary()];

    for (const [index, { field, value, options }] of this.#entries.entries()) {
      if (index !== 0) streams.push(this.#multipartBoundary());
      streams.push(
        this.#multipartHeader(field, options.type),
        value,
        new Blob([CRLF]).stream()
      );
    }

    streams.push(this.#multipartFooter());

    return chainStreams(streams);
  }
}
