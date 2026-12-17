use std::future::poll_fn;

use futures::executor::block_on;

use super::*;

#[test]
fn a_write_beyond_the_declared_length_fails_before_queueing() {
    block_on(async {
        let (sink, _abort, mut body) = channel(Some(5));
        assert!(sink.write(b"0123456789").await.is_err());
        sink.write(b"01234").await.unwrap();
        drop(sink);
        let frame = poll_fn(|cx| Pin::new(&mut body).poll_frame(cx))
            .await
            .unwrap()
            .unwrap();
        assert_eq!(frame.into_data().unwrap(), &b"01234"[..]);
    });
}

#[test]
fn an_aborted_body_fails_rather_than_ending() {
    block_on(async {
        let (sink, abort, mut body) = channel(None);
        drop(sink);
        abort.abort();
        let frame = poll_fn(|cx| Pin::new(&mut body).poll_frame(cx)).await;
        assert!(matches!(frame, Some(Err(Aborted))));
    });
}

#[test]
fn a_dropped_abort_handle_lets_the_body_end() {
    block_on(async {
        let (sink, abort, mut body) = channel(None);
        drop(abort);
        drop(sink);
        let frame = poll_fn(|cx| Pin::new(&mut body).poll_frame(cx)).await;
        assert!(frame.is_none());
    });
}

#[test]
fn a_sink_aborted_before_its_drop_fails_the_body() {
    block_on(async {
        let (sink, _abort, mut body) = channel(None);
        sink.write(b"hello").await.unwrap();
        sink.abort();
        drop(sink);
        let frame = poll_fn(|cx| Pin::new(&mut body).poll_frame(cx)).await;
        assert!(matches!(frame, Some(Err(Aborted))));
    });
}

#[test]
fn full_body_yields_one_frame_then_ends() {
    block_on(async {
        let mut body = ChannelBody::full(Bytes::from_static(b"hello"));
        assert!(!body.is_end_stream());
        assert_eq!(body.size_hint().exact(), Some(5));

        let mut ended = body.ended();
        assert!(!ended.is_end_stream());
        assert_eq!(ended.size_hint().exact(), Some(5));
        assert!(
            poll_fn(|cx| Pin::new(&mut ended).poll_frame(cx))
                .await
                .is_none()
        );

        let frame = poll_fn(|cx| Pin::new(&mut body).poll_frame(cx))
            .await
            .unwrap()
            .unwrap();
        assert_eq!(frame.into_data().unwrap(), &b"hello"[..]);
        assert!(
            poll_fn(|cx| Pin::new(&mut body).poll_frame(cx))
                .await
                .is_none()
        );
    });
}

#[test]
fn empty_full_body_preserves_framing_while_empty_body_ends_stream() {
    block_on(async {
        let mut zero = ChannelBody::full(Bytes::new());
        assert!(!zero.is_end_stream());
        assert_eq!(zero.size_hint().exact(), Some(0));
        let mut zero_ended = zero.ended();
        assert!(!zero_ended.is_end_stream());
        assert_eq!(zero_ended.size_hint().exact(), Some(0));
        assert!(
            poll_fn(|cx| Pin::new(&mut zero_ended).poll_frame(cx))
                .await
                .is_none()
        );
        assert!(
            poll_fn(|cx| Pin::new(&mut zero).poll_frame(cx))
                .await
                .is_none()
        );

        let mut empty = ChannelBody::empty();
        assert!(empty.is_end_stream());
        assert_eq!(empty.size_hint().exact(), Some(0));
        let mut empty_ended = empty.ended();
        assert!(empty_ended.is_end_stream());
        assert_eq!(empty_ended.size_hint().exact(), Some(0));
        assert!(
            poll_fn(|cx| Pin::new(&mut empty_ended).poll_frame(cx))
                .await
                .is_none()
        );
        assert!(
            poll_fn(|cx| Pin::new(&mut empty).poll_frame(cx))
                .await
                .is_none()
        );
    });
}
