// Copyright (c) 2024 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
// @ts-expect-error - no type declarations for node:assert in this context
import * as assert from 'node:assert';
import { StreamableFormData } from './streaming-forms.js';

const encoder = new TextEncoder();
function inputStream(chunks) {
  return new ReadableStream({
    start(controller) {
      for (const chunk of chunks) {
        controller.enqueue(encoder.encode(chunk));
      }
      controller.close();
    },
  });
}

function multipartPart(chunks, onCancel) {
  let pulls = 0;
  const cancellations = [];
  const stream = new ReadableStream(
    {
      pull(controller) {
        const chunk = chunks[pulls++];
        if (chunk === undefined) controller.close();
        else controller.enqueue(encoder.encode(chunk));
      },
      cancel(reason) {
        cancellations.push(reason);
        return onCancel?.();
      },
    },
    { highWaterMark: 0 }
  );
  return {
    stream,
    cancellations,
    get pulls() {
      return pulls;
    },
  };
}

async function readImagePreamble(form, reader) {
  const boundary = form.contentType().split('boundary=')[1];
  let remaining = encoder.encode(
    `--${boundary}\r\ncontent-disposition: form-data; name="image"; filename="image"\r\n\r\n`
  ).length;
  while (remaining > 0) {
    const { done, value } = await reader.read();
    assert.strictEqual(done, false);
    remaining -= value.byteLength;
  }
  assert.strictEqual(remaining, 0);
}

export const test_multipart_backpressure_and_cancel = {
  async test() {
    const image = multipartPart(['header', 'body']);
    const overlay = multipartPart(['overlay']);
    const form = new StreamableFormData();
    form.append('image', image.stream, { type: 'file' });
    form.append('overlay', overlay.stream, { type: 'file' });
    const reader = form.stream().getReader();

    await readImagePreamble(form, reader);
    assert.strictEqual(image.pulls, 0);
    assert.strictEqual(image.stream.locked, false);
    assert.deepStrictEqual(
      (await reader.read()).value,
      encoder.encode('header')
    );
    await new Promise((resolve) => setTimeout(resolve, 0));
    assert.strictEqual(image.pulls, 1);
    assert.strictEqual(overlay.pulls, 0);

    const reason = new Error('consumer read only the image header');
    await reader.cancel(reason);
    assert.strictEqual((await reader.read()).done, true);
    assert.deepStrictEqual(image.cancellations, [reason]);
    assert.deepStrictEqual(overlay.cancellations, [reason]);
    assert.strictEqual(image.stream.locked, false);
    assert.strictEqual(overlay.stream.locked, false);
  },
};

export const test_multipart_cancel_before_reading = {
  async test() {
    const reason = new Error('consumer stopped');
    const cleanupError = new Error('part cleanup failed');
    const image = multipartPart(['image'], () => Promise.reject(cleanupError));
    const overlay = multipartPart(['overlay']);
    const form = new StreamableFormData();
    form.append('image', image.stream, { type: 'file' });
    form.append('overlay', overlay.stream, { type: 'file' });

    await assert.rejects(
      form.stream().cancel(reason),
      (error) => error === cleanupError
    );
    assert.deepStrictEqual(image.cancellations, [reason]);
    assert.deepStrictEqual(overlay.cancellations, [reason]);
    assert.strictEqual(image.pulls, 0);
    assert.strictEqual(overlay.pulls, 0);
  },
};

export const test_multipart_cancel_during_read = {
  async test() {
    const started = Promise.withResolvers();
    const finish = Promise.withResolvers();
    const cancellations = [];
    const image = new ReadableStream(
      {
        async pull(controller) {
          started.resolve();
          await finish.promise;
          if (cancellations.length === 0) controller.close();
        },
        cancel(reason) {
          cancellations.push(reason);
          finish.resolve();
        },
      },
      { highWaterMark: 0 }
    );
    const form = new StreamableFormData();
    form.append('image', image, { type: 'file' });
    const reader = form.stream().getReader();
    const reason = new Error('consumer stopped during read');

    try {
      await readImagePreamble(form, reader);
      const pending = reader.read();
      await started.promise;
      await reader.cancel(reason);
      assert.strictEqual((await pending).done, true);
      assert.deepStrictEqual(cancellations, [reason]);
      assert.strictEqual(image.locked, false);
    } finally {
      finish.resolve();
    }
  },
};

