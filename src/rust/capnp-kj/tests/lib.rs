// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The Rust half of capnp-kj-test: a Rust `TestEcho` server, and Rust clients of any `TestEcho`,
//! which capnp-kj-test.c++ calls.

mod ffi;

use std::cell::Cell;
use std::cell::RefCell;

use capnp::Error;
use capnp::any_pointer;
use capnp::capability::Promise;
use capnp::capability::Rc;
use capnp::capability::Request;
use capnp::private::capability::ClientHook;
use capnp::private::capability::ParamsHook;
use capnp::private::capability::PipelineHook;
use capnp::private::capability::RequestHook;
use capnp::private::capability::ResultsHook;
use cxx::KjError;
use kj_rs::KjOwn;
use kj_rs::KjRc;
use test_capnp::TEST_DETAIL_ID;
use test_capnp::test_echo;

thread_local! {
    static HANG_STARTS: Cell<u32> = const { Cell::new(0) };
    static HANG_DROPS: Cell<u32> = const { Cell::new(0) };
}

/// Counts, when dropped, a `hang()` call that never completed.
struct HangGuard;

impl Drop for HangGuard {
    fn drop(&mut self) {
        HANG_DROPS.with(|drops| drops.set(drops.get() + 1));
    }
}

struct EchoServer {
    prefix: String,
    written: RefCell<Vec<u8>>,
}

impl EchoServer {
    fn new(prefix: String) -> Self {
        Self {
            prefix,
            written: RefCell::new(Vec::new()),
        }
    }
}

impl test_echo::Server for EchoServer {
    // Not an `async fn`: a method returns its future, so it can panic before there is one.
    fn echo(
        self: Rc<Self>,
        params: test_echo::EchoParams,
        mut results: test_echo::EchoResults,
    ) -> impl Future<Output = Result<(), Error>> + 'static {
        let panics_at_once = params
            .get()
            .and_then(|params| Ok(params.get_text()?.to_str()? == "panic at once"))
            .unwrap_or(false);
        assert!(!panics_at_once, "echo panicked before returning its future");
        async move {
            let text = params.get()?.get_text()?.to_str()?;
            assert!(text != "panic", "echo panicked");
            results
                .get()
                .set_text(format!("{}{text}", self.prefix).as_str());
            Ok(())
        }
    }

    #[expect(
        clippy::unused_async_trait_impl,
        reason = "answers at once, as an async method of the generated Server trait"
    )]
    async fn fail(
        self: Rc<Self>,
        params: test_echo::FailParams,
        _results: test_echo::FailResults,
    ) -> Result<(), Error> {
        let description = params.get()?.get_description()?.to_str()?;
        let mut error = Error::failed(description.to_owned());
        error.set_detail(TEST_DETAIL_ID, description.as_bytes().to_vec());
        Err(error)
    }

    async fn forward_fail(
        self: Rc<Self>,
        params: test_echo::ForwardFailParams,
        _results: test_echo::ForwardFailResults,
    ) -> Result<(), Error> {
        let params = params.get()?;
        let mut request = params.get_callee()?.fail_request();
        request.get().set_description(params.get_description()?);
        request.send().promise.await?;
        Ok(())
    }

    #[expect(
        clippy::unused_async_trait_impl,
        reason = "answers at once, as an async method of the generated Server trait"
    )]
    async fn child(
        self: Rc<Self>,
        params: test_echo::ChildParams,
        mut results: test_echo::ChildResults,
    ) -> Result<(), Error> {
        let prefix = params.get()?.get_prefix()?.to_str()?;
        let child: test_echo::Client = capnp_kj::new_client(
            Self::new(format!("{}{prefix}", self.prefix)),
            capnp_kj::Cancellation::RunToCompletion,
        );
        results.get().set_child(child);
        Ok(())
    }

    async fn call_back(
        self: Rc<Self>,
        params: test_echo::CallBackParams,
        mut results: test_echo::CallBackResults,
    ) -> Result<(), Error> {
        let params = params.get()?;
        let callee = params.get_callee()?;
        let mut request = callee.echo_request();
        request.get().set_text(params.get_text()?);
        let response = request.send().promise.await?;
        results.get().set_text(response.get()?.get_text()?);
        Ok(())
    }

    async fn write(self: Rc<Self>, params: test_echo::WriteParams) -> Result<(), Error> {
        let data = params.get()?.get_data()?;
        match data {
            b"fail" => return Err(Error::failed("write failed".to_owned())),
            b"panic" => panic!("write panicked"),
            b"fail later" => {
                yield_once().await;
                return Err(Error::failed("write failed later".to_owned()));
            }
            b"panic later" => {
                yield_once().await;
                panic!("write panicked later");
            }
            b"hang" => {
                // Counted as a `hang()` call, so that a test can stream calls behind one that
                // never completes.
                HANG_STARTS.with(|starts| starts.set(starts.get() + 1));
                let _guard = HangGuard;
                futures::future::pending::<()>().await;
            }
            _ => {}
        }
        self.written.borrow_mut().extend_from_slice(data);
        Ok(())
    }

    #[expect(
        clippy::unused_async_trait_impl,
        reason = "answers at once, as an async method of the generated Server trait"
    )]
    async fn written(
        self: Rc<Self>,
        _params: test_echo::WrittenParams,
        mut results: test_echo::WrittenResults,
    ) -> Result<(), Error> {
        results.get().set_data(&self.written.borrow());
        Ok(())
    }

    #[expect(
        clippy::unused_async_trait_impl,
        reason = "answers at once, as an async method of the generated Server trait"
    )]
    async fn bounce(
        self: Rc<Self>,
        params: test_echo::BounceParams,
        mut results: test_echo::BounceResults,
    ) -> Result<(), Error> {
        results.get().set_data(params.get()?.get_data()?);
        Ok(())
    }

    #[expect(
        clippy::unused_async_trait_impl,
        reason = "answers at once, as an async method of the generated Server trait"
    )]
    async fn noop(
        self: Rc<Self>,
        _params: test_echo::NoopParams,
        _results: test_echo::NoopResults,
    ) -> Result<(), Error> {
        Ok(())
    }

    async fn hang(
        self: Rc<Self>,
        _params: test_echo::HangParams,
        _results: test_echo::HangResults,
    ) -> Result<(), Error> {
        HANG_STARTS.with(|starts| starts.set(starts.get() + 1));
        let _guard = HangGuard;
        futures::future::pending::<()>().await;
        Ok(())
    }
}

