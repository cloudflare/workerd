// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! A port of the container (`getTcpPort()`).
//!
//! Each `connect()` is a CONNECT to the sidecar's ingress, which forwards it to the port inside
//! the container's namespace (`X-Dst-Addr`). `tunnel()` pumps the tunnel to and from the
//! Worker's `ByteStream`s.

use std::cell::RefCell;
use std::future::Future;
use std::io;
use std::pin::Pin;
use std::rc::Rc;
use std::task::Context;
use std::task::Poll;

use cxx::KjExceptionType;
use futures::FutureExt;
use futures::channel::oneshot;
use futures::future::Shared;
use kj_hyper::Hangup;
use kj_hyper::io_kj_error;
use kj_rs::KjOwn;
use tokio::io::AsyncRead;
use tokio::io::AsyncWrite;
use tokio::io::AsyncWriteExt;
use tokio::io::ReadBuf;
use tokio::io::ReadHalf;
use tokio::io::WriteHalf;

use super::client::ContainerClient;
use super::client::js_error;
use super::docker::Hijacked;
use super::docker::Upgrade;
use super::exec::Output;
use super::exec::copy_bytes;
use crate::Error;
use crate::Result;
use crate::bridge::ffi;

/// `rpc::Container::Port`. It keeps its client alive.
pub struct Port {
    client: Rc<ContainerClient>,
    port: u16,
}

impl ContainerClient {
    pub async fn tcp_port(&self, port: u16) -> Result<Port> {
        self.queued_turns().await;
        let Some(client) = self.rc() else {
            kj::fail_require!("container client dropped during getTcpPort()");
        };
        Ok(Port { client, port })
    }
}

impl Port {
    /// A tunnel to the port.
    pub async fn connect(&self) -> Result<Hijacked> {
        let Some(ingress) = self.client.ingress_port.get() else {
            return Err(js_error(
                "connect(): Container ingress proxy is not running.",
            ));
        };
        let destination = format!("127.0.0.1:{}", self.port);
        let sidecar = self.client.docker.at(format!("127.0.0.1:{ingress}"));
        match sidecar
            .connect(&destination, &[("X-Dst-Addr", &destination)])
            .await?
        {
            Upgrade::Hijacked(tunnel) => Ok(tunnel),
            Upgrade::Refused { status: 400, .. } => Err(kj::disconnected!(
                "jsg.Error: Container is not listening to port {}",
                self.port
            )),
            Upgrade::Refused {
                status,
                status_text,
                body,
            } => Err(js_error(format_args!(
                "Connecting to container port through proxy-everything failed: [{status}] \
                 {status_text} {body}"
            ))),
        }
    }
}

/// The stream the Worker writes `connection`'s upstream to, and the pump that copies the
/// downstream to `down`.
///
/// The Worker's writes go straight to the connection, and resolve or fail with it. Once the
/// Worker ends the stream, the pump shuts down the connection's write side; once the container
/// ends the downstream, it ends `down`. The pump ends once both have, and fails as soon as either
/// direction fails, or the Worker drops the stream without ending it. Once the pump ends or is
/// dropped, the connection closes, the Worker's writes fail and `whenWriteDisconnected()`
/// resolves, as with the pipe the C++ server pumped from.
pub fn tunnel(
    connection: Hijacked,
    down: Output,
) -> (KjOwn<ffi::AsyncIoStream>, impl Future<Output = Result<()>>) {
    let (read, write) = tokio::io::split(connection);
    let write = Rc::new(RefCell::new(Some(write)));
    let (closing, closed) = oneshot::channel();
    let closed: Hangup = async move {
        let _ = closed.await;
        Ok(())
    }
    .boxed();
    let closed = closed.shared();
    let (ending, ended) = oneshot::channel();
    let upstream = Upstream {
        write: Rc::clone(&write),
        closed: closed.clone(),
        ending: Some(ending),
    };
    let ends = PumpEnds {
        write,
        _closing: closing,
    };
    (
        kj_hyper::into_kj_stream_with(upstream, Some(closed)),
        pump(read, ends, ended, down),
    )
}

