// Copyright (c) 2025 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import { WorkerEntrypoint, RpcTarget } from 'cloudflare:workers';

/**
 * @param {FormDataEntryValue | null} blob
 * @returns {Promise<string | null>}
 */
async function imageAsString(blob) {
  if (blob === null) {
    return null;
  }

  if (typeof blob === 'string') {
    return null;
  }

  return blob.text();
}

function resolveMetaPath(obj, path) {
  return path
    .split('.')
    .reduce(
      (acc, key) => (acc && typeof acc === 'object' ? acc[key] : undefined),
      obj
    );
}

function matchesCondition(actual, condition) {
  if (
    condition === null ||
    typeof condition !== 'object' ||
    Array.isArray(condition)
  ) {
    return actual === condition;
  }

  return Object.entries(condition).every(([op, expected]) => {
    switch (op) {
      case 'eq':
        return actual === expected;
      case 'in':
        return (
          Array.isArray(expected) &&
          expected.some((candidate) => candidate === actual)
        );
      case 'gt':
        return typeof actual === 'number' && actual > expected;
      case 'gte':
        return typeof actual === 'number' && actual >= expected;
      case 'lt':
        return typeof actual === 'number' && actual < expected;
      case 'lte':
        return typeof actual === 'number' && actual <= expected;
      default:
        return false;
    }
  });
}

function matchesMetadataFilters(image, filters) {
  if (!filters) {
    return true;
  }

  return Object.entries(filters).every(([field, condition]) =>
    matchesCondition(resolveMetaPath(image.meta ?? {}, field), condition)
  );
}

class ImageHandleMock extends RpcTarget {
  /** @type {string} */
  #imageId;

  /** @param {string} imageId */
  constructor(imageId) {
    super();
    this.#imageId = imageId;
  }

  async details() {
    if (this.#imageId === 'not-found') {
      return null;
    }

    return {
      id: this.#imageId,
      filename: 'test.jpg',
      uploaded: '2024-01-01T00:00:00Z',
      requireSignedURLs: false,
      variants: ['public'],
      meta: {},
      draft: false,
      creator: 'test-creator',
    };
  }

  async bytes() {
    if (this.#imageId === 'not-found') {
      return null;
    }

    const mockData = `MOCK_IMAGE_DATA_${this.#imageId}`;
    return new Blob([mockData]).stream();
  }

  async signedUrl(options) {
    return `https://imagedelivery.example/${this.#imageId}/${options.variant}?sig=mock-signature`;
  }

  /**
   * @param {ImageUpdateOptions} body
   * @returns {Promise<ImageMetadata>}
   */
  async update(body) {
    if (this.#imageId === 'not-found') {
      throw new Error('Image not found');
    }

    return {
      id: this.#imageId,
      filename: 'updated.jpg',
      uploaded: '2024-01-01T00:00:00Z',
      requireSignedURLs:
        body.requireSignedURLs !== undefined ? body.requireSignedURLs : false,
      variants: ['public'],
      meta: body.metadata || {},
      draft: false,
      creator: body.creator,
    };
  }

  /**
   * @returns {Promise<boolean>}
   */
  async delete() {
    return this.#imageId !== 'not-found';
  }
}

export class ServiceEntrypoint extends WorkerEntrypoint {
  /**
   * @param {string} imageId
   * @returns {ImageHandleMock}
   */
  image(imageId) {
    return new ImageHandleMock(imageId);
  }

  async upload(image, options) {
    // Handle both ReadableStream and ArrayBuffer
    const buffer =
      image instanceof ArrayBuffer
        ? image
        : await new Response(image).arrayBuffer();

    const decoder = new TextDecoder();
    const text = decoder.decode(buffer);

    if (text === 'INVALID') {
      throw new Error('Invalid image data');
    }

    return {
      id: options?.id || 'generated-id',
      filename: options?.filename || 'uploaded.jpg',
      uploaded: '2024-01-01T00:00:00Z',
      requireSignedURLs: options?.requireSignedURLs || false,
      variants: ['public'],
      meta: options?.metadata || {},
      draft: false,
      creator: options?.creator,
    };
  }

