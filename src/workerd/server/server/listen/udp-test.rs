// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use super::*;

#[test]
fn a_datagram_that_fills_the_buffer_is_dropped_as_truncated() {
    let runtime = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap();
    runtime.block_on(async {
        let receiver = UdpSocket::bind("127.0.0.1:0").await.unwrap();
        let sender = UdpSocket::bind("127.0.0.1:0").await.unwrap();
        let to = receiver.local_addr().unwrap();
        sender.send_to(b"truncated", to).await.unwrap();
        sender.send_to(b"full", to).await.unwrap();
        sender.send_to(b"fit", to).await.unwrap();

        let mut buffer = [0u8; 4];
        assert_eq!(
            receive_datagram(&receiver, &mut buffer).await.unwrap(),
            None
        );
        assert_eq!(
            receive_datagram(&receiver, &mut buffer).await.unwrap(),
            None
        );
        let (len, peer) = receive_datagram(&receiver, &mut buffer)
            .await
            .unwrap()
            .unwrap();
        assert_eq!(&buffer[..len], b"fit");
        assert_eq!(peer, sender.local_addr().unwrap());
    });
}

#[test]
fn dropping_a_timed_out_flow_preserves_its_replacement() {
    crate::config::tests::with_test_factory(|factory| async move {
        let socket = Rc::new(UdpSocket::bind("127.0.0.1:0").await.unwrap());
        let flows: Flows = Rc::default();
        let peer = SocketAddr::from(([127, 0, 0, 1], 1234));

        // Start with an empty inbox, as if the handler had consumed the first datagram.
        let register = |id| {
            let (sender, receiver) = tokio::sync::mpsc::unbounded_channel();
            let pending_bytes = Rc::new(Cell::new(0));
            let last_seen = Rc::new(Cell::new(factory.now()));
            flows.borrow_mut().insert(
                peer,
                FlowInbox {
                    id,
                    sender,
                    pending_bytes: Rc::clone(&pending_bytes),
                    last_seen: Rc::clone(&last_seen),
                },
            );
            UdpFlow {
                id,
                peer,
                socket: Rc::clone(&socket),
                receiver: RefCell::new(receiver),
                pending_bytes,
                last_seen,
                idle_timeout: Duration::ZERO,
                factory: Rc::clone(&factory),
                ended: Cell::new(false),
                flows: Rc::clone(&flows),
            }
        };

        let original = register(0);
        assert!(original.receive().await.unwrap().ended);
        assert!(!flows.borrow().contains_key(&peer));

        let replacement = register(1);
        drop(original);
        assert_eq!(flows.borrow().get(&peer).unwrap().id, replacement.id);

        drop(replacement);
        assert!(!flows.borrow().contains_key(&peer));
    });
}