fn echo_client_into_kj<S: test_echo::Server + 'static>(
    server: S,
    cancellation: capnp_kj::Cancellation,
) -> KjRc<capnp_kj::ClientHook> {
    let client: test_echo::Client = capnp_kj::new_client(server, cancellation);
    capnp_kj::client_into_kj(client)
}

fn new_echo_server(prefix: &str) -> KjRc<capnp_kj::ClientHook> {
    echo_client_into_kj(
        EchoServer::new(prefix.to_owned()),
        capnp_kj::Cancellation::RunToCompletion,
    )
}

fn new_cancelable_echo_server(prefix: &str) -> KjRc<capnp_kj::ClientHook> {
    echo_client_into_kj(
        EchoServer::new(prefix.to_owned()),
        capnp_kj::Cancellation::Allow,
    )
}

/// An `EchoServer` for C++ to own and serve, whose calls may be canceled if `cancelable`.
fn new_echo_capability_server(prefix: &str, cancelable: bool) -> KjOwn<capnp_kj::CapabilityServer> {
    let cancellation = if cancelable {
        capnp_kj::Cancellation::Allow
    } else {
        capnp_kj::Cancellation::RunToCompletion
    };
    capnp_kj::new_server::<test_echo::Client, _>(EchoServer::new(prefix.to_owned()), cancellation)
}

const ECHO_METHOD_ID: u16 = 0;
const CHILD_METHOD_ID: u16 = 2;
const HANG_METHOD_ID: u16 = 6;

/// Like `new_echo_server`, with cancellation decided per method: `hang()` may be canceled if
/// `cancel_hang` is set, and is the only method that may be.
fn new_per_method_echo_server(prefix: &str, cancel_hang: bool) -> KjRc<capnp_kj::ClientHook> {
    use capnp::traits::HasTypeId;
    let cancellation = if cancel_hang {
        capnp_kj::Cancellation::PerMethod(|interface_id, method_id| {
            interface_id == test_echo::Client::TYPE_ID && method_id == HANG_METHOD_ID
        })
    } else {
        capnp_kj::Cancellation::PerMethod(|interface_id, method_id| {
            interface_id != test_echo::Client::TYPE_ID || method_id != HANG_METHOD_ID
        })
    };
    echo_client_into_kj(EchoServer::new(prefix.to_owned()), cancellation)
}

