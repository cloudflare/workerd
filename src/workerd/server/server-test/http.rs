// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Serving HTTP: workers, their modules, compatibility dates, bindings, subrequests and
//! entrypoints.

use crate::expect;
use crate::harness::TestServer;
use crate::harness::blockquote;
use crate::harness::run_test;
use crate::harness::single_worker;

wd_test_main::tests![
    serve_basic_service_worker,
    cluster_mode_requires_experimental,
    a_short_cluster_key_is_refused,
    duplicate_module_names_are_reported_as_config_errors_legacy_registry,
    use_service_name_as_service_worker_origin,
    serve_basic_modular_worker,
    expect_100_continue_is_answered_when_the_worker_reads_the_body,
    serve_modular_worker_with_imports,
    compatibility_dates_are_required,
    a_default_compatibility_date_applies_only_to_workers_that_omit_one,
    naming_a_flag_the_compatibility_date_already_enables_only_warns,
    value_bindings,
    subrequest_to_default_outbound,
    override_internet_service,
    override_global_outbound,
    connect_to_default_outbound,
    cyclic_bindings,
    named_entrypoints,
    invalid_entrypoint,
];

fn serve_basic_service_worker() {
    run_test(|| {
        let test = TestServer::new(&single_worker(
            r#"(
    compatibilityDate = "2022-08-17",
    serviceWorkerScript =
        `addEventListener("fetch", event => {
        `  event.respondWith(new Response("Hello: " + event.request.url + "\n"));
        `})
  )"#,
        ));

        test.start();

        let mut conn = test.connect("test-addr");

        // Send a request, get a response.
        conn.http_get_200("/", "Hello: http://foo/\n");

        // Send another request on the same connection, different path and host.
        conn.send(&blockquote(
            r"
    GET /baz/qux?corge=grault HTTP/1.1
    Host: bar

  ",
        ));
        conn.recv(&blockquote(
            r"
    HTTP/1.1 200 OK
    Content-Length: 39
    Content-Type: text/plain;charset=UTF-8

    Hello: http://bar/baz/qux?corge=grault
  ",
        ));

        // A request without `Host:` should 400.
        conn.send(&blockquote(
            r"
    GET /baz/qux?corge=grault HTTP/1.1

  ",
        ));
        conn.recv(&blockquote(
            r"
    HTTP/1.1 400 Bad Request
    Content-Length: 11

    Bad Request",
        ));
    });
}

fn cluster_config(key: &str) -> String {
    format!(
        r#"(
    services = [(
      name = "hello",
      worker = (
        compatibilityDate = "2024-01-01",
        modules = [(name = "main.js", esModule = "export default {{}}")]
      )
    )],
    cluster = (bucket = "s3://bucket", address = "127.0.0.1:0", key = "{key}"),
  )"#
    )
}

fn cluster_mode_requires_experimental() {
    run_test(|| {
        let test = TestServer::new(&cluster_config("0123456789abcdef0123456789abcdef"));
        test.expect_errors(&blockquote(
            r"
    Cluster mode is experimental; it requires --experimental.
  ",
        ));
    });
}

fn a_short_cluster_key_is_refused() {
    run_test(|| {
        let test = TestServer::new(&cluster_config("0123456789abcdef"));
        test.server.allow_experimental();
        test.expect_errors(&blockquote(
            r"
    cluster.key must be at least 32 bytes. Fix it in the config, or set WORKERD_CLUSTER_KEY or a file named by WORKERD_CLUSTER_KEY_FILE, which override it.
  ",
        ));
    });
}

fn duplicate_module_names_are_reported_as_config_errors_legacy_registry() {
    run_test(|| {
        let test = TestServer::new(&single_worker(
            r#"(
    compatibilityDate = "2024-10-01",
    modules = [
      ( name = "worker",
        esModule =
          `export default {}
      ),
      ( name = "dup",
        esModule =
          `export default 1
      ),
      ( name = "dup",
        esModule =
          `export default 2
      )
    ]
  )"#,
        ));

        test.expect_errors(&blockquote(
            r#"
    service hello: Uncaught Error: Module "dup" already added to bundle
  "#,
        ));
    });
}

