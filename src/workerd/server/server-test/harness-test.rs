// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The event loop as the C++ harness turns it: what arrived once the loop is idle is what a
//! receive sees, and virtual time moves only when nothing else can run.

use std::cell::Cell;
use std::future::Future;
use std::rc::Rc;
use std::task::Poll;

use super::Background;
use super::Loop;
use super::TestServer;
use super::run_test;
use super::single_worker;

wd_test_main::tests![
    a_receive_sees_nothing_until_virtual_time_moves,
    virtual_time_moves_only_once_nothing_else_can_run,
    the_loop_idles_after_a_blocking_wait_only_once_tokio_has_run,
];

/// A worker that answers after a subrequest to itself and then a second of its timer.
fn timed_worker() -> String {
    single_worker(
        r#"(
    compatibilityDate = "2022-08-17",
    modules = [
      ( name = "main.js",
        esModule =
          `export default {
          `  async fetch(request, env) {
          `    if (new URL(request.url).pathname == "/inner") {
          `      return new Response("inner");
          `    }
          `    await (await env.SELF.fetch("http://foo/inner")).text();
          `    await new Promise(resolve => setTimeout(resolve, 1000));
          `    return new Response("done");
          `  }
          `}
      )
    ],
    bindings = [(name = "SELF", service = "hello")]
  )"#,
    )
}

fn a_receive_sees_nothing_until_virtual_time_moves() {
    run_test(|| {
        let test = TestServer::new(&timed_worker());
        test.start();
        let mut conn = test.connect("test-addr");
        conn.send_http_get("/");
        // The loop ran until idle: the subrequest is done, and the timer is all that is left.
        expect!(conn.read_all_available().is_empty());
        test.wait(0);
        expect!(conn.read_all_available().is_empty());
        test.wait(1);
        conn.recv_http_200("done");
    });
}

fn virtual_time_moves_only_once_nothing_else_can_run() {
    run_test(|| {
        let test = TestServer::new(&timed_worker());
        test.start();
        let mut conn = test.connect("test-addr");
        conn.send_http_get("/");
        // Had the wait moved the timer before the subrequest finished, the worker's timer would
        // be set after it, and a second would not be enough.
        test.wait(1);
        conn.recv_http_200("done");
    });
}

fn the_loop_idles_after_a_blocking_wait_only_once_tokio_has_run() {
    run_test(|| {
        let event_loop = Loop::new();
        // A blocking wait that ends with KJ events still queued: those of a future KJ polls, which
        // wakes itself a few times. The event port then gives tokio a single yield, rather than
        // its full pass, the next time KJ's queue empties, unless a wall-clock interval has passed.
        let _background = event_loop
            .runtime
            .borrow_mut()
            .block_on(async { Background::spawn(rewake(5), async {}) })
            .expect("waiting on the event loop");
        let done = Rc::new(Cell::new(false));
        // A tokio task that needs two of tokio's turns, and wakes nothing of KJ's.
        drop(kj_rs_tokio::spawn({
            let done = Rc::clone(&done);
            async move {
                tokio::task::yield_now().await;
                done.set(true);
            }
        }));
        event_loop.run_until_idle();
        expect!(done.get());
    });
}

/// A future that wakes itself `times` times before it finishes.
fn rewake(mut times: u32) -> impl Future<Output = ()> {
    std::future::poll_fn(move |cx| {
        if times == 0 {
            return Poll::Ready(());
        }
        times -= 1;
        cx.waker().wake_by_ref();
        Poll::Pending
    })
}