/// Like `new_echo_server`, but its `Cancellation` panics when asked about any method.
fn new_panicking_cancellation_echo_server(prefix: &str) -> KjRc<capnp_kj::ClientHook> {
    echo_client_into_kj(
        EchoServer::new(prefix.to_owned()),
        capnp_kj::Cancellation::PerMethod(|_, _| panic!("the Cancellation panicked")),
    )
}

thread_local! {
    /// The results `ResultsKeeper` kept, so the test can drop them after the call ends and check
    /// that they neither keep the call context alive nor write into it.
    static KEPT_RESULTS: RefCell<Vec<Box<dyn std::any::Any>>> = const { RefCell::new(Vec::new()) };
}

/// A server whose methods write and keep their results, which outlive the call: `noop()` at once,
/// `echo()` once it has waited, so that the call completes after its dispatch, `fail()` before it
/// waits and then panics, and `hang()` before it waits forever, to be canceled.
struct ResultsKeeper;

impl test_echo::Server for ResultsKeeper {
    #[expect(
        clippy::unused_async_trait_impl,
        reason = "answers at once, as an async method of the generated Server trait"
    )]
    async fn noop(
        self: Rc<Self>,
        _params: test_echo::NoopParams,
        mut results: test_echo::NoopResults,
    ) -> Result<(), Error> {
        results.get();
        KEPT_RESULTS.with_borrow_mut(|kept| kept.push(Box::new(results)));
        Ok(())
    }

    async fn echo(
        self: Rc<Self>,
        _params: test_echo::EchoParams,
        mut results: test_echo::EchoResults,
    ) -> Result<(), Error> {
        yield_once().await;
        results.get().set_text("kept");
        KEPT_RESULTS.with_borrow_mut(|kept| kept.push(Box::new(results)));
        Ok(())
    }

    async fn fail(
        self: Rc<Self>,
        _params: test_echo::FailParams,
        mut results: test_echo::FailResults,
    ) -> Result<(), Error> {
        results.get();
        KEPT_RESULTS.with_borrow_mut(|kept| kept.push(Box::new(results)));
        yield_once().await;
        panic!("the results keeper panicked");
    }

    async fn hang(
        self: Rc<Self>,
        _params: test_echo::HangParams,
        mut results: test_echo::HangResults,
    ) -> Result<(), Error> {
        results.get();
        KEPT_RESULTS.with_borrow_mut(|kept| kept.push(Box::new(results)));
        futures::future::pending::<()>().await;
        Ok(())
    }
}

fn drop_kept_results() {
    drop(KEPT_RESULTS.take());
}

/// A server whose methods write partial results and then fail or panic, either during the first
/// poll (`echo`, `noop`) or after waiting (`child`, `fail`).
struct PartialResultsServer;

impl test_echo::Server for PartialResultsServer {
    #[expect(
        clippy::unused_async_trait_impl,
        reason = "answers at once, as an async method of the generated Server trait"
    )]
    async fn echo(
        self: Rc<Self>,
        _params: test_echo::EchoParams,
        mut results: test_echo::EchoResults,
    ) -> Result<(), Error> {
        results.get().set_text("partial");
        Err(Error::failed("failed after writing".to_owned()))
    }

    async fn child(
        self: Rc<Self>,
        _params: test_echo::ChildParams,
        mut results: test_echo::ChildResults,
    ) -> Result<(), Error> {
        results.get();
        yield_once().await;
        Err(Error::failed("failed after waiting".to_owned()))
    }

    async fn noop(
        self: Rc<Self>,
        _params: test_echo::NoopParams,
        mut results: test_echo::NoopResults,
    ) -> Result<(), Error> {
        results.get();
        panic!("panicked after writing");
    }

    async fn fail(
        self: Rc<Self>,
        _params: test_echo::FailParams,
        mut results: test_echo::FailResults,
    ) -> Result<(), Error> {
        results.get();
        yield_once().await;
        panic!("panicked after waiting");
    }
}

