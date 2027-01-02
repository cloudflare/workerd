// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Sidecar UDP servers for dgram-egress-nodejs-test.
// Executed under Node.js and reports each kernel-assigned port on stdout.
const dgram = require('node:dgram');

const host = process.env.SIDECAR_HOSTNAME || '127.0.0.1';

function bindAndReport(socket, address, name) {
  socket.on('error', (err) => {
    console.error(`${name} error:`, err);
  });
  socket.bind(0, address, () => {
    console.log(`${name}=${socket.address().port}`);
  });
}

// Primary IPv4 echo server: echoes every datagram verbatim, including 0-byte packets.
const echoIpv4 = dgram.createSocket('udp4');
echoIpv4.on('message', (msg, rinfo) => {
  echoIpv4.send(msg, rinfo.port, rinfo.address);
});
bindAndReport(echoIpv4, host, 'ECHO_IPV4_PORT');

// Secondary IPv4 echo server: echoes with 's2:' prefix to distinguish peers.
const echoIpv4Two = dgram.createSocket('udp4');
echoIpv4Two.on('message', (msg, rinfo) => {
  echoIpv4Two.send(
    Buffer.concat([Buffer.from('s2:'), msg]),
    rinfo.port,
    rinfo.address
  );
});
bindAndReport(echoIpv4Two, host, 'ECHO_IPV4_2_PORT');

// Tag / source-port server: replies 'PORT:<rinfo.port>' on 'WHOAMI', else 'tag:<msg>'.
const replyTag = dgram.createSocket('udp4');
replyTag.on('message', (msg, rinfo) => {
  if (msg.toString() === 'WHOAMI') {
    replyTag.send(`PORT:${rinfo.port}`, rinfo.port, rinfo.address);
  } else {
    replyTag.send(
      Buffer.concat([Buffer.from('tag:'), msg]),
      rinfo.port,
      rinfo.address
    );
  }
});
bindAndReport(replyTag, host, 'REPLY_TAG_PORT');

// Multi-reply server: sends 3 distinct datagrams per incoming packet.
const multiReply = dgram.createSocket('udp4');
multiReply.on('message', (msg, rinfo) => {
  for (let i = 1; i <= 3; i++) {
    multiReply.send(
      Buffer.concat([Buffer.from(`p${i}:`), msg]),
      rinfo.port,
      rinfo.address
    );
  }
});
bindAndReport(multiReply, host, 'MULTI_REPLY_PORT');

// Blackhole server: receives silently without replying.
const blackhole = dgram.createSocket('udp4');
blackhole.on('message', () => {
  // Intentionally silent.
});
bindAndReport(blackhole, host, 'BLACKHOLE_PORT');

// IPv6 loopback echo server.
const echoIpv6 = dgram.createSocket('udp6');
echoIpv6.on('error', (err) => {
  if (err.code === 'EADDRNOTAVAIL' || err.code === 'EAFNOSUPPORT') {
    console.log('ECHO_IPV6_PORT=0');
  } else {
    console.error('ECHO_IPV6_PORT error:', err);
  }
});
echoIpv6.on('message', (msg, rinfo) => {
  echoIpv6.send(msg, rinfo.port, rinfo.address);
});
echoIpv6.bind(0, '::1', () => {
  console.log(`ECHO_IPV6_PORT=${echoIpv6.address().port}`);
});
