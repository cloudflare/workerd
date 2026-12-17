// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// delete() and, under the `experimental` flag, deleteBulk(). delete() sends
// an HTTP DELETE whose path is built with kj::encodeUriComponent, not
// kj::Url's path encoding (compare get.js's keyEncoding). deleteBulk() calls
// the namespace service's `delete` RPC method with its argument as it is,
// and returns that call's result, which is not a Promise.

import { strictEqual } from 'node:assert';
import { KV, MOCK, rejected, resolved, runVectors } from 'harness';
import { legacyFlags } from 'which-impl';

export const deleteBasics = {
  async test() {
    await runVectors(EXPECTED, 'deleteBasics', [
      {
        name: 'delete success',
        run: () => KV.delete('k'),
      },
      {
        name: 'delete success with body',
        run: () => KV.delete('k'),
        responses: [{ body: 'ignored' }],
      },
      {
        name: 'delete 404',
        run: () => KV.delete('k'),
        responses: [{ status: 404 }],
      },
    ]);
  },
};

// The cases of src/workerd/api/tests/kv-test.js's deleteBulkTest, plus how
// arguments reach the RPC method.
export const deleteBulk = {
  async test() {
    await runVectors(EXPECTED, 'deleteBulk', [
      {
        name: 'deleteBulk single key',
        run: () => KV.deleteBulk('success'),
      },
      {
        name: 'deleteBulk failure',
        run: () => KV.deleteBulk('error'),
      },
      {
        name: 'deleteBulk multiple keys',
        run: () => KV.deleteBulk(['key1', 'key2', 'key3']),
      },
      {
        name: 'deleteBulk too many keys',
        run: () =>
          KV.deleteBulk(Array.from({ length: 101 }, (_, i) => `key${i + 1}`)),
      },
      {
        name: 'deleteBulk multiple keys with failure',
        run: () => KV.deleteBulk(['key1', 'error']),
      },
      {
        name: 'deleteBulk no arguments',
        run: () => KV.deleteBulk(),
      },
      {
        name: 'deleteBulk unvalidated keys',
        run: () => KV.deleteBulk(['', '.', 5, null]),
      },
      {
        name: 'deleteBulk extra arguments',
        run: () => KV.deleteBulk('a', 'b'),
      },
      {
        name: 'deleteBulk trailing undefined',
        run: () => KV.deleteBulk('a', undefined),
      },
      {
        name: 'deleteBulk uncloneable argument',
        run: () => KV.deleteBulk(Symbol('s')),
      },
    ]);
  },
};

export const deleteBulkResultShape = {
  async test() {
    const result = KV.deleteBulk('success');
    strictEqual(result instanceof Promise, false);
    strictEqual(typeof result.then, 'function');
    strictEqual(
      Object.prototype.toString.call(result),
      legacyFlags ? '[object Object]' : '[object JsRpcPromise]'
    );
    strictEqual(await result, undefined);
  },
};

// deleteBulk() calls the RPC method without a JavaScript lookup, so a
// `delete` that user code sets on Fetcher.prototype is not what it calls.
export const deleteBulkIgnoresFetcherPrototype = {
  async test() {
    const proto = Object.getPrototypeOf(MOCK);
    proto.delete = () => {
      throw new Error('Fetcher.prototype.delete was called');
    };
    try {
      // A JavaScript lookup on a Fetcher finds it.
      strictEqual(MOCK.delete, proto.delete);
      await MOCK.reset([]);
      strictEqual(await KV.deleteBulk('success'), undefined);
      const { requests } = await MOCK.takeLog();
      strictEqual(requests.length, 1);
      strictEqual(requests[0].rpc, 'delete');
    } finally {
      delete proto.delete;
    }
  },
};

const EXPECTED = {
  deleteBasics: {
    'delete success': resolved(
      '<undefined>',
      'DELETE https://fake-host/k?urlencoded=true body=""'
    ),
    'delete success with body': resolved(
      '<undefined>',
      'DELETE https://fake-host/k?urlencoded=true body=""'
    ),
    'delete 404': rejected(
      'Error: KV DELETE failed: 404 Not Found',
      'DELETE https://fake-host/k?urlencoded=true body=""'
    ),
  },
  deleteBulk: {
    'deleteBulk single key': {
      notAPromise: true,
      resolved: '<undefined>',
      requests: ['rpc delete("success")'],
    },
    'deleteBulk failure': {
      notAPromise: true,
      rejected: 'Error: KV DELETE failed: 500 failed to delete a single key',
      requests: ['rpc delete("error")'],
    },
    'deleteBulk multiple keys': {
      notAPromise: true,
      resolved: '<undefined>',
      requests: ['rpc delete(["key1","key2","key3"])'],
    },
    'deleteBulk too many keys': {
      notAPromise: true,
      rejected:
        'Error: KV DELETE failed: 400 You can delete maximum of 100 keys per request',
      requests: [
        'rpc delete(["key1","key2","key3","key4","key5","key6","key7","key8","key9","key10","key11","key12","key13","key14","key15","key16","key17","key18","key19","key20","key21","key22","key23","key24","key25","key26","key27","key28","key29","key30","key31","key32","key33","key34","key35","key36","key37","key38","key39","key40","key41","key42","key43","key44","key45","key46","key47","key48","key49","key50","key51","key52","key53","key54","key55","key56","key57","key58","key59","key60","key61","key62","key63","key64","key65","key66","key67","key68","key69","key70","key71","key72","key73","key74","key75","key76","key77","key78","key79","key80","key81","key82","key83","key84","key85","key86","key87","key88","key89","key90","key91","key92","key93","key94","key95","key96","key97","key98","key99","key100","key101"])',
      ],
    },
    'deleteBulk multiple keys with failure': {
      notAPromise: true,
      rejected:
        'Error: KV DELETE failed: 500 failed to delete a single key from batch',
      requests: ['rpc delete(["key1","error"])'],
    },
    'deleteBulk no arguments': {
      notAPromise: true,
      resolved: '<undefined>',
      requests: ['rpc delete()'],
    },
    'deleteBulk unvalidated keys': {
      notAPromise: true,
      resolved: '<undefined>',
      requests: ['rpc delete(["",".",5,null])'],
    },
    'deleteBulk extra arguments': {
      notAPromise: true,
      resolved: '<undefined>',
      requests: ['rpc delete("a","b")'],
    },
    'deleteBulk trailing undefined': {
      notAPromise: true,
      resolved: '<undefined>',
      requests: ['rpc delete("a",null)'],
    },
    'deleteBulk uncloneable argument': {
      notAPromise: true,
      rejected: 'DOMException DataCloneError: Symbol(s) could not be cloned.',
      requests: [],
    },
  },
};