fn new_partial_results_server() -> KjRc<capnp_kj::ClientHook> {
    echo_client_into_kj(
        PartialResultsServer,
        capnp_kj::Cancellation::RunToCompletion,
    )
}

/// A `ResultsKeeper` whose `hang()` calls, and only those, may be canceled.
fn new_results_keeping_server() -> KjRc<capnp_kj::ClientHook> {
    use capnp::traits::HasTypeId;
    echo_client_into_kj(
        ResultsKeeper,
        capnp_kj::Cancellation::PerMethod(|interface_id, method_id| {
            interface_id == test_echo::Client::TYPE_ID && method_id == HANG_METHOD_ID
        }),
    )
}

/// A server whose `callBack()` streams to `callee`, which is meant to be the server itself, so
/// that dropping an in-flight cancelable `-> stream` call drops the server's own `write()` future
/// synchronously inside `callBack()`'s poll and breaks the capability for queued calls.
#[derive(Default)]
struct SelfStreamer {
    written: RefCell<Vec<u8>>,
    /// Signaled when a `write(b"hang")` call starts.
    hang_started: RefCell<Option<futures::channel::oneshot::Sender<()>>>,
    /// Set while `callBack()` drops a call.
    dropping: Cell<bool>,
    /// Whether the hanging `write()` future was dropped while `callBack()` dropped its call.
    hang_dropped_while_dropping: Cell<bool>,
}

impl test_echo::Server for SelfStreamer {
    /// Streams `"hang"` then `"two"` to `callee.write()`, and once the first call has started and
    /// the second is queued behind it, drops the first. Dropping the in-flight cancelable
    /// `-> stream` call drops the server's hanging future synchronously inside this method's poll
    /// and breaks the capability with `Disconnected` instead of dispatching the queued call.
    async fn call_back(
        self: Rc<Self>,
        params: test_echo::CallBackParams,
        mut results: test_echo::CallBackResults,
    ) -> Result<(), Error> {
        let callee = params.get()?.get_callee()?;
        let (started, hang_started) = futures::channel::oneshot::channel();
        self.hang_started.replace(Some(started));
        let mut first = callee.write_request();
        first.get().set_data(b"hang");
        let first = first.send();
        let mut second = callee.write_request();
        second.get().set_data(b"two");
        let second = second.send();
        hang_started
            .await
            .map_err(|_| Error::failed("the first write() never started".to_owned()))?;
        // KJ queues the second call behind the first in a turn of its event loop that may come
        // after this wakes. A call to another local capability, sent now, is queued after it.
        let other: test_echo::Client = capnp_kj::new_client(
            EchoServer::new(String::new()),
            capnp_kj::Cancellation::RunToCompletion,
        );
        other.noop_request().send().promise.await?;
        self.dropping.set(true);
        drop(first);
        self.dropping.set(false);
        let second_disconnected = matches!(
            second.await,
            Err(err) if err.kind == capnp::ErrorKind::Disconnected
        );
        let written_disconnected = matches!(
            callee.written_request().send().promise.await,
            Err(err) if err.kind == capnp::ErrorKind::Disconnected
        );
        let written = String::from_utf8_lossy(&self.written.borrow()).into_owned();
        let text = format!(
            "dropped while dropping: {}, second disconnected: {}, written disconnected: {}, written: {written}",
            self.hang_dropped_while_dropping.get(),
            second_disconnected,
            written_disconnected,
        );
        results.get().set_text(text.as_str());
        Ok(())
    }

    async fn write(self: Rc<Self>, params: test_echo::WriteParams) -> Result<(), Error> {
        let data = params.get()?.get_data()?;
        if data == b"hang" {
            struct DropRecorder(Rc<SelfStreamer>);
            impl Drop for DropRecorder {
                fn drop(&mut self) {
                    if self.0.dropping.get() {
                        self.0.hang_dropped_while_dropping.set(true);
                    }
                }
            }
            let _drop_recorder = DropRecorder(Rc::clone(&self));
            if let Some(started) = self.hang_started.take() {
                // The receiver waits for this; it can't be gone.
                let _ = started.send(());
            }
            futures::future::pending::<()>().await;
        }
        self.written.borrow_mut().extend_from_slice(data);
        Ok(())
    }