fn use_service_name_as_service_worker_origin() {
    run_test(|| {
        let test = TestServer::new(&single_worker(
            r#"(
    compatibilityDate = "2022-08-17",
    serviceWorkerScript =
        `addEventListener("fetch", event => {
        `  const [message, frame] = new Error("Doh!").stack.split("\n");
        `  event.respondWith(new Response(message + "\n" + frame));
        `})
  )"#,
        ));

        test.start();
        let mut conn = test.connect("test-addr");
        conn.http_get_200(
            "/",
            &blockquote(
                r"
    Error: Doh!
        at hello:2:28",
            ),
        );
    });
}

fn serve_basic_modular_worker() {
    run_test(|| {
        let test = TestServer::new(&single_worker(
            r#"(
    compatibilityDate = "2022-08-17",
    modules = [
      ( name = "main.js",
        esModule =
          `export default {
          `  async fetch(request) {
          `    return new Response("Hello: " + request.url);
          `  }
          `}
      )
    ]
  )"#,
        ));
        test.start();
        let mut conn = test.connect("test-addr");
        conn.http_get_200("/", "Hello: http://foo/");
    });
}

fn expect_100_continue_is_answered_when_the_worker_reads_the_body() {
    run_test(|| {
        let test = TestServer::new(&single_worker(
            r#"(
    compatibilityDate = "2022-08-17",
    modules = [
      ( name = "main.js",
        esModule =
          `export default {
          `  async fetch(request) {
          `    if (new URL(request.url).pathname == "/read") {
          `      return new Response("read: " + await request.text());
          `    }
          `    return new Response("unread");
          `  }
          `}
      )
    ]
  )"#,
        ));
        test.start();

        {
            let mut conn = test.connect("test-addr");
            conn.send(&blockquote(
                r"
      POST /read HTTP/1.1
      Host: foo
      Expect: 100-continue
      Content-Length: 5

    ",
            ));
            conn.recv(&blockquote(
                r"
      HTTP/1.1 100 Continue

    ",
            ));
            conn.send("hello");
            conn.recv_http_200("read: hello");
            // The connection stays in sync for the next request.
            conn.http_get_200("/unread", "unread");
        }

        {
            // A Worker that responds without reading the body gets no 100 Continue. The client
            // never sends the body, so the connection closes after the response.
            let mut conn = test.connect("test-addr");
            conn.send(&blockquote(
                r"
      POST /unread HTTP/1.1
      Host: foo
      Expect: 100-continue
      Content-Length: 5

    ",
            ));
            conn.recv_http_200("unread");
            expect!(conn.is_eof());
        }
    });
}

fn serve_modular_worker_with_imports() {
    run_test(|| {
        let test = TestServer::new(&single_worker(
            r#"(
    compatibilityDate = "2022-08-17",
    modules = [
      ( name = "main.js",
        esModule =
          `import { MESSAGE as FOO } from "foo.js";
          `import BAR from "bar.txt";
          `import BAZ from "baz.bin";
          `import QUX from "qux.json";
          `import CORGE from "corge.js";
          `import SQUARE_WASM from "square.wasm";
          `const SQUARE = new WebAssembly.Instance(SQUARE_WASM, {});
          `export default {
          `  async fetch(request) {
          `    return new Response([
          `        FOO, BAR, new TextDecoder().decode(BAZ), QUX.message, CORGE.message,
          `        "square.wasm says square(5) = " + SQUARE.exports.square(5)]
          `        .join("\n"));
          `  }
          `}
      ),
      ( name = "foo.js",
        esModule =
          `export let MESSAGE = "Hello from foo.js"
      ),
      ( name = "bar.txt",
        text = "Hello from bar.txt"
      ),
      ( name = "baz.bin",
        data = "Hello from baz.bin"
      ),
      ( name = "qux.json",
        json = `{"message": "Hello from qux.json"}
      ),
      ( name = "corge.js",
        commonJsModule =
          `module.exports.message = "Hello from corge.js";
      ),
      ( name = "square.wasm",
        # Exports a function 'square(x)' that returns x^2.
        wasm = 0x"00 61 73 6d 01 00 00 00  01 06 01 60 01 7f 01 7f
                  03 02 01 00 05 03 01 00  02 06 08 01 7f 01 41 80
                  88 04 0b 07 13 02 06 6d  65 6d 6f 72 79 02 00 06
                  73 71 75 61 72 65 00 00  0a 09 01 07 00 20 00 20
                  00 6c 0b"
      )
    ]
  )"#,
        ));

        test.start();
        let mut conn = test.connect("test-addr");
        conn.http_get_200(
            "/",
            "Hello from foo.js\n\
             Hello from bar.txt\n\
             Hello from baz.bin\n\
             Hello from qux.json\n\
             Hello from corge.js\n\
             square.wasm says square(5) = 25",
        );
    });
}

fn compatibility_dates_are_required() {
    run_test(|| {
        let test = TestServer::new(&single_worker(
            r#"(
    serviceWorkerScript =
        `addEventListener("fetch", event => {
        `  event.respondWith(new Response("Hello: " + event.request.url + "\n"));
        `})
  )"#,
        ));

        test.expect_errors(&blockquote(
            r"
    service hello: Worker must specify compatibilityDate.
  ",
        ));
    });
}

