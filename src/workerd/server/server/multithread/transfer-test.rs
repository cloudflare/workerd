// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use tokio::io::AsyncReadExt;
use tokio::io::AsyncWriteExt;

use super::*;

#[test]
fn std_accepted_transfers_tcp_socket_between_tokio_runtimes() {
    let rt1 = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap_or_else(|e| unreachable!("tokio runtime: {e}"));

    let (client, detached) = rt1.block_on(async {
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0")
            .await
            .unwrap_or_else(|e| unreachable!("bind: {e}"));
        let addr = listener
            .local_addr()
            .unwrap_or_else(|e| unreachable!("local_addr: {e}"));
        let (client, accepted) =
            futures::future::join(tokio::net::TcpStream::connect(addr), listener.accept()).await;
        let client = client.unwrap_or_else(|e| unreachable!("connect: {e}"));
        let (server, peer) = accepted.unwrap_or_else(|e| unreachable!("accept: {e}"));
        let detached =
            StdAccepted::from_accepted(Accepted::Socket(Socket::Tcp(server), Some(peer)))
                .unwrap_or_else(|e| unreachable!("detach: {e:?}"));
        (client, detached)
    });

    // Move the detached socket onto a second OS thread with its own tokio runtime.
    let worker = std::thread::spawn(move || {
        let rt2 = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .unwrap_or_else(|e| unreachable!("tokio runtime 2: {e}"));
        rt2.block_on(async move {
            let Accepted::Socket(Socket::Tcp(mut stream), _) = detached
                .into_accepted()
                .unwrap_or_else(|e| unreachable!("attach: {e:?}"))
            else {
                return Err("expected TCP socket");
            };
            let mut buf = [0u8; 4];
            stream
                .read_exact(&mut buf)
                .await
                .map_err(|_| "read failed")?;
            assert_eq!(&buf, b"ping");
            stream
                .write_all(b"pong")
                .await
                .map_err(|_| "write failed")?;
            Ok(())
        })
    });

    rt1.block_on(async move {
        let mut client = client;
        assert!(client.write_all(b"ping").await.is_ok());
        let mut reply = [0u8; 4];
        assert!(client.read_exact(&mut reply).await.is_ok());
        assert_eq!(&reply, b"pong");
    });

    assert_eq!(worker.join().ok(), Some(Ok(())));
}