export const test_multipart_preserves_read_error = {
  async test() {
    const readError = new Error('part failed');
    const image = new ReadableStream(
      {
        pull() {
          throw readError;
        },
      },
      { highWaterMark: 0 }
    );
    const overlay = multipartPart(['overlay'], () =>
      Promise.reject(new Error('cleanup failed'))
    );
    const later = multipartPart(['later']);
    const form = new StreamableFormData();
    form.append('image', image, { type: 'file' });
    form.append('overlay', overlay.stream, { type: 'file' });
    form.append('later', later.stream);
    const reader = form.stream().getReader();

    await readImagePreamble(form, reader);
    await assert.rejects(reader.read(), (error) => error === readError);
    assert.deepStrictEqual(overlay.cancellations, [readError]);
    assert.deepStrictEqual(later.cancellations, [readError]);
    assert.strictEqual(image.locked, false);
    assert.strictEqual(overlay.pulls, 0);
    assert.strictEqual(later.pulls, 0);
  },
};

export const test_multipart_wire_bytes = {
  async test() {
    const form = new StreamableFormData();
    const image = new Blob([new Uint8Array([0, 255])]).stream();
    const empty = new Blob([]).stream();
    form.append('image', image, { type: 'file' });
    form.append('empty', empty, { type: 'file' });
    form.append('label', 'café');

    const prefix = 'multipart/form-data; boundary=';
    assert.ok(form.contentType().startsWith(prefix));
    const boundary = form.contentType().slice(prefix.length);
    const actual = new Uint8Array(
      await new Response(form.stream()).arrayBuffer()
    );
    const expected = new Uint8Array([
      ...encoder.encode(
        `--${boundary}\r\ncontent-disposition: form-data; name="image"; filename="image"\r\n\r\n`
      ),
      0,
      255,
      ...encoder.encode(
        `\r\n--${boundary}\r\ncontent-disposition: form-data; name="empty"; filename="empty"\r\n\r\n` +
          `\r\n--${boundary}\r\ncontent-disposition: form-data; name="label"\r\n\r\ncafé\r\n--${boundary}--\r\n`
      ),
    ]);
    assert.deepStrictEqual(actual, expected);
    assert.strictEqual(image.locked, false);
    assert.strictEqual(empty.locked, false);

    const emptyForm = new StreamableFormData();
    const emptyBoundary = emptyForm.contentType().slice(prefix.length);
    assert.strictEqual(
      await new Response(emptyForm.stream()).text(),
      `--${emptyBoundary}\r\n--${emptyBoundary}--\r\n`
    );
  },
};

/**
 * @typedef {{'images': ImagesBinding}} Env
 *
 */

/**
 * @param {Env} env
 * @param {string[]} chunks
 * @returns {Promise<string>}
 */
async function decodeBase64ThroughImagesBinding(env, chunks) {
  const result = await env.images
    .input(inputStream(chunks), { encoding: 'base64' })
    .output({ format: 'image/avif' });

  const body = await result.response().json();
  return body.image;
}

export const test_images_info_bitmap = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const info = await env.images.info(inputStream(['png']));
    assert.deepStrictEqual(info, {
      format: 'image/png',
      fileSize: 123,
      width: 123,
      height: 123,
    });
  },
};

export const test_images_info_bitmap_base64 = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const info = await env.images.info(inputStream([btoa('png')]), {
      encoding: 'base64',
    });
    assert.deepStrictEqual(info, {
      format: 'image/png',
      fileSize: 123,
      width: 123,
      height: 123,
    });
  },
};

export const test_images_info_svg = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const info = await env.images.info(inputStream(['<svg></svg>']));
    assert.deepStrictEqual(info, {
      format: 'image/svg+xml',
    });
  },
};

export const test_images_info_error = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    /**
     * @type {any} e;
     */
    let e;

    try {
      await env.images.info(inputStream(['BAD']));
    } catch (e2) {
      e = e2;
    }

    assert.equal(true, !!e);
    assert.equal(e.code, 123);
    assert.equal(e.message, 'IMAGES_INFO_ERROR 123: Bad request');
  },
};