fn a_default_compatibility_date_applies_only_to_workers_that_omit_one() {
    run_test(|| {
        let navigator_checker = |compat_properties: &str| {
            single_worker(&format!(
                r#"({compat_properties}
      modules = [
        ( name = "main.js",
          esModule =
              `export default {{
              `  async fetch(request) {{
              `    return new Response(!!self.navigator);
              `  }}
              `}}
        )
      ]
    )"#
            ))
        };

        // global_navigator is enabled on 2022-03-21.
        {
            let test = TestServer::new(&navigator_checker(""));
            test.server.set_default_compatibility_date("2020-01-01");
            test.start();
            let mut conn = test.connect("test-addr");
            conn.http_get_200("/", "false");
        }
        {
            let test = TestServer::new(&navigator_checker(""));
            test.server.set_default_compatibility_date("2022-08-17");
            test.start();
            let mut conn = test.connect("test-addr");
            conn.http_get_200("/", "true");
        }
        {
            let test = TestServer::new(&navigator_checker("compatibilityDate = \"2020-01-01\","));
            test.server.set_default_compatibility_date("2022-08-17");
            test.start();
            let mut conn = test.connect("test-addr");
            conn.http_get_200("/", "false");
        }
    });
}

fn naming_a_flag_the_compatibility_date_already_enables_only_warns() {
    run_test(|| {
        let test = TestServer::new(&single_worker(
            r#"(
    compatibilityDate = "2022-08-17",
    compatibilityFlags = ["global_navigator"],
    modules = [
      ( name = "main.js",
        esModule =
            `export default {
            `  async fetch(request) {
            `    return new Response(!!self.navigator);
            `  }
            `}
      )
    ]
  )"#,
        ));

        test.expect_warnings(
            "service hello: The compatibility flag global_navigator became the default as of \
             2022-03-21 so does not need to be specified anymore.\n",
        );

        // The Worker starts anyway, and the flag is on either way.
        test.start();
        let mut conn = test.connect("test-addr");
        conn.http_get_200("/", "true");
    });
}