  /**
   * @param {ImageListOptions} [options]
   * @returns {Promise<ImageList>}
   */
  async list(options) {
    const images = [
      {
        id: 'image-1',
        filename: 'test1.jpg',
        uploaded: '2024-01-01T00:00:00Z',
        requireSignedURLs: false,
        variants: ['public'],
        meta: { status: 'active', priority: 1, config: { region: 'eu-west' } },
        creator: 'test-creator',
      },
      {
        id: 'image-2',
        filename: 'test2.jpg',
        uploaded: '2024-01-02T00:00:00Z',
        requireSignedURLs: false,
        variants: ['public'],
        meta: {
          status: 'archived',
          priority: 5,
          config: { region: 'us-east' },
        },
        creator: 'test-creator',
      },
    ];

    const filtered = images.filter((image) =>
      matchesMetadataFilters(image, options?.filter?.metadata)
    );

    const limit = options?.limit || 50;
    const slicedImages = filtered.slice(0, limit);

    return {
      images: slicedImages,
      listComplete: true,
    };
  }

  /**
   * @param {ImageDirectUploadOptions} [options]
   * @returns {Promise<ImageDirectUploadResult>}
   */
  async createDirectUpload(options) {
    const id = options?.id || 'generated-upload-id';
    return {
      id,
      uploadURL: `https://upload.imagedelivery.example/${id}`,
    };
  }

  /**
   * Handle HTTP requests for info and transform operations.
   * In production these go to a separate transformation service,
   * but in tests we mock both the ServiceEntrypoint and transformation service in one place.
   * @param {Request} request
   * @returns {Promise<Response>}
   */
  async fetch(request) {
    const form = await request.formData();
    const image = (await imageAsString(form.get('image'))) || '';
    if (image.includes('BAD')) {
      return new Response('ERROR 123: Bad request', {
        status: 409,
        headers: {
          'cf-images-binding': 'err=123',
        },
      });
    }

    switch (new URL(request.url).pathname) {
      case '/info':
        if (image.includes('<svg')) {
          return Response.json({
            format: 'image/svg+xml',
          });
        } else {
          return Response.json({
            format: 'image/png',
            file_size: 123,
            width: 123,
            height: 123,
          });
        }
      case '/transform': {
        /** @type {any} */
        const obj = {
          image: await imageAsString(form.get('image')),
          // @ts-expect-error - form.get() returns FormDataEntryValue which is not assignable to string
          transforms: JSON.parse(form.get('transforms') || '{}'),
        };
        for (const x of [
          'output_format',
          'output_quality',
          'background',
          'anim',
          'metadata',
        ]) {
          if (form.get(x)) {
            obj[x] = form.get(x);
          }
        }

        if (form.get('text_input')) {
          // @ts-expect-error - form.get() returns FormDataEntryValue
          obj['text_input'] = JSON.parse(form.get('text_input'));
        }

        if (form.get('draw_image')) {
          const drawImages = [];
          for (const entry of form.getAll('draw_image')) {
            drawImages.push(await imageAsString(entry));
          }
          obj['draw_image'] = drawImages;
        }

        if (form.get('draw_text')) {
          const drawTexts = [];
          for (const entry of form.getAll('draw_text')) {
            // @ts-expect-error - form.get() returns FormDataEntryValue
            drawTexts.push(JSON.parse(entry));
          }
          obj['draw_text'] = drawTexts;
        }

        return Response.json(obj);
      }
    }

    throw new Error('Unexpected mock invocation');
  }
}

export default {
  /**
   * @param {Request} request
   * @param {*} env
   * @param {ExecutionContext} ctx
   * @returns {Promise<Response>}
   */
  async fetch(request, env, ctx) {
    const entrypoint = new ServiceEntrypoint(ctx, env);
    return entrypoint.fetch(request);
  },
};
