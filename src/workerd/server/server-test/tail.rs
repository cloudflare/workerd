// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Tail workers: the outcomes the server reports to them.

use crate::harness::TestServer;
use crate::harness::run_test;

wd_test_main::tests![a_request_whose_client_disconnected_is_canceled];

/// A worker whose tail worker fetches `http://tail/<event>/<outcome>` for its requests to `/` and
/// `/hang`, its actor's alarm and its connections. The requests that set the alarm and open the
/// connection are left out, so that the order of the tail worker's fetches is known.
const CONFIG: &str = r#"(
    services = [
      (name = "main", worker = (
        compatibilityDate = "2026-01-01",
        modules = [(name = "main.js", esModule =
          `import { DurableObject } from "cloudflare:workers";
          `export class Actor extends DurableObject {
          `  async fetch() {
          `    await this.ctx.storage.setAlarm(1);
          `    return new Response("alarm set");
          `  }
          `  alarm() {}
          `}
          `export default {
          `  async fetch(request, env) {
          `    switch (new URL(request.url).pathname) {
          `      case "/hang":
          `        await env.GATE.fetch("http://hook/");
          `        return new Response("unreachable");
          `      case "/set-alarm":
          `        return env.NS.getByName("alarm").fetch("http://actor/set-alarm");
          `      case "/open-connection": {
          `        const socket = env.MAIN.connect("example.com:80");
          `        await socket.opened;
          `        await socket.close();
          `        return new Response("connected");
          `      }
          `    }
          `    return new Response("OK");
          `  },
          `  async connect(socket) {
          `    await socket.opened;
          `    await socket.close();
          `  }
          `};
        )],
        bindings = [
          (name = "NS", durableObjectNamespace = "Actor"),
          (name = "GATE", service = "gate"),
          (name = "MAIN", service = "main"),
        ],
        durableObjectNamespaces = [(className = "Actor", uniqueKey = "canceled-request-tail")],
        durableObjectStorage = (inMemory = void),
        tails = ["tail"],
      )),
      (name = "tail", worker = (
        compatibilityDate = "2026-01-01",
        modules = [(name = "main.js", esModule =
          `function eventName(event) {
          `  if (event.request) return new URL(event.request.url).pathname.slice(1) || "root";
          `  return event.scheduledTime ? "alarm" : "connect";
          `}
          `export default {
          `  async tail(traces, env) {
          `    for (const trace of traces) {
          `      const name = eventName(trace.event);
          `      if (!["root", "hang", "alarm", "connect"].includes(name)) continue;
          `      await env.OUT.fetch(`http://tail/${name}/${trace.outcome}`);
          `    }
          `  }
          `};
        )],
        bindings = [(name = "OUT", service = "tail-out")],
      )),
      (name = "gate", external = (address = "hook-addr")),
      (name = "tail-out", external = (address = "tail-addr")),
    ],
    sockets = [(name = "http", address = "test-addr", service = "main")],
  )"#;

/// The tail worker's next fetch is for `path`.
#[track_caller]
fn expect_tail(test: &TestServer, path: &str) {
    let mut tail = test.receive_subrequest("tail-addr");
    tail.recv(&format!("GET {path} HTTP/1.1\nHost: tail\n\n"));
    tail.send("HTTP/1.1 200 OK\nContent-Length: 0\n\n");
}

/// A request whose client disconnects before it completes is canceled. A completed request, alarm
/// and connection are ok: workerd drops the promises of an alarm and a connection that completed,
/// which mustn't count as canceled.
fn a_request_whose_client_disconnected_is_canceled() {
    run_test(|| {
        let test = TestServer::new(CONFIG);
        test.start();

        test.connect("test-addr").http_get_200("/", "OK");
        expect_tail(&test, "/root/ok");

        let mut conn = test.connect("test-addr");
        conn.send_http_get("/hang");
        // Held open, and never answered, until the tail worker has reported the request.
        let mut hook = test.receive_subrequest("hook-addr");
        hook.recv("GET / HTTP/1.1\nHost: hook\n\n");
        drop(conn);
        expect_tail(&test, "/hang/canceled");
        drop(hook);

        test.connect("test-addr")
            .http_get_200("/set-alarm", "alarm set");
        test.wait(1);
        expect_tail(&test, "/alarm/ok");

        test.connect("test-addr")
            .http_get_200("/open-connection", "connected");
        expect_tail(&test, "/connect/ok");
    });
}