    #[expect(
        clippy::unused_async_trait_impl,
        reason = "answers at once, as an async method of the generated Server trait"
    )]
    async fn written(
        self: Rc<Self>,
        _params: test_echo::WrittenParams,
        mut results: test_echo::WrittenResults,
    ) -> Result<(), Error> {
        results.get().set_data(&self.written.borrow());
        Ok(())
    }
}

fn new_self_streaming_server() -> KjRc<capnp_kj::ClientHook> {
    // Canceling the hanging `write()` call drops it, rather than leaving it to hang forever.
    echo_client_into_kj(SelfStreamer::default(), capnp_kj::Cancellation::Allow)
}

fn hang_starts() -> u32 {
    HANG_STARTS.with(Cell::get)
}

fn hang_drops() -> u32 {
    HANG_DROPS.with(Cell::get)
}

async fn rust_echo(echo: KjRc<capnp_kj::ClientHook>, text: String) -> Result<String, KjError> {
    let echo: test_echo::Client = capnp_kj::client_from_kj(echo);
    async move {
        let mut request = echo.echo_request();
        request.get().set_text(text.as_str());
        let response = request.send().promise.await?;
        Ok(response.get()?.get_text()?.to_string()?)
    }
    .await
    .map_err(capnp_kj::to_kj)
}

/// Calls `echo.child(prefix).echo(text)` without waiting for `child()` to return.
async fn rust_child_echo(
    echo: KjRc<capnp_kj::ClientHook>,
    prefix: String,
    text: String,
) -> Result<String, KjError> {
    let echo: test_echo::Client = capnp_kj::client_from_kj(echo);
    async move {
        let mut child_request = echo.child_request();
        child_request.get().set_prefix(prefix.as_str());
        let child = child_request.send().pipeline.get_child();
        let mut request = child.echo_request();
        request.get().set_text(text.as_str());
        let response = request.send().promise.await?;
        Ok(response.get()?.get_text()?.to_string()?)
    }
    .await
    .map_err(capnp_kj::to_kj)
}

/// Calls `echo.child()`, and once it completes, calls `echo()` on the capability pipelined
/// from the first pointer field of the struct at the child's place in the results. There is a
/// capability there, not a struct, so the path leads nowhere. Returns the second call's error.
async fn rust_pipeline_through_cap(echo: KjRc<capnp_kj::ClientHook>) -> Result<String, KjError> {
    use capnp::traits::HasTypeId;
    let echo: test_echo::Client = capnp_kj::client_from_kj(echo);
    async move {
        let mut request = echo
            .client
            .new_call::<test_echo::child_params::Owned, any_pointer::Owned>(
                test_echo::Client::TYPE_ID,
                CHILD_METHOD_ID,
                None,
            );
        request.get().set_prefix("child:");
        let remote = request.send();
        remote.promise.await?;
        let hook = remote
            .pipeline
            .get_pointer_field(0)
            .get_pointer_field(0)
            .as_cap();
        let nowhere: test_echo::Client = capnp::capability::FromClientHook::new(hook);
        let mut request = nowhere.echo_request();
        request.get().set_text("hello");
        match request.send().promise.await {
            Ok(_) => Err(Error::failed(
                "a call to a capability pipelined from nowhere succeeded".to_owned(),
            )),
            Err(error) => Ok(error.extra().to_owned()),
        }
    }
    .await
    .map_err(capnp_kj::to_kj)
}

/// Takes `echo`, a promise that C++ resolves to a `TestEcho`, and waits for it to resolve, then
/// calls `child(prefix).echo(text)` on what it resolved to, pipelining on `child()`. Fails unless
/// `echo` was unresolved, and resolved once it said so.
async fn rust_resolve_echo(
    echo: KjRc<capnp_kj::ClientHook>,
    prefix: String,
    text: String,
) -> Result<String, KjError> {
    let echo: test_echo::Client = capnp_kj::client_from_kj(echo);
    async move {
        if echo.client.hook.get_resolved().is_some() {
            return Err(Error::failed("the promise was already resolved".to_owned()));
        }
        echo.client.when_resolved().await?;
        let Some(resolved) = echo.client.hook.get_resolved() else {
            return Err(Error::failed(
                "the promise had no resolution once resolved".to_owned(),
            ));
        };
        let resolved: test_echo::Client = capnp::capability::FromClientHook::new(resolved);
        let mut child_request = resolved.child_request();
        child_request.get().set_prefix(prefix.as_str());
        let child = child_request.send().pipeline.get_child();
        let mut request = child.echo_request();
        request.get().set_text(text.as_str());
        let response = request.send().promise.await?;
        Ok(response.get()?.get_text()?.to_string()?)
    }
    .await
    .map_err(capnp_kj::to_kj)
}

