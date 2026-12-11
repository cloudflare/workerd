// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::sync::Arc;
use std::sync::atomic::AtomicUsize;
use std::sync::atomic::Ordering;

use crate::Event;
use crate::Level;
use crate::Metadata;
use crate::Subscriber;
use crate::span;

#[derive(Clone, Default)]
struct CountingSubscriber {
    warns: Arc<AtomicUsize>,
    errors: Arc<AtomicUsize>,
    infos: Arc<AtomicUsize>,
}

impl Subscriber for CountingSubscriber {
    fn enabled(&self, _metadata: &Metadata<'_>) -> bool {
        true
    }

    fn new_span(&self, _span: &span::Attributes<'_>) -> span::Id {
        span::Id::from_u64(1)
    }

    fn record(&self, _span: &span::Id, _values: &span::Record<'_>) {}

    fn record_follows_from(&self, _span: &span::Id, _follows: &span::Id) {}

    fn event(&self, event: &Event<'_>) {
        match *event.metadata().level() {
            Level::ERROR => {
                self.errors.fetch_add(1, Ordering::Relaxed);
            }
            Level::WARN => {
                self.warns.fetch_add(1, Ordering::Relaxed);
            }
            Level::INFO => {
                self.infos.fetch_add(1, Ordering::Relaxed);
            }
            _ => {}
        }
    }

    fn enter(&self, _span: &span::Id) {}

    fn exit(&self, _span: &span::Id) {}
}

#[test]
fn reexports_upstream_macros_and_types() {
    let sub = CountingSubscriber::default();
    crate::subscriber::with_default(sub.clone(), || {
        let span = crate::info_span!("test_span", field = crate::field::Empty);
        let _guard = span.enter();
        crate::info!("info message");
        crate::warn!("warn message");
        crate::error!("error message");
        crate::event!(Level::INFO, key = 1, "event message");
    });

    assert_eq!(sub.infos.load(Ordering::Relaxed), 2);
    assert_eq!(sub.warns.load(Ordering::Relaxed), 1);
    assert_eq!(sub.errors.load(Ordering::Relaxed), 1);
}

#[test]
fn periodic_level_macros_emit_once_per_window() {
    let sub = CountingSubscriber::default();
    crate::subscriber::with_default(sub.clone(), || {
        for i in 0..5 {
            crate::warn_periodically!(iteration = i, "periodic warning");
            crate::error_periodically!(iteration = i, "periodic error");
        }
    });

    assert_eq!(sub.warns.load(Ordering::Relaxed), 1);
    assert_eq!(sub.errors.load(Ordering::Relaxed), 1);
}
