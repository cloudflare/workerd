// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Fetch event info: the request, its redaction and getUnredacted(), and
// the response. A fetch whose handler throws has no response (exceptions).

import { item } from 'harness';
import {
  actorValues,
  assertDescribed,
  assertItem,
  fetchInfo,
  instance,
  kBasic,
  kBasicEvent,
  kBasicRequest,
} from 'expected';

// Header names are lowercase. A header is redacted if its name is cookie or
// set-cookie, or contains auth, jwt, key, secret or token, whatever its
// value. In the URL, each segment between separators that looks like an ID
// (32 or more hex digits, or 21 or more characters with at least two
// digits, two uppercase and two lowercase letters) or a card number is
// redacted. getUnredacted() returns the request as it came.
export const fetchEvent = {
  async test() {
    const d = await item('basic', kBasic);
    assertItem(d, { event: kBasicEvent });
    assertDescribed(
      d.request.unredacted,
      d.shapes,
      'unredacted',
      instance('Request', kBasicRequest, ['getUnredacted:wec'])
    );
  },
};

// A request without cf or headers, to a named entrypoint, whose name the
// item records.
export const fetchToNamedEntrypoint = {
  async test() {
    const d = await item('named', 'Named http://producer/named');
    assertItem(d, {
      entrypoint: 'Named',
      event: fetchInfo('http://producer/named', 200),
    });
  },
};

// The Actor's own fetch: a Durable Object's item has its ID. An upgrade's
// 101 isn't recorded.
export const actorFetchEvent = {
  async test() {
    const d = await item('websocket', 'Actor http://actor/websocket');
    assertItem(d, {
      ...actorValues('websocket'),
      event: fetchInfo('http://actor/websocket', undefined, {
        headers: { upgrade: 'websocket' },
      }),
    });
  },
};