async fn rust_when_more_resolved(
    echo: KjRc<capnp_kj::ClientHook>,
    prefix: String,
    text: String,
) -> Result<String, KjError> {
    let echo: test_echo::Client = capnp_kj::client_from_kj(echo);
    async move {
        let Some(more) = echo.client.hook.when_more_resolved() else {
            return Err(Error::failed("the promise was already settled".to_owned()));
        };
        let resolved = more.await?;
        if resolved.when_more_resolved().is_some() {
            return Err(Error::failed(
                "the resolved hook still had more resolution".to_owned(),
            ));
        }
        let resolved: test_echo::Client = capnp::capability::FromClientHook::new(resolved);
        let mut child_request = resolved.child_request();
        child_request.get().set_prefix(prefix.as_str());
        let child = child_request.send().pipeline.get_child();
        let mut request = child.echo_request();
        request.get().set_text(text.as_str());
        let response = request.send().promise.await?;
        Ok(response.get()?.get_text()?.to_string()?)
    }
    .await
    .map_err(capnp_kj::to_kj)
}

async fn rust_when_resolved(echo: KjRc<capnp_kj::ClientHook>) -> Result<(), KjError> {
    let echo: test_echo::Client = capnp_kj::client_from_kj(echo);
    echo.client.when_resolved().await.map_err(capnp_kj::to_kj)
}

/// Calls `echo.noop()`, and reads its results.
async fn rust_noop(echo: KjRc<capnp_kj::ClientHook>) -> Result<(), KjError> {
    let echo: test_echo::Client = capnp_kj::client_from_kj(echo);
    async move {
        let response = echo.noop_request().send().promise.await?;
        response.get()?;
        Ok(())
    }
    .await
    .map_err(capnp_kj::to_kj)
}

async fn rust_tail_echo(
    echo: KjRc<capnp_kj::ClientHook>,
    callee: KjRc<capnp_kj::ClientHook>,
    text: String,
) -> Result<String, KjError> {
    let echo: test_echo::Client = capnp_kj::client_from_kj(echo);
    let callee: test_echo::Client = capnp_kj::client_from_kj(callee);
    async move {
        let mut request = echo.tail_echo_request();
        request.get().set_callee(callee);
        request.get().set_text(text.as_str());
        let response = request.send().promise.await?;
        Ok(response.get()?.get_text()?.to_string()?)
    }
    .await
    .map_err(capnp_kj::to_kj)
}

async fn rust_call_back(
    echo: KjRc<capnp_kj::ClientHook>,
    callee: KjRc<capnp_kj::ClientHook>,
    text: String,
) -> Result<String, KjError> {
    let echo: test_echo::Client = capnp_kj::client_from_kj(echo);
    let callee: test_echo::Client = capnp_kj::client_from_kj(callee);
    async move {
        let mut request = echo.call_back_request();
        request.get().set_callee(callee);
        request.get().set_text(text.as_str());
        let response = request.send().promise.await?;
        Ok(response.get()?.get_text()?.to_string()?)
    }
    .await
    .map_err(capnp_kj::to_kj)
}

/// Returns pending once, waking its waker, then completes.
async fn yield_once() {
    let mut yielded = false;
    std::future::poll_fn(|cx| {
        if yielded {
            std::task::Poll::Ready(())
        } else {
            yielded = true;
            cx.waker().wake_by_ref();
            std::task::Poll::Pending
        }
    })
    .await;
}

/// Streams `chunks` to `echo.write()`, then returns `echo.written()`.
async fn rust_write(
    echo: KjRc<capnp_kj::ClientHook>,
    chunks: Vec<String>,
) -> Result<String, KjError> {
    let echo: test_echo::Client = capnp_kj::client_from_kj(echo);
    async move {
        for chunk in chunks {
            let mut request = echo.write_request();
            request.get().set_data(chunk.as_bytes());
            request.send().await?;
        }
        let response = echo.written_request().send().promise.await?;
        let data = response.get()?.get_data()?;
        Ok(String::from_utf8_lossy(data).into_owned())
    }
    .await
    .map_err(capnp_kj::to_kj)
}

