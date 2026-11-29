import * as assert from 'node:assert';

export { tests } from './autorag-api-test.js';

export const errorsWithCodes = {
  async test(_, env) {
    const params = { query: 'example query' };
    await assert.rejects(env.ai.autorag('missing-rag').search(params), {
      name: 'AutoRAGNotFoundError',
      message: 'AutoRAG not found',
      code: 1234,
    });
    await assert.rejects(env.ai.autorag('unauthorized-rag').aiSearch(params), {
      name: 'AutoRAGUnauthorizedError',
      message: 'Upstream denied access',
      code: 0,
    });
    await assert.rejects(env.ai.autorag().list(), {
      name: 'AutoRAGInternalError',
      message: 'Internal Error',
      code: 5678,
    });
  },
};

export const errorsWithoutCodes = {
  async test(_, env) {
    for (const [instance, name, message] of [
      ['no-code-rag', 'AutoRAGNotFoundError', 'AutoRAG not found'],
      ['string-code-rag', 'AutoRAGNotFoundError', 'AutoRAG not found'],
      ['plain-text-rag', 'AutoRAGInternalError', 'Upstream unavailable'],
      [undefined, 'AutoRAGNameNotSetError', 'AutoRAG name not defined'],
    ]) {
      await assert.rejects(
        env.ai.autorag(instance).search({ query: 'example query' }),
        (error) => {
          assert.strictEqual(error.name, name);
          assert.strictEqual(error.message, message);
          assert.ok(!('code' in error));
          return true;
        }
      );
    }
  },
};