export const test_images_transform = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */

  async test(_, env) {
    const result = await env.images
      .input(inputStream(['png']))
      .transform({ rotate: 90 })
      .output({ format: 'image/avif', anim: true });

    // Would be image/avif in real life, but mock always returns JSON
    assert.strictEqual(result.contentType(), 'application/json');
    const body = await result.response().json();

    assert.deepStrictEqual(body, {
      image: 'png',
      output_format: 'image/avif',
      transforms: [{ imageIndex: 0, rotate: 90 }],
      anim: 'true',
    });
  },
};

export const test_images_response_default_headers = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const result = await env.images
      .input(inputStream(['png']))
      .output({ format: 'image/avif' });

    const response = result.response();

    assert.strictEqual(
      response.headers.get('content-type'),
      'application/json'
    );
    assert.strictEqual(response.headers.get('cache-control'), null);
  },
};

export const test_images_response_custom_headers = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const result = await env.images
      .input(inputStream(['png']))
      .output({ format: 'image/avif' });

    const response = result.response({
      headers: {
        'Cache-Control': 'public, max-age=3600, stale-while-revalidate=86400',
        'Cache-Tag': 'my-tag',
      },
    });

    assert.strictEqual(
      response.headers.get('cache-control'),
      'public, max-age=3600, stale-while-revalidate=86400'
    );
    assert.strictEqual(response.headers.get('cache-tag'), 'my-tag');
    // content-type still reflects the transformed image
    assert.strictEqual(
      response.headers.get('content-type'),
      'application/json'
    );
  },
};

export const test_images_response_content_type_not_overridable = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const result = await env.images
      .input(inputStream(['png']))
      .output({ format: 'image/avif' });

    // Attempting to set a conflicting content-type
    // the transformed image's actual content type always wins.
    const response = result.response({
      headers: { 'Content-Type': 'text/plain' },
    });

    assert.strictEqual(
      response.headers.get('content-type'),
      'application/json'
    );
  },
};

export const test_images_nested_draw = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */

  async test(_, env) {
    const result = await env.images
      .input(inputStream(['png']))
      .transform({ rotate: 90 })
      .draw(env.images.input(inputStream(['png1'])).transform({ rotate: 180 }))
      .draw(
        env.images
          .input(inputStream(['png2']))
          .draw(inputStream(['png3']))
          .transform({ rotate: 270 })
      )
      .draw(inputStream(['png4']))
      .output({ format: 'image/avif' });

    // Would be image/avif in real life, but mock always returns JSON
    assert.strictEqual(result.contentType(), 'application/json');
    const body = await result.response().json();

    assert.deepStrictEqual(body, {
      image: 'png',
      draw_image: ['png1', 'png2', 'png3', 'png4'],
      output_format: 'image/avif',
      transforms: [
        { imageIndex: 0, rotate: 90 },
        { imageIndex: 1, rotate: 180 },
        { drawImageIndex: 1, targetImageIndex: 0 },
        { drawImageIndex: 3, targetImageIndex: 2 },
        { imageIndex: 2, rotate: 270 },
        { drawImageIndex: 2, targetImageIndex: 0 },
        { drawImageIndex: 4, targetImageIndex: 0 },
      ],
    });
  },
};

export const test_images_transformer_draw_twice_disallowed = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */

  async test(_, env) {
    /**
     * @type {any} e;
     */
    let e;

    let t = env.images.input(inputStream(['png1']));

    try {
      await env.images
        .input(inputStream(['png']))
        .draw(t)
        .draw(t)
        .output({ format: 'image/avif' });
    } catch (e1) {
      e = e1;
    }

    assert.equal(true, !!e);
    assert.equal(e.code, 9525);
    assert.equal(
      e.message,
      'IMAGES_TRANSFORM_ERROR 9525: ImageTransformer consumed; you may only call .output() or draw a transformer once'
    );
  },
};