/// Streams `"one,"` then `"two"` to `echo.write()`, awaiting the two calls in the opposite order,
/// then returns `echo.written()`.
async fn rust_write_awaited_in_reverse(
    echo: KjRc<capnp_kj::ClientHook>,
) -> Result<String, KjError> {
    let echo: test_echo::Client = capnp_kj::client_from_kj(echo);
    async move {
        let mut first = echo.write_request();
        first.get().set_data(b"one,");
        let first = first.send();
        let mut second = echo.write_request();
        second.get().set_data(b"two");
        let second = second.send();
        second.await?;
        first.await?;
        let response = echo.written_request().send().promise.await?;
        let data = response.get()?.get_data()?;
        Ok(String::from_utf8_lossy(data).into_owned())
    }
    .await
    .map_err(capnp_kj::to_kj)
}

async fn rust_fail(echo: KjRc<capnp_kj::ClientHook>, description: String) -> Result<(), KjError> {
    let echo: test_echo::Client = capnp_kj::client_from_kj(echo);
    async move {
        let mut request = echo.fail_request();
        request.get().set_description(description.as_str());
        request.send().promise.await?;
        Ok(())
    }
    .await
    .map_err(capnp_kj::to_kj)
}

/// A `ClientHook` that capnp-kj didn't create, as a client from `capnp_rpc::new_client` is.
struct ForeignHook;

impl ClientHook for ForeignHook {
    fn add_ref(&self) -> Box<dyn ClientHook> {
        Box::new(Self)
    }

    fn new_call(
        &self,
        _interface_id: u64,
        _method_id: u16,
        _size_hint: Option<capnp::MessageSize>,
    ) -> Request<any_pointer::Owned, any_pointer::Owned> {
        unreachable!("capnp-kj never calls a foreign hook")
    }

    fn call(
        &self,
        _interface_id: u64,
        _method_id: u16,
        _params: Box<dyn ParamsHook>,
        _results: Box<dyn ResultsHook>,
    ) -> Promise<(), Error> {
        unreachable!("capnp-kj never calls a foreign hook")
    }

    fn get_brand(&self) -> usize {
        0
    }

    fn get_ptr(&self) -> usize {
        std::ptr::from_ref(self).addr()
    }

    fn get_resolved(&self) -> Option<Box<dyn ClientHook>> {
        None
    }

    fn when_more_resolved(&self) -> Option<Promise<Box<dyn ClientHook>, Error>> {
        None
    }

    fn when_resolved(&self) -> Promise<(), Error> {
        Promise::ok(())
    }
}

/// Calls `echo.callBack()` with a callee whose hook capnp-kj didn't create.
async fn rust_call_back_foreign(echo: KjRc<capnp_kj::ClientHook>) -> Result<String, KjError> {
    let echo: test_echo::Client = capnp_kj::client_from_kj(echo);
    let callee: test_echo::Client = capnp::capability::FromClientHook::new(Box::new(ForeignHook));
    async move {
        let mut request = echo.call_back_request();
        request.get().set_callee(callee);
        request.get().set_text("hello");
        let response = request.send().promise.await?;
        Ok(response.get()?.get_text()?.to_string()?)
    }
    .await
    .map_err(capnp_kj::to_kj)
}

async fn rust_hang_cancelable(echo: KjRc<capnp_kj::ClientHook>) -> Result<(), KjError> {
    let echo: test_echo::Client = capnp_kj::client_from_kj(echo);
    echo.hang_cancelable_request()
        .send()
        .promise
        .await
        .map(drop)
        .map_err(capnp_kj::to_kj)
}

async fn rust_hang(echo: KjRc<capnp_kj::ClientHook>) -> Result<(), KjError> {
    let echo: test_echo::Client = capnp_kj::client_from_kj(echo);
    echo.hang_request()
        .send()
        .promise
        .await
        .map(drop)
        .map_err(capnp_kj::to_kj)
}