/// The connection's write half while the pump runs, which its [`PumpEnds`] takes when it ends.
type SharedWrite = Rc<RefCell<Option<WriteHalf<Hijacked>>>>;

/// The Worker's end of the upstream: the connection's write half, which reads nothing.
struct Upstream {
    write: SharedWrite,
    /// Resolves once the pump ends or is dropped.
    closed: Shared<Hangup>,
    /// Tells the pump the Worker ended the upstream; dropped unsent, that it dropped it.
    ending: Option<oneshot::Sender<()>>,
}

impl Upstream {
    /// `op` on the connection's write half, which fails once the pump has ended.
    fn poll_write_half<T>(
        &mut self,
        cx: &mut Context<'_>,
        op: impl FnOnce(Pin<&mut WriteHalf<Hijacked>>, &mut Context<'_>) -> Poll<io::Result<T>>,
    ) -> Poll<io::Result<T>> {
        // Polled for its wakeup, so that a write in flight fails once the pump ends.
        let closed = Pin::new(&mut self.closed).poll(cx).is_ready();
        let mut write = self.write.borrow_mut();
        match write.as_mut() {
            Some(write) if !closed => op(Pin::new(write), cx),
            _ => Poll::Ready(Err(io::Error::new(
                io::ErrorKind::BrokenPipe,
                "the container tunnel is closed",
            ))),
        }
    }
}

impl AsyncRead for Upstream {
    fn poll_read(
        self: Pin<&mut Self>,
        _: &mut Context<'_>,
        _: &mut ReadBuf<'_>,
    ) -> Poll<io::Result<()>> {
        Poll::Ready(Ok(()))
    }
}

impl AsyncWrite for Upstream {
    fn poll_write(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &[u8],
    ) -> Poll<io::Result<usize>> {
        self.get_mut()
            .poll_write_half(cx, |write, cx| write.poll_write(cx, buf))
    }

    fn poll_flush(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<io::Result<()>> {
        self.get_mut().poll_write_half(cx, AsyncWrite::poll_flush)
    }

    /// Hands the shutdown to the pump: kj drops the stream right after `end()`, which would
    /// cancel a shutdown in flight here.
    fn poll_shutdown(self: Pin<&mut Self>, _: &mut Context<'_>) -> Poll<io::Result<()>> {
        if let Some(ending) = self.get_mut().ending.take() {
            let _ = ending.send(());
        }
        Poll::Ready(Ok(()))
    }
}

/// What the pump holds of the upstream. Dropping it, as the pump ends or is dropped, closes the
/// connection and the [`Upstream`].
struct PumpEnds {
    write: SharedWrite,
    /// Resolves the upstream's `closed` when dropped.
    _closing: oneshot::Sender<()>,
}

impl Drop for PumpEnds {
    fn drop(&mut self) {
        self.write.borrow_mut().take();
    }
}

async fn pump(
    read: ReadHalf<Hijacked>,
    ends: PumpEnds,
    ended: oneshot::Receiver<()>,
    down: Output,
) -> Result<()> {
    let up = async {
        if ended.await.is_err() {
            return Err(kj::disconnected!(
                "the Worker dropped the container tunnel's upstream without ending it"
            ));
        }
        let write = ends.write.borrow_mut().take();
        if let Some(mut write) = write
            && let Err(e) = write.shutdown().await
        {
            // As kj's `shutdownWrite()`, which cannot fail, a failure is only logged, and a
            // container that is gone is no failure.
            let e = io_kj_error(&e);
            if e.exception_type() != KjExceptionType::Disconnected {
                tracing::error!(
                    "shutting down a container tunnel's upstream failed: {}",
                    e.description()
                );
            }
        }
        Ok::<_, Error>(())
    };
    let down = async move {
        let mut down = Some(down);
        copy_bytes(read, &mut down).await?;
        if let Some(down) = down {
            ffi::byte_stream_output_end(down).await?;
        }
        Ok::<_, Error>(())
    };
    futures::future::try_join(up, down).await?;
    Ok(())
}