export const test_images_transformer_already_consumed_disallowed = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */

  async test(_, env) {
    /**
     * @type {any} e;
     */
    let e;

    let t = env.images.input(inputStream(['png1']));

    await t.output({});

    try {
      await env.images
        .input(inputStream(['png']))
        .draw(t)
        .output({ format: 'image/avif' });
    } catch (e1) {
      e = e1;
    }

    assert.equal(true, !!e);
    assert.equal(e.code, 9525);
    assert.equal(
      e.message,
      'IMAGES_TRANSFORM_ERROR 9525: ImageTransformer consumed; you may only call .output() or draw a transformer once'
    );
  },
};

export const test_images_transform_bad = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */

  async test(_, env) {
    /**
     * @type {any} e;
     */
    let e;

    try {
      await env.images
        .input(inputStream(['BAD']))
        .transform({ rotate: 90 })
        .output({ format: 'image/avif' });
    } catch (e2) {
      e = e2;
    }

    assert.equal(true, !!e);
    assert.equal(e.code, 123);
    assert.equal(e.message, 'IMAGES_TRANSFORM_ERROR 123: Bad request');
  },
};

export const test_images_transform_consumed = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */

  async test(_, env) {
    /**
     * @type {any} e;
     */
    let e;

    try {
      let transformer = env.images
        .input(inputStream(['png']))
        .transform({ rotate: 90 });

      await transformer.output({ format: 'image/avif' });
      await transformer.output({ format: 'image/avif' });
    } catch (e2) {
      e = e2;
    }

    assert.equal(true, !!e);
    assert.equal(e.code, 9525);
    assert.equal(
      e.message,
      'IMAGES_TRANSFORM_ERROR 9525: ImageTransformer consumed; you may only call .output() or draw a transformer once'
    );
  },
};

const ENCODE_BLOCKSIZE = 32 * 1024 + 1;
const DECODE_BLOCKSIZE = 32 * 1024;

export const test_images_base64_input = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const inputs = {
      smallInput: 'QUFB',
      blockSizeInput: 'QUFB'.repeat(DECODE_BLOCKSIZE / 'QUFB'.length),
      twoBlockInput: 'QUFB'.repeat(DECODE_BLOCKSIZE / 'QUFB'.length + 1),
      hugeInput: 'QUFB'.repeat((DECODE_BLOCKSIZE * 20) / 'QUFB'.length),
    };

    for (let testName in inputs) {
      const input = inputs[testName];

      const result = await env.images
        .input(inputStream([input]), { encoding: 'base64' })
        .transform({ rotate: 90 })
        .output({ format: 'image/avif' });

      // Would be image/avif in real life, but mock always returns JSON
      assert.strictEqual(result.contentType(), 'application/json');
      const body = await result.response().json();

      assert.deepStrictEqual(body, {
        image: atob(input),
        output_format: 'image/avif',
        transforms: [{ imageIndex: 0, rotate: 90 }],
      });
    }
  },
};

export const test_images_base64_output = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */

  async test(_, env) {
    // We can't really control the length of the output here as it also has
    // a JSON body around it
    const inputs = {
      smallInput: 'A',
      twoBlockInput: 'A'.repeat(ENCODE_BLOCKSIZE + 1),
      hugeInput: 'A'.repeat(ENCODE_BLOCKSIZE * 20),
    };

    for (const testName in inputs) {
      const input = inputs[testName];

      const result = await env.images
        .input(inputStream([input]))
        .transform({ rotate: 90 })
        .output({ format: 'image/avif' });

      // Would be image/avif in real life, but mock always returns JSON
      assert.strictEqual(result.contentType(), 'application/json');
      const bodyBase64 = await new Response(
        await result.image({ encoding: 'base64' })
      ).text();
      const body = JSON.parse(atob(bodyBase64));

      assert.deepStrictEqual(body, {
        image: input,
        output_format: 'image/avif',
        transforms: [{ imageIndex: 0, rotate: 90 }],
      });
    }
  },
};

export const test_images_base64_empty_input = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    assert.strictEqual(await decodeBase64ThroughImagesBinding(env, []), '');
  },
};

export const test_images_base64_padding = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    assert.strictEqual(
      await decodeBase64ThroughImagesBinding(env, ['QQ==']),
      'A'
    );
    assert.strictEqual(
      await decodeBase64ThroughImagesBinding(env, ['QWI=']),
      'Ab'
    );
    assert.strictEqual(
      await decodeBase64ThroughImagesBinding(env, ['QWJj']),
      'Abc'
    );
  },
};