fn value_bindings() {
    run_test(|| {
        // BUILD.bazel sets TEST_ENVIRONMENT_VAR for the test.
        let test = TestServer::new(&single_worker(
            r#"(
    compatibilityDate = "2022-08-17",
    # (Must use Service Worker syntax to allow Wasm bindings.)
    serviceWorkerScript =
      `const SQUARE = new WebAssembly.Instance(BAZ, {});
      `async function handle(request) {
      `  let items = [];
      `  items.push(FOO);
      `  items.push(new TextDecoder().decode(BAR));
      `  items.push("wasm says square(5) = " + SQUARE.exports.square(5));
      `  items.push(QUX.message);
      `  items.push(CORGE);
      `  items.push("GRAULT is null? " + (GRAULT === null));
      `  return new Response(items.join("\n"));
      `}
      `addEventListener("fetch", event => {
      `  event.respondWith(handle(event.request));
      `});
      ,
    bindings = [
      ( name = "FOO", text = "Hello from text binding" ),
      ( name = "BAR", data = "Hello from data binding" ),
      ( name = "BAZ",
        # Exports a function 'square(x)' that returns x^2.
        wasmModule = 0x"00 61 73 6d 01 00 00 00  01 06 01 60 01 7f 01 7f
                        03 02 01 00 05 03 01 00  02 06 08 01 7f 01 41 80
                        88 04 0b 07 13 02 06 6d  65 6d 6f 72 79 02 00 06
                        73 71 75 61 72 65 00 00  0a 09 01 07 00 20 00 20
                        00 6c 0b"
      ),
      ( name = "QUX",
        json = `{"message": "Hello from json binding"}
      ),
      ( name = "CORGE", fromEnvironment = "TEST_ENVIRONMENT_VAR" ),
      ( name = "GRAULT", fromEnvironment = "TEST_NONEXISTENT_ENVIRONMENT_VAR" ),
    ]
  )"#,
        ));

        test.start();
        let mut conn = test.connect("test-addr");
        conn.http_get_200(
            "/",
            "Hello from text binding\n\
             Hello from data binding\n\
             wasm says square(5) = 25\n\
             Hello from json binding\n\
             Hello from environment variable\n\
             GRAULT is null? true",
        );
    });
}

fn subrequest_to_default_outbound() {
    run_test(|| {
        let test = TestServer::new(&single_worker(
            r#"(
    compatibilityDate = "2022-08-17",
    modules = [
      ( name = "main.js",
        esModule =
          `export default {
          `  async fetch(request, env) {
          `    let resp = await fetch("http://subhost/foo");
          `    let txt = await resp.text();
          `    return new Response(
          `        "sub X-Foo header: " + resp.headers.get("X-Foo") + "\n" +
          `        "sub body: " + txt);
          `  }
          `}
      )
    ]
  )"#,
        ));

        test.start();
        let mut conn = test.connect("test-addr");
        conn.send_http_get("/");

        let mut subreq = test.receive_internet_subrequest("subhost");
        subreq.recv(&blockquote(
            r"
    GET /foo HTTP/1.1
    Host: subhost

  ",
        ));
        subreq.send(&blockquote(
            r"
    HTTP/1.1 200 OK
    Content-Length: 6
    X-Foo: bar

    corge
  ",
        ));

        conn.recv_http_200(&blockquote(
            r"
    sub X-Foo header: bar
    sub body: corge
  ",
        ));
    });
}

fn override_internet_service() {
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
                `    return fetch(request);
                `  }
                `}
            )
          ]
        )
      ),
      ( name = "internet",
        external = "proxy-host" )
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  )"#,
        );

        test.start();
        let mut conn = test.connect("test-addr");
        conn.send_http_get("/");

        let mut subreq = test.receive_subrequest("proxy-host");
        subreq.recv(&blockquote(
            r"
    GET / HTTP/1.1
    Host: foo

  ",
        ));
        subreq.send(&blockquote(
            r"
    HTTP/1.1 200 OK
    Content-Length: 2
    Content-Type: text/plain;charset=UTF-8

    OK
  ",
        ));

        conn.recv_http_200("OK");
    });
}

fn override_global_outbound() {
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
                `    return fetch(request);
                `  }
                `}
            )
          ],
          globalOutbound = "alternate-outbound"
        )
      ),
      ( name = "alternate-outbound",
        external = "proxy-host" )
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "hello"
      )
    ]
  )"#,
        );

        test.start();
        let mut conn = test.connect("test-addr");
        conn.send_http_get("/");

        let mut subreq = test.receive_subrequest("proxy-host");
        subreq.recv(&blockquote(
            r"
    GET / HTTP/1.1
    Host: foo

  ",
        ));
        subreq.send(&blockquote(
            r"
    HTTP/1.1 200 OK
    Content-Length: 2
    Content-Type: text/plain;charset=UTF-8

    OK
  ",
        ));

        conn.recv_http_200("OK");
    });
}

fn connect_to_default_outbound() {
    run_test(|| {
        let test = TestServer::new(&single_worker(
            r#"(
    compatibilityDate = "2022-08-17",
    compatibilityFlags = ["nodejs_compat"],
    modules = [
      ( name = "main.js",
        esModule =
          `import { connect } from 'cloudflare:sockets';
          `import assert from 'node:assert';
          `
          `export default {
          `  async fetch(request, env) {
          `    let sock = connect("subhost:123");
          `
          `    let writer = sock.writable.getWriter();
          `    await writer.write(new TextEncoder().encode("hello"));
          `    await writer.close();
          `
          `    let reader = sock.readable.getReader();
          `    let chunk = await reader.read();
          `    assert.strictEqual(chunk.done, false);
          `    assert.strictEqual(new TextDecoder().decode(chunk.value), "goodbye");
          `
          `    await sock.close();
          `    return new Response("OK");
          `  }
          `}
      )
    ]
  )"#,
        ));

        test.start();
        let mut conn = test.connect("test-addr");
        conn.send_http_get("/");

        let mut subreq = test.receive_internet_subrequest("subhost:123");
        subreq.recv("hello");
        subreq.send("goodbye");

        conn.recv_http_200("OK");
    });
}

