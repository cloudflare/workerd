// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Local DNS-over-HTTPS mock answering cloudflare-dns.com/dns-query requests
// for dns-nodejs-test.js so the test runs hermetically without live internet
// egress.

const TYPES = {
  A: 1,
  NS: 2,
  CNAME: 5,
  SOA: 6,
  PTR: 12,
  MX: 15,
  TXT: 16,
  AAAA: 28,
  SRV: 33,
  NAPTR: 35,
  CAA: 257,
};

const ANSWERS = {
  'nodejs.org:A': [
    { name: 'nodejs.org', type: TYPES.A, TTL: 247, data: '104.16.213.131' },
    { name: 'nodejs.org', type: TYPES.A, TTL: 247, data: '104.16.212.131' },
  ],
  'nodejs.org:AAAA': [
    {
      name: 'nodejs.org',
      type: TYPES.AAAA,
      TTL: 247,
      data: '2606:4700::6810:d483',
    },
    {
      name: 'nodejs.org',
      type: TYPES.AAAA,
      TTL: 247,
      data: '2606:4700::6810:d583',
    },
  ],
  'nodejs.org:TXT': [
    {
      name: 'nodejs.org',
      type: TYPES.TXT,
      TTL: 300,
      data: '"google-site-verification=example"',
    },
    {
      name: 'nodejs.org',
      type: TYPES.TXT,
      TTL: 300,
      data: '"v=spf1 include:aspmx.googlemail.com -all"',
    },
  ],
  'nodejs.org:MX': [
    {
      name: 'nodejs.org',
      type: TYPES.MX,
      TTL: 300,
      data: '10 aspmx.l.google.com.',
    },
    {
      name: 'nodejs.org',
      type: TYPES.MX,
      TTL: 300,
      data: '20 alt1.aspmx.l.google.com.',
    },
  ],
  'nodejs.org:NS': [
    {
      name: 'nodejs.org',
      type: TYPES.NS,
      TTL: 86400,
      data: 'meera.ns.cloudflare.com.',
    },
    {
      name: 'nodejs.org',
      type: TYPES.NS,
      TTL: 86400,
      data: 'pablo.ns.cloudflare.com.',
    },
  ],
  'nodejs.org:SOA': [
    {
      name: 'nodejs.org',
      type: TYPES.SOA,
      TTL: 1800,
      data: 'ns1.nodejs.org. dns.nodejs.org. 2423073407 10000 2400 604800 1800',
    },
  ],
  'google.com:CAA': [
    {
      name: 'google.com',
      type: TYPES.CAA,
      TTL: 86400,
      data: '0 issue "pki.goog"',
    },
  ],
  'blog.nodejs.org:CNAME': [
    {
      name: 'blog.nodejs.org',
      type: TYPES.CNAME,
      TTL: 300,
      data: 'nodejs.org.',
    },
  ],
  // Include the leading CNAME record alongside MX records, matching
  // cloudflare-dns.com's unflattened answer section.
  'blog.nodejs.org:MX': [
    {
      name: 'blog.nodejs.org',
      type: TYPES.CNAME,
      TTL: 300,
      data: 'nodejs.org.',
    },
    {
      name: 'nodejs.org',
      type: TYPES.MX,
      TTL: 300,
      data: '10 aspmx.l.google.com.',
    },
    {
      name: 'nodejs.org',
      type: TYPES.MX,
      TTL: 300,
      data: '20 alt1.aspmx.l.google.com.',
    },
  ],
  // Include the leading CNAME record so CNAME filtering is exercised for both
  // A (CNAME + A) and AAAA (CNAME only, no AAAA -> ENOTFOUND).
  'www.github.com:A': [
    {
      name: 'www.github.com',
      type: TYPES.CNAME,
      TTL: 3413,
      data: 'github.com.',
    },
    { name: 'github.com', type: TYPES.A, TTL: 12, data: '40.121.125.160' },
  ],
  'www.github.com:AAAA': [
    {
      name: 'www.github.com',
      type: TYPES.CNAME,
      TTL: 857,
      data: 'github.com.',
    },
  ],
  '8.8.8.8.in-addr.arpa:PTR': [
    {
      name: '8.8.8.8.in-addr.arpa',
      type: TYPES.PTR,
      TTL: 81544,
      data: 'dns.google.',
    },
  ],
  '_caldav._tcp.google.com:SRV': [
    {
      name: '_caldav._tcp.google.com',
      type: TYPES.SRV,
      TTL: 86400,
      data: '5 0 80 calendar.google.com',
    },
  ],
  'sip2sip.info:NAPTR': [
    {
      name: 'sip2sip.info',
      type: TYPES.NAPTR,
      TTL: 600,
      data: '5 100 "s" "SIPS+D2T" "" _sips._tcp.sip2sip.info.',
    },
    {
      name: 'sip2sip.info',
      type: TYPES.NAPTR,
      TTL: 300,
      data: '20 100 "s" "SIP+D2U" "" _sip._udp.sip2sip.info.',
    },
  ],
};

export default {
  fetch(request) {
    const url = new URL(request.url);
    if (
      url.origin !== 'https://cloudflare-dns.com' ||
      url.pathname !== '/dns-query'
    ) {
      return new Response('Not Found', { status: 404 });
    }
    if (request.headers.get('Accept') !== 'application/dns-json') {
      return new Response('Bad Request', { status: 400 });
    }

    const name = url.searchParams.get('name');
    const typeName = url.searchParams.get('type');
    const type = TYPES[typeName];
    if (!name || !type) {
      return Response.json({ error: 'Invalid query' }, { status: 400 });
    }

    const response = {
      Status: 0,
      TC: false,
      RD: true,
      RA: true,
      AD: false,
      CD: false,
      Question: [{ name, type }],
    };

    const answer = ANSWERS[`${name}:${typeName}`];
    if (answer) {
      response.Answer = answer;
    } else {
      response.Status = 3;
    }

    return Response.json(response);
  },
};