export const test_images_base64_chunk_boundaries = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    assert.strictEqual(
      await decodeBase64ThroughImagesBinding(env, ['QUFB', 'QUFB']),
      'AAAAAA'
    );
  },
};

export const test_images_base64_small_chunks = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    // 1 byte chunks
    assert.strictEqual(
      await decodeBase64ThroughImagesBinding(env, [
        'Q',
        'U',
        'F',
        'B',
        'Q',
        'U',
        'F',
        'B',
      ]),
      'AAAAAA'
    );

    // 2 byte chunks
    assert.strictEqual(
      await decodeBase64ThroughImagesBinding(env, ['QU', 'FB', 'QU', 'FB']),
      'AAAAAA'
    );

    // 3 byte chunks
    assert.strictEqual(
      await decodeBase64ThroughImagesBinding(env, ['QUF', 'BQU', 'FB']),
      'AAAAAA'
    );
  },
};
// GET metadata
export const test_images_get_success = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const metadata = await env.images.hosted.image('test-image-id').details();
    assert.notEqual(metadata, null);
    assert.equal(metadata.id, 'test-image-id');
    assert.equal(metadata.filename, 'test.jpg');
    assert.equal(metadata.requireSignedURLs, false);
    assert.equal(metadata.creator, 'test-creator');
  },
};

export const test_images_get_not_found = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const metadata = await env.images.hosted.image('not-found').details();
    assert.equal(metadata, null);
  },
};

// GET image blob
export const test_images_getImage_success = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const stream = await env.images.hosted.image('test-image-id').bytes();
    assert.notEqual(stream, null);

    const reader = stream.getReader();
    let result = '';
    while (true) {
      const { done, value } = await reader.read();
      if (done) break;
      result += new TextDecoder().decode(value);
    }

    assert.equal(result, 'MOCK_IMAGE_DATA_test-image-id');
  },
};

export const test_images_getImage_not_found = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const stream = await env.images.hosted.image('not-found').bytes();
    assert.equal(stream, null);
  },
};

export const test_images_signed_url = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const url = await env.images.hosted
      .image('test-image-id')
      .signedUrl({ variant: 'private' });

    assert.equal(
      url,
      'https://imagedelivery.example/test-image-id/private?sig=mock-signature'
    );
  },
};

// UPLOAD
export const test_images_upload_with_options = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const imageData = new Blob(['test image']).stream();
    const metadata = await env.images.hosted.upload(imageData, {
      id: 'custom-id',
      filename: 'upload-test.jpg',
      requireSignedURLs: true,
      metadata: { key: 'value' },
      creator: 'upload-creator',
    });

    assert.equal(metadata.id, 'custom-id');
    assert.equal(metadata.filename, 'upload-test.jpg');
    assert.equal(metadata.requireSignedURLs, true);
    assert.deepStrictEqual(metadata.meta, { key: 'value' });
    assert.equal(metadata.creator, 'upload-creator');
  },
};

export const test_images_upload_arraybuffer = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const buffer = new TextEncoder().encode('test image').buffer;
    const metadata = await env.images.hosted.upload(buffer);

    assert.notEqual(metadata, null);
    assert.equal(typeof metadata.id, 'string');
  },
};

// UPDATE
export const test_images_update_success = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const metadata = await env.images.hosted.image('test-image-id').update({
      requireSignedURLs: true,
      metadata: { updated: true },
      creator: 'update-creator',
    });

    assert.equal(metadata.id, 'test-image-id');
    assert.equal(metadata.requireSignedURLs, true);
    assert.deepStrictEqual(metadata.meta, { updated: true });
    assert.equal(metadata.creator, 'update-creator');
  },
};

export const test_images_update_not_found = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    /**
     * @type {any} e;
     */
    let e;
    try {
      await env.images.hosted
        .image('not-found')
        .update({ requireSignedURLs: true });
    } catch (err) {
      e = err;
    }
    assert.notEqual(e, undefined);
    assert.equal(e.message.includes('not found'), true);
  },
};

// DELETE
export const test_images_delete_success = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const result = await env.images.hosted.image('test-image-id').delete();
    assert.equal(result, true);
  },
};