fn cyclic_bindings() {
    run_test(|| {
        let test = TestServer::new(
            r#"(
    services = [
      ( name = "service1",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    if (request.url.endsWith("/done")) {
                `      return new Response("!");
                `    } else {
                `      let resp2 = await env.service2.fetch(request);
                `      let text = await resp2.text();
                `      return new Response("Hello " + text);
                `    }
                `  }
                `}
            )
          ],
          bindings = [(name = "service2", service = "service2")]
        )
      ),
      ( name = "service2",
        worker = (
          compatibilityDate = "2022-08-17",
          modules = [
            ( name = "main.js",
              esModule =
                `export default {
                `  async fetch(request, env) {
                `    let resp2 = await env.service1.fetch("http://foo/done");
                `    let text = await resp2.text();
                `    return new Response("World" + text);
                `  }
                `}
            )
          ],
          bindings = [(name = "service1", service = "service1")]
        )
      ),
    ],
    sockets = [
      ( name = "main",
        address = "test-addr",
        service = "service1"
      )
    ]
  )"#,
        );

        test.start();
        let mut conn = test.connect("test-addr");
        conn.http_get_200("/", "Hello World!");
    });
}

fn named_entrypoints() {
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
                `    return new Response("hello from default entrypoint");
                `  }
                `}
                `export let foo = {
                `  async fetch(request, env) {
                `    return new Response("hello from foo entrypoint");
                `  }
                `}
                `export let bar = {
                `  async fetch(request, env) {
                `    return new Response("hello from bar entrypoint");
                `  }
                `}
                `
                `// Also export some symbols that aren't valid entrypoints, but we should still
                `// be allowed to point sockets at them. (Sending any actual requests to them
                `// will still fail.)
                `export let invalidObj = {};  // no handlers
                `export let invalidArray = [1, 2];
                `export let invalidMap = new Map();
            )
          ]
        )
      ),
    ],
    sockets = [
      ( name = "main", address = "test-addr", service = "hello" ),
      ( name = "alt1", address = "foo-addr", service = (name = "hello", entrypoint = "foo")),
      ( name = "alt2", address = "bar-addr", service = (name = "hello", entrypoint = "bar")),

      ( name = "invalid1", address = "invalid1-addr",
        service = (name = "hello", entrypoint = "invalidObj")),
      ( name = "invalid2", address = "invalid2-addr",
        service = (name = "hello", entrypoint = "invalidArray")),
      ( name = "invalid3", address = "invalid3-addr",
        service = (name = "hello", entrypoint = "invalidMap")),
    ]
  )"#,
        );

        test.start();

        {
            let mut conn = test.connect("test-addr");
            conn.http_get_200("/", "hello from default entrypoint");
        }

        {
            let mut conn = test.connect("foo-addr");
            conn.http_get_200("/", "hello from foo entrypoint");
        }

        {
            let mut conn = test.connect("bar-addr");
            conn.http_get_200("/", "hello from bar entrypoint");
        }
    });
}

fn invalid_entrypoint() {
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
                `    return env.svc.fetch(request);
                `  }
                `}
            )
          ],
          bindings = [(name = "svc", service = (name = "hello", entrypoint = "bar"))],
        )
      ),
    ],
    sockets = [
      ( name = "main", address = "test-addr", service = "hello" ),
      ( name = "alt1", address = "foo-addr", service = (name = "hello", entrypoint = "foo")),
    ]
  )"#,
        );

        test.expect_errors(
            "Worker \"hello\"'s binding \"svc\" refers to service \"hello\" with a named \
             entrypoint \"bar\", but \"hello\" has no such named entrypoint.\n\
             Socket \"alt1\" refers to service \"hello\" with a named entrypoint \"foo\", but \
             \"hello\" has no such named entrypoint.\n",
        );
    });
}
