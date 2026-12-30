// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The HTTP options of sockets and external services (proxy style, forwarded proto, CF blob,
//! injected headers), and network and external services.

use crate::harness::TestServer;
use crate::harness::blockquote;
use crate::harness::run_test;

wd_test_main::tests![
    serve_proxy_requests,
    forwarded_proto_header,
    cf_blob_header,
    inject_headers_on_incoming_request_response,
    network_outbound_with_allow_deny,
    external_server,
    external_server_reuses_its_connection,
    external_server_proxy_style,
    external_server_forwarded_proto,
    external_server_inject_headers,
    external_server_cf_blob_header,
];

fn serve_proxy_requests() {
    run_test(|| {
        let test = TestServer::new(
            r#"(
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          serviceWorkerScript =
              `addEventListener("fetch", event => {
              `  event.respondWith(new Response("Hello: " + event.request.url + "\n"));
              `})
        )
      )
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello",
        http = (style = proxy)
      )
    ]
  )"#,
        );

        test.start();

        let mut conn = test.connect("test-addr");

        // Send a proxy-style request. No `Host:` header!
        conn.send(&blockquote(
            r"
    GET http://foo/bar HTTP/1.1

  ",
        ));
        conn.recv(&blockquote(
            r"
    HTTP/1.1 200 OK
    Content-Length: 22
    Content-Type: text/plain;charset=UTF-8

    Hello: http://foo/bar
  ",
        ));
    });
}

fn forwarded_proto_header() {
    run_test(|| {
        let test = TestServer::new(
            r#"(
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          serviceWorkerScript =
              `addEventListener("fetch", event => {
              `  event.respondWith(new Response("Hello: " + event.request.url + "\n"));
              `})
        )
      )
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello",
        http = (forwardedProtoHeader = "Test-Proto")
      )
    ]
  )"#,
        );

        test.start();

        let mut conn = test.connect("test-addr");

        // Send a request with a forwarded proto header.
        conn.send(&blockquote(
            r"
    GET /bar HTTP/1.1
    Host: foo
    tEsT-pRoTo: baz

  ",
        ));
        conn.recv(&blockquote(
            r"
    HTTP/1.1 200 OK
    Content-Length: 21
    Content-Type: text/plain;charset=UTF-8

    Hello: baz://foo/bar
  ",
        ));

        // Send a request without one.
        conn.send(&blockquote(
            r"
    GET /bar HTTP/1.1
    Host: foo

  ",
        ));
        conn.recv(&blockquote(
            r"
    HTTP/1.1 200 OK
    Content-Length: 22
    Content-Type: text/plain;charset=UTF-8

    Hello: http://foo/bar
  ",
        ));
    });
}

fn cf_blob_header() {
    run_test(|| {
        let test = TestServer::new(
            r#"(
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          serviceWorkerScript =
              `addEventListener("fetch", event => {
              `  if (event.request.cf) {
              `    event.respondWith(new Response("cf.foo = " + event.request.cf.foo + "\n"));
              `  } else {
              `    event.respondWith(new Response("cf is null\n"));
              `  }
              `})
        )
      )
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello",
        http = (cfBlobHeader = "CF-Blob")
      )
    ]
  )"#,
        );

        test.start();

        let mut conn = test.connect("test-addr");

        // Send a request with a CF blob.
        conn.send(&blockquote(
            r#"
    GET / HTTP/1.1
    Host: bar
    cF-bLoB: {"foo": "hello"}

  "#,
        ));
        conn.recv(&blockquote(
            r"
    HTTP/1.1 200 OK
    Content-Length: 15
    Content-Type: text/plain;charset=UTF-8

    cf.foo = hello
  ",
        ));

        // Send a request without one
        conn.send(&blockquote(
            r"
    GET / HTTP/1.1
    Host: bar

  ",
        ));
        conn.recv(&blockquote(
            r"
    HTTP/1.1 200 OK
    Content-Length: 11
    Content-Type: text/plain;charset=UTF-8

    cf is null
  ",
        ));
    });
}

fn inject_headers_on_incoming_request_response() {
    run_test(|| {
        let test = TestServer::new(
            r#"(
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          serviceWorkerScript =
              `addEventListener("fetch", event => {
              `  let text = [...event.request.headers]
              `      .map(([k,v]) => { return `${k}: ${v}\n` }).join("");
              `  event.respondWith(new Response(text));
              `})
        )
      )
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello",
        http = (
          injectRequestHeaders = [
            (name = "Foo", value = "oof"),
            (name = "Bar", value = "rab"),
          ],
          injectResponseHeaders = [
            (name = "Baz", value = "zab"),
            (name = "Qux", value = "xuq"),
          ]
        )
      )
    ]
  )"#,
        );

        test.start();

        let mut conn = test.connect("test-addr");

        // Send a request, check headers.
        conn.send(&blockquote(
            r"
    GET / HTTP/1.1
    Host: example.com

  ",
        ));
        conn.recv(&blockquote(
            r"
    HTTP/1.1 200 OK
    Content-Length: 36
    Content-Type: text/plain;charset=UTF-8
    Baz: zab
    Qux: xuq

    bar: rab
    foo: oof
    host: example.com
  ",
        ));
    });
}

fn network_outbound_with_allow_deny() {
    run_test(|| {
        let test = TestServer::new(
            r#"(
    services = [
      (name = "hello", network = (allow = ["10.0.0.0/8", "192.168.0.0/16"],
                                  deny = ["10.1.0.0/16", "192.168.1.0/24"]))
    ],
    sockets = [
      (name = "main", address = "test-addr", service = "hello")
    ]
  )"#,
        );

        test.start();

        let mut conn = test.connect("test-addr");

        conn.send_http_get("/path");

        {
            // The harness answers for every host, so the network's allowed and denied peers aren't
            // checked here.
            let mut subreq = test.receive_subrequest("foo");
            subreq.recv(&blockquote(
                r"
      GET /path HTTP/1.1
      Host: foo

    ",
            ));
            subreq.send_http_200("OK");
        }

        conn.recv_http_200("OK");
    });
}