export const test_images_delete_not_found = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const result = await env.images.hosted.image('not-found').delete();
    assert.equal(result, false);
  },
};

// LIST
export const test_images_list_default = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const result = await env.images.hosted.list();

    assert.notEqual(result.images, null);
    assert.equal(Array.isArray(result.images), true);
    assert.equal(result.images.length, 2);
    assert.equal(result.listComplete, true);
  },
};

export const test_images_list_with_options = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const result = await env.images.hosted.list({
      limit: 1,
      sortOrder: 'asc',
    });

    assert.equal(result.images.length, 1);
  },
};

export const test_images_list_metadata_filter_forwards_correctly = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const result = await env.images.hosted.list({
      filter: {
        metadata: {
          status: 'active',
          priority: { gte: 1, lte: 3 },
          'config.region': 'eu-west',
        },
      },
    });

    assert.equal(result.images.length, 1);
    assert.equal(result.images[0].id, 'image-1');
  },
};

// UPLOAD with base64 encoding
export const test_images_upload_base64_stream = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    // Create base64-encoded data
    const imageData = 'test image content';
    const base64Data = btoa(imageData);
    const stream = new Blob([base64Data]).stream();

    const metadata = await env.images.hosted.upload(stream, {
      filename: 'base64-test.jpg',
      encoding: 'base64',
    });

    assert.equal(metadata.filename, 'base64-test.jpg');
    assert.notEqual(metadata.id, null);
  },
};

export const test_images_upload_base64_arraybuffer = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    // Create base64-encoded ArrayBuffer
    const imageData = 'test image content';
    const base64Data = btoa(imageData);
    const buffer = new TextEncoder().encode(base64Data).buffer;

    const metadata = await env.images.hosted.upload(buffer, {
      filename: 'base64-buffer-test.jpg',
      encoding: 'base64',
    });

    assert.equal(metadata.filename, 'base64-buffer-test.jpg');
    assert.notEqual(metadata.id, null);
  },
};

export const test_images_text_only = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const result = await env.images
      .text('Hello World', {
        font: { url: 'https://example.com/font.ttf' },
        size: 48,
        color: '#FF0000',
      })
      .output({ format: 'image/png' });

    const body = await result.response().json();
    assert.deepStrictEqual(body.text_input, {
      text: 'Hello World',
      font: { url: 'https://example.com/font.ttf' },
      size: 48,
      color: '#FF0000',
    });
    assert.equal(body.output_format, 'image/png');
  },
};

export const test_images_text_minimal_options = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const result = await env.images
      .text('Minimal Text', {
        font: { url: 'https://example.com/font.ttf' },
      })
      .output({ format: 'image/png' });

    const body = await result.response().json();
    // size and color should be omitted when not provided
    assert.deepStrictEqual(body.text_input, {
      text: 'Minimal Text',
      font: { url: 'https://example.com/font.ttf' },
    });
    assert.equal(body.output_format, 'image/png');
  },
};

export const test_images_text_with_transform = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const result = await env.images
      .text('Rotated Text', {
        font: { url: 'https://example.com/font.ttf' },
        size: 64,
        color: 'blue',
      })
      .transform({ rotate: 90 })
      .output({ format: 'image/png' });

    const body = await result.response().json();
    assert.deepStrictEqual(body.text_input, {
      text: 'Rotated Text',
      font: { url: 'https://example.com/font.ttf' },
      size: 64,
      color: 'blue',
    });
    assert.deepStrictEqual(body.transforms, [{ rotate: 90, imageIndex: 0 }]);
  },
};

export const test_images_draw_text_on_image = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const result = await env.images
      .input(inputStream(['png']))
      .draw(
        env.images.text('Overlay', {
          font: { url: 'https://example.com/font.ttf' },
          size: 72,
          color: 'red',
        }),
        { top: 20, left: 10, opacity: 0.9 }
      )
      .output({ format: 'image/png' });

    const body = await result.response().json();
    assert.equal(body.image, 'png');
    assert.deepStrictEqual(body.draw_text, [
      {
        text: 'Overlay',
        font: { url: 'https://example.com/font.ttf' },
        size: 72,
        color: 'red',
      },
    ]);
  },
};