/// Calls `echo.bounce()` with `data` and returns the echoed bytes.
async fn rust_bounce(echo: KjRc<capnp_kj::ClientHook>, data: Vec<u8>) -> Result<Vec<u8>, KjError> {
    let echo: test_echo::Client = capnp_kj::client_from_kj(echo);
    async move {
        let mut request = echo.bounce_request();
        request.get().set_data(&data);
        let response = request.send().promise.await?;
        Ok(response.get()?.get_data()?.to_vec())
    }
    .await
    .map_err(capnp_kj::to_kj)
}

/// A local `ParamsHook` backed by a `capnp::message::Builder`, for testing `ClientHook::call()`.
struct LocalParams {
    message: capnp::message::Builder<capnp::message::HeapAllocator>,
}

impl ParamsHook for LocalParams {
    fn get(&self) -> capnp::Result<any_pointer::Reader<'_>> {
        self.message.get_root_as_reader()
    }
}

/// A local `ResultsHook` that captures `TestEcho.echo`'s text result on drop, for testing
/// `ClientHook::call()`.
struct LocalEchoResults {
    message: capnp::message::Builder<capnp::message::HeapAllocator>,
    output: Rc<RefCell<Option<capnp::Result<String>>>>,
}

impl Drop for LocalEchoResults {
    fn drop(&mut self) {
        let extracted = self
            .message
            .get_root_as_reader::<test_echo::echo_results::Reader<'_>>()
            .and_then(|r| Ok(r.get_text()?.to_string()?));
        *self.output.borrow_mut() = Some(extracted);
    }
}

impl ResultsHook for LocalEchoResults {
    fn get(&mut self) -> capnp::Result<any_pointer::Builder<'_>> {
        self.message.get_root()
    }

    fn set_pipeline(&mut self) -> capnp::Result<()> {
        Err(Error::unimplemented("not used".to_owned()))
    }

    fn allow_cancellation(&self) {}

    fn tail_call(self: Box<Self>, _request: Box<dyn RequestHook>) -> Promise<(), Error> {
        Promise::err(Error::unimplemented("not used".to_owned()))
    }

    fn direct_tail_call(
        self: Box<Self>,
        _request: Box<dyn RequestHook>,
    ) -> (Promise<(), Error>, Box<dyn PipelineHook>) {
        unreachable!("not used")
    }
}

/// Calls `echo.echo()` directly through `ClientHook::call()`.
async fn rust_direct_call_echo(
    echo: KjRc<capnp_kj::ClientHook>,
    text: String,
) -> Result<String, KjError> {
    use capnp::traits::HasTypeId;
    let echo: test_echo::Client = capnp_kj::client_from_kj(echo);
    async move {
        let mut params_msg = capnp::message::Builder::new_default();
        params_msg
            .init_root::<test_echo::echo_params::Builder<'_>>()
            .set_text(text.as_str());
        let output = Rc::new(RefCell::new(None));
        let results = LocalEchoResults {
            message: capnp::message::Builder::new_default(),
            output: Rc::clone(&output),
        };
        echo.client
            .hook
            .call(
                test_echo::Client::TYPE_ID,
                ECHO_METHOD_ID,
                Box::new(LocalParams {
                    message: params_msg,
                }),
                Box::new(results),
            )
            .await?;
        output
            .take()
            .ok_or_else(|| Error::failed("LocalEchoResults was not dropped".to_owned()))?
    }
    .await
    .map_err(capnp_kj::to_kj)
}

/// Calls `echo.bounce()` `count` times in a row with `size` bytes, for benchmarks. Looping here
/// keeps the cost of entering Rust from C++ out of the per-call figure.
async fn rust_bounce_n(
    echo: KjRc<capnp_kj::ClientHook>,
    size: usize,
    count: u32,
) -> Result<(), KjError> {
    let echo: test_echo::Client = capnp_kj::client_from_kj(echo);
    let data = vec![0x5a_u8; size];
    async move {
        for _ in 0..count {
            let mut request = echo.bounce_request();
            request.get().set_data(&data);
            let response = request.send().promise.await?;
            if response.get()?.get_data()?.len() != size {
                return Err(Error::failed("bounce() returned the wrong size".to_owned()));
            }
        }
        Ok(())
    }
    .await
    .map_err(capnp_kj::to_kj)
}
