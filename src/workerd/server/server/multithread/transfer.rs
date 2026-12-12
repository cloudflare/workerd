// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Socket transfer between tokio `current_thread` runtimes across OS threads.

use std::net::SocketAddr;

use kj_rs_io::Socket;

use crate::Result;
use crate::listen::Accepted;
use crate::listen::loopback::LoopbackStream;

/// An accepted connection detached from the acceptor's tokio reactor so it can move to a worker
/// thread's `kj_rs_tokio::Runtime`.
pub enum StdAccepted {
    Tcp(std::net::TcpStream, Option<SocketAddr>),
    #[cfg(unix)]
    Unix(std::os::unix::net::UnixStream),
    Loopback(LoopbackStream),
}

impl StdAccepted {
    /// Detaches `accepted` from the current tokio runtime.
    pub fn from_accepted(accepted: Accepted) -> Result<Self> {
        match accepted {
            Accepted::Socket(Socket::Tcp(stream), peer) => {
                let std = stream
                    .into_std()
                    .map_err(|e| kj::failed!("detaching accepted TCP socket: {e}"))?;
                Ok(Self::Tcp(std, peer))
            }
            #[cfg(unix)]
            Accepted::Socket(Socket::Unix(stream), _) => {
                let std = stream
                    .into_std()
                    .map_err(|e| kj::failed!("detaching accepted Unix socket: {e}"))?;
                Ok(Self::Unix(std))
            }
            Accepted::Loopback(stream) => Ok(Self::Loopback(stream)),
        }
    }

    /// Registers the detached socket with the current thread's tokio runtime.
    pub fn into_accepted(self) -> Result<Accepted> {
        match self {
            Self::Tcp(stream, peer) => {
                stream
                    .set_nonblocking(true)
                    .map_err(|e| kj::failed!("setting TCP socket nonblocking: {e}"))?;
                let tokio = tokio::net::TcpStream::from_std(stream)
                    .map_err(|e| kj::failed!("attaching TCP socket to worker loop: {e}"))?;
                Ok(Accepted::Socket(Socket::Tcp(tokio), peer))
            }
            #[cfg(unix)]
            Self::Unix(stream) => {
                stream
                    .set_nonblocking(true)
                    .map_err(|e| kj::failed!("setting Unix socket nonblocking: {e}"))?;
                let tokio = tokio::net::UnixStream::from_std(stream)
                    .map_err(|e| kj::failed!("attaching Unix socket to worker loop: {e}"))?;
                Ok(Accepted::Socket(Socket::Unix(tokio), None))
            }
            Self::Loopback(stream) => Ok(Accepted::Loopback(stream)),
        }
    }
}

#[cfg(test)]
#[path = "transfer-test.rs"]
mod tests;