export const test_images_draw_image_on_text = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const result = await env.images
      .text('Background Text', {
        font: { url: 'https://example.com/font.ttf' },
        size: 100,
        color: '#0000FF',
      })
      .draw(env.images.input(inputStream(['logo'])), {
        top: 10,
        left: 10,
      })
      .output({ format: 'image/png' });

    const body = await result.response().json();
    assert.deepStrictEqual(body.text_input, {
      text: 'Background Text',
      font: { url: 'https://example.com/font.ttf' },
      size: 100,
      color: '#0000FF',
    });
    assert.deepStrictEqual(body.draw_image, ['logo']);
  },
};

export const test_images_draw_text_on_text = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const result = await env.images
      .text('Background', {
        font: { url: 'https://example.com/bg-font.ttf' },
        size: 100,
        color: 'blue',
      })
      .draw(
        env.images.text('Foreground', {
          font: { url: 'https://example.com/fg-font.ttf' },
          size: 50,
          color: 'red',
        }),
        { top: 50, left: 50 }
      )
      .output({ format: 'image/png' });

    const body = await result.response().json();
    assert.deepStrictEqual(body.text_input, {
      text: 'Background',
      font: { url: 'https://example.com/bg-font.ttf' },
      size: 100,
      color: 'blue',
    });
    assert.deepStrictEqual(body.draw_text, [
      {
        text: 'Foreground',
        font: { url: 'https://example.com/fg-font.ttf' },
        size: 50,
        color: 'red',
      },
    ]);
  },
};

export const test_images_mixed_overlays = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const result = await env.images
      .input(inputStream(['product']))
      .draw(inputStream(['logo']))
      .draw(
        env.images.text('SALE!', {
          font: { url: 'https://example.com/bold.ttf' },
          size: 72,
          color: '#FF0000',
        })
      )
      .draw(
        env.images.text('50% OFF', {
          font: { url: 'https://example.com/bold.ttf' },
          size: 48,
          color: '#FFD700',
        })
      )
      .output({ format: 'image/jpeg' });

    const body = await result.response().json();
    assert.equal(body.image, 'product');
    assert.deepStrictEqual(body.draw_image, ['logo']);
    assert.deepStrictEqual(body.draw_text, [
      {
        text: 'SALE!',
        font: { url: 'https://example.com/bold.ttf' },
        size: 72,
        color: '#FF0000',
      },
      {
        text: '50% OFF',
        font: { url: 'https://example.com/bold.ttf' },
        size: 48,
        color: '#FFD700',
      },
    ]);
  },
};

// CREATE DIRECT UPLOAD
export const test_images_create_direct_upload_default = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const result = await env.images.hosted.createDirectUpload();

    assert.notEqual(result.id, null);
    assert.equal(result.uploadURL.includes(result.id), true);
  },
};

export const test_images_create_direct_upload_with_options = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const result = await env.images.hosted.createDirectUpload({
      id: 'custom-upload-id',
      requireSignedURLs: true,
      metadata: { userId: 'abc123' },
      creator: 'direct-upload-creator',
      expiresIn: 600,
    });

    assert.equal(result.id, 'custom-upload-id');
    assert.equal(result.uploadURL.includes('custom-upload-id'), true);
  },
};

export const test_images_input_accepts_arraybuffer = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const buffer = new TextEncoder().encode('test image data').buffer;
    const result = await env.images
      .input(buffer)
      .output({ format: 'image/avif' });

    const response = await result.response();
    assert.equal(response.status, 200);
  },
};

export const test_images_input_accepts_uint8array = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const uint8 = new TextEncoder().encode('test image data');
    const result = await env.images
      .input(uint8)
      .output({ format: 'image/avif' });

    const response = await result.response();
    assert.equal(response.status, 200);
  },
};

export const test_images_draw_accepts_arraybuffer = {
  /**
   * @param {unknown} _
   * @param {Env} env
   */
  async test(_, env) {
    const imageBuffer = new TextEncoder().encode('base image').buffer;
    const overlayBuffer = new TextEncoder().encode('overlay image').buffer;

    const result = await env.images
      .input(imageBuffer)
      .draw(env.images.input(overlayBuffer))
      .output({ format: 'image/png' });

    const response = await result.response();
    assert.equal(response.status, 200);
  },
};