fn external_server() {
    run_test(|| {
        let test = TestServer::new(
            r#"(
    services = [
      (name = "hello", external = "ext-addr")
    ],
    sockets = [
      (name = "main", address = "test-addr", service = "hello")
    ]
  )"#,
        );

        test.start();

        let mut conn = test.connect("test-addr");

        conn.send_http_get("/path");

        {
            let mut subreq = test.receive_subrequest("ext-addr");
            subreq.recv(&blockquote(
                r"
      GET /path HTTP/1.1
      Host: foo

    ",
            ));
            subreq.send_http_200("OK");
        }

        conn.recv_http_200("OK");
    });
}

fn external_server_reuses_its_connection() {
    run_test(|| {
        let test = TestServer::new(
            r#"(
    services = [
      (name = "hello", external = "ext-addr")
    ],
    sockets = [
      (name = "main", address = "test-addr", service = "hello")
    ]
  )"#,
        );

        test.start();

        let mut conn = test.connect("test-addr");
        conn.send_http_get("/first");

        let mut subreq = test.receive_subrequest("ext-addr");
        subreq.recv(&blockquote(
            r"
    GET /first HTTP/1.1
    Host: foo

  ",
        ));
        subreq.send_http_200("OK");
        conn.recv_http_200("OK");

        // The second request, an event of its own, goes over the connection the first one opened.
        conn.send_http_get("/second");
        subreq.recv(&blockquote(
            r"
    GET /second HTTP/1.1
    Host: foo

  ",
        ));
        subreq.send_http_200("OK2");
        conn.recv_http_200("OK2");
    });
}

fn external_server_proxy_style() {
    run_test(|| {
        let test = TestServer::new(
            r#"(
    services = [
      (name = "hello", external = (address = "ext-addr", http = (style = proxy)))
    ],
    sockets = [
      (name = "main", address = "test-addr", service = "hello")
    ]
  )"#,
        );

        test.start();

        let mut conn = test.connect("test-addr");

        conn.send_http_get("/path");

        {
            let mut subreq = test.receive_subrequest("ext-addr");
            subreq.recv(&blockquote(
                r"
      GET http://foo/path HTTP/1.1
      Host: foo

    ",
            ));
            subreq.send_http_200("OK");
        }

        conn.recv_http_200("OK");
    });
}

fn external_server_forwarded_proto() {
    run_test(|| {
        let test = TestServer::new(
            r#"(
    services = [
      (name = "hello", external = (address = "ext-addr", http = (forwardedProtoHeader = "X-Proto")))
    ],
    sockets = [
      (name = "main", address = "test-addr", service = "hello", http = (style = proxy))
    ]
  )"#,
        );

        test.start();

        let mut conn = test.connect("test-addr");

        conn.send(&blockquote(
            r"
    GET https://foo/path HTTP/1.1

  ",
        ));

        {
            let mut subreq = test.receive_subrequest("ext-addr");
            subreq.recv(&blockquote(
                r"
      GET /path HTTP/1.1
      Host: foo
      X-Proto: https

    ",
            ));
            subreq.send_http_200("OK");
        }

        conn.recv_http_200("OK");
    });
}

fn external_server_inject_headers() {
    run_test(|| {
        let test = TestServer::new(
            r#"(
    services = [
      ( name = "hello",
        external = (
          address = "ext-addr",
          http = (
            injectRequestHeaders = [
              (name = "Foo", value = "oof"),
              (name = "Bar", value = "rab"),
            ],
            injectResponseHeaders = [
              (name = "Baz", value = "zab"),
              (name = "Qux", value = "xuq"),
            ]
          )
        )
      )
    ],
    sockets = [
      (name = "main", address = "test-addr", service = "hello")
    ]
  )"#,
        );

        test.start();

        let mut conn = test.connect("test-addr");

        conn.send_http_get("/path");

        {
            let mut subreq = test.receive_subrequest("ext-addr");
            subreq.recv(&blockquote(
                r"
      GET /path HTTP/1.1
      Host: foo
      Foo: oof
      Bar: rab

    ",
            ));
            subreq.send_http_200("OK");
        }

        conn.recv(&blockquote(
            r"
    HTTP/1.1 200 OK
    Content-Length: 2
    Content-Type: text/plain;charset=UTF-8
    Baz: zab
    Qux: xuq

    OK",
        ));
    });
}

fn external_server_cf_blob_header() {
    run_test(|| {
        let test = TestServer::new(
            r#"(
    services = [
      ( name = "hello",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    return env.ext.fetch("http://ext/path2", {cf: {hello: "world"}});
                `  }
                `}
            )
          ],
          bindings = [(name = "ext", service = "ext")]
        )
      ),
      (name = "ext", external = (address = "ext-addr", http = (cfBlobHeader = "CF-Blob")))
    ],
    sockets = [
      (name = "main", address = "test-addr", service = "hello")
    ]
  )"#,
        );

        test.start();

        let mut conn = test.connect("test-addr");

        conn.send_http_get("/path");

        {
            let mut subreq = test.receive_subrequest("ext-addr");
            subreq.recv(&blockquote(
                r#"
      GET /path2 HTTP/1.1
      Host: ext
      CF-Blob: {"hello":"world"}

    "#,
            ));
            subreq.send_http_200("OK");
        }

        conn.recv(&blockquote(
            r"
    HTTP/1.1 200 OK
    Content-Length: 2
    Content-Type: text/plain;charset=UTF-8

    OK",
        ));
    });
}
