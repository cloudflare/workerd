// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

use std::cell::Cell;
use std::cell::RefCell;
use std::collections::HashSet;
use std::rc::Rc;
use std::time::Duration;

use futures::FutureExt;
use tokio::io::AsyncReadExt;
use tokio::io::AsyncWriteExt;
use tokio::net::TcpListener;
use tokio::net::TcpStream;
use tokio::sync::mpsc;

use super::*;

/// What the task accepts in these tests: a detached connection, or a failure to accept.
type Connection = Result<StdAccepted>;

fn runtime() -> tokio::runtime::Runtime {
    tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap()
}

/// Runs `test` on a `LocalSet` of a current-thread runtime, where [`spawn`] can run the task.
fn local(test: impl Future<Output = ()>) {
    runtime().block_on(tokio::task::LocalSet::new().run_until(test));
}

/// `future`'s output, which a test waits for; one that takes 10 s fails the test.
async fn soon<F: Future>(future: F) -> F::Output {
    tokio::time::timeout(Duration::from_secs(10), future)
        .await
        .expect("timed out")
}

/// Waits until `done`, which a test looks at between turns of the other tasks.
async fn until(done: impl Fn() -> bool) {
    soon(async {
        while !done() {
            tokio::task::yield_now().await;
        }
    })
    .await;
}

/// Runs `accepting` on a task of its own, accepting from `kernel` from the time the loops serve
/// (`phase`), so that only its own wakes poll it. Call it within [`local`].
fn spawn(
    accepting: Accepting,
    phase: watch::Receiver<AcceptorPhase>,
    kernel: &Rc<Kernel>,
) -> tokio::task::JoinHandle<()> {
    let kernel = Rc::clone(kernel);
    tokio::task::spawn_local(accepting.run(phase, move || {
        let kernel = Rc::clone(&kernel);
        async move { kernel.accept().await }
    }))
}

/// What the task accepts from in these tests, in place of a listener: the connections a test
/// queued ([`Clients`]), in order, and how many accepts the task started.
struct Kernel {
    queue: RefCell<mpsc::UnboundedReceiver<Connection>>,
    accepts: Cell<usize>,
}

impl Kernel {
    fn accept(&self) -> impl Future<Output = Connection> + '_ {
        self.accepts.set(self.accepts.get() + 1);
        async move {
            match std::future::poll_fn(|cx| self.queue.borrow_mut().poll_recv(cx)).await {
                Some(connection) => connection,
                None => std::future::pending().await,
            }
        }
    }
}

/// The connections a test queues for [`Kernel`]: real loopback TCP connections, whose client
/// ends it keeps open.
struct Clients {
    listener: TcpListener,
    queue: mpsc::UnboundedSender<Connection>,
    open: Vec<TcpStream>,
}

impl Clients {
    /// Queues a new connection; its peer, which tells it apart.
    async fn connect(&mut self) -> SocketAddr {
        let address = self.listener.local_addr().unwrap();
        let client = TcpStream::connect(address).await.unwrap();
        let (stream, peer) = self.listener.accept().await.unwrap();
        assert_eq!(peer, client.local_addr().unwrap());
        let detached = StdAccepted::from_socket(Socket::Tcp(stream), Some(peer)).unwrap();
        self.queue.send(Ok(detached)).unwrap();
        self.open.push(client);
        peer
    }

    /// Queues a failure to accept.
    fn fail(&self) {
        let error = kj::failed!("accept() failed for the test");
        self.queue.send(Err(error)).unwrap();
    }

    /// Queues a transient overload error (such as EMFILE/ENFILE).
    fn overload(&self) {
        let error = kj::overloaded!("accept(): Too many open files");
        self.queue.send(Err(error)).unwrap();
    }
}

async fn kernel() -> (Kernel, Clients) {
    let (queue, queued) = mpsc::unbounded_channel();
    let kernel = Kernel {
        queue: RefCell::new(queued),
        accepts: Cell::new(0),
    };
    let clients = Clients {
        listener: TcpListener::bind("127.0.0.1:0").await.unwrap(),
        queue,
        open: Vec::new(),
    };
    (kernel, clients)
}

/// Polls `future` once; its output if it is ready.
fn poll<F: Future + Unpin>(future: &mut F) -> Option<F::Output> {
    future.now_or_never()
}

/// The connection `share`'s loop takes now, if one waits for it.
fn take(share: &StreamShare) -> Option<Accepted> {
    poll(&mut std::pin::pin!(share.accept())).map(Result::unwrap)
}

/// The peer of `accepted`, and the loop it counts against.
fn placed(accepted: &Accepted) -> (SocketAddr, usize) {
    match accepted {
        Accepted::Socket(_, Some(peer), Some(slot)) => (*peer, slot.index()),
        Accepted::Socket(..) | Accepted::Loopback(_) => panic!("a connection with no peer or slot"),
    }
}

/// Queues a new connection, has the task run, and gives the loop that takes the connection now,
/// and what it took; every other loop takes none.
async fn next<F: Future<Output = ()> + Unpin>(
    run: &mut F,
    clients: &mut Clients,
    shares: &[StreamShare],
) -> (usize, Accepted) {
    let peer = clients.connect().await;
    assert!(poll(run).is_none());
    taken_by(shares, peer)
}

/// The loop that takes `peer`'s connection now, which it gives; every other loop has none.
fn taken_by(shares: &[StreamShare], peer: SocketAddr) -> (usize, Accepted) {
    let mut taken = None;
    for (index, share) in shares.iter().enumerate() {
        if let Some(accepted) = take(share) {
            assert!(taken.is_none(), "two loops took a connection");
            assert_eq!(placed(&accepted), (peer, index));
            taken = Some((index, accepted));
        }
    }
    taken.expect("no loop took the connection")
}

#[test]
fn idle_loops_take_connections_in_turn() {
    runtime().block_on(async {
        let (kernel, mut clients) = kernel().await;
        let (accepting, shares) = Accepting::new(3, DEFAULT_BACKLOG, 0);
        let (_phase, phase) = watch::channel(AcceptorPhase::Serving);
        let mut run = std::pin::pin!(accepting.run(phase, || kernel.accept()));
        for round in 0..6 {
            // Dropped at once, so every loop is idle again.
            let (index, _) = next(&mut run, &mut clients, &shares).await;
            assert_eq!(index, round % 3);
        }
    });
}

#[test]
fn a_connection_goes_to_the_loop_with_the_fewest() {
    runtime().block_on(async {
        let (kernel, mut clients) = kernel().await;
        let (accepting, shares) = Accepting::new(3, DEFAULT_BACKLOG, 0);
        let (_phase, phase) = watch::channel(AcceptorPhase::Serving);
        let mut run = std::pin::pin!(accepting.run(phase, || kernel.accept()));
        // Loop 0 keeps its connection: the others take the next ones, in turn.
        let (index, held) = next(&mut run, &mut clients, &shares).await;
        assert_eq!(index, 0);
        for expected in [1, 2, 1, 2] {
            assert_eq!(next(&mut run, &mut clients, &shares).await.0, expected);
        }
        // Once it ends, loop 0 takes the next connection, which would be loop 1's if loop 0's
        // connection still counted.
        drop(held);
        assert_eq!(next(&mut run, &mut clients, &shares).await.0, 0);
    });
}

#[test]
fn with_every_backlog_full_nothing_is_accepted_until_a_loop_takes_one() {
    runtime().block_on(async {
        let (kernel, mut clients) = kernel().await;
        let (accepting, shares) = Accepting::new(2, 1, 0);
        let (_phase, phase) = watch::channel(AcceptorPhase::Serving);
        let mut run = std::pin::pin!(accepting.run(phase, || kernel.accept()));
        assert!(poll(&mut run).is_none());
        assert_eq!(kernel.accepts.get(), 1);
        let first = clients.connect().await;
        let second = clients.connect().await;
        assert!(poll(&mut run).is_none());
        // Both backlogs are full: the task waits for room rather than accept.
        assert_eq!(kernel.accepts.get(), 2);
        let third = clients.connect().await;
        assert!(poll(&mut run).is_none());
        assert_eq!(kernel.accepts.get(), 2);
        // Loop 0 takes its connection, and keeps it; the next one goes to loop 0, the only one
        // with room.
        let held = take(&shares[0]).unwrap();
        assert_eq!(placed(&held).0, first);
        assert!(poll(&mut run).is_none());
        assert_eq!(kernel.accepts.get(), 3);
        assert_eq!(placed(&take(&shares[0]).unwrap()), (third, 0));
        assert_eq!(placed(&take(&shares[1]).unwrap()), (second, 1));
    });
}

#[test]
fn a_loop_that_closes_its_share_gets_no_more_connections() {
    runtime().block_on(async {
        let (kernel, mut clients) = kernel().await;
        let (accepting, shares) = Accepting::new(3, 1, 0);
        let mut shares: Vec<_> = shares.into_iter().map(Some).collect();
        let (_phase, phase) = watch::channel(AcceptorPhase::Serving);
        let mut run = std::pin::pin!(accepting.run(phase, || kernel.accept()));
        drop(shares[1].take());
        let first = clients.connect().await;
        clients.connect().await;
        assert!(poll(&mut run).is_none());
        // Loops 0 and 2 are full, and loop 1 is gone.
        assert_eq!(kernel.accepts.get(), 2);
        clients.connect().await;
        // Loop 2 drops its full share: still no loop has room.
        drop(shares[2].take());
        assert!(poll(&mut run).is_none());
        assert_eq!(kernel.accepts.get(), 2);
        let share = shares[0].take().unwrap();
        assert_eq!(placed(&take(&share).unwrap()), (first, 0));
        // Loop 0, the only one left, gets the next connection, and is full again.
        assert!(poll(&mut run).is_none());
        assert_eq!(kernel.accepts.get(), 3);
        // Once it drops its share too, the task ends.
        drop(share);
        assert_eq!(poll(&mut run), Some(()));
    });
}

#[test]
fn the_task_ends_once_every_loop_closed_its_share() {
    runtime().block_on(async {
        let (kernel, _clients) = kernel().await;
        let (accepting, shares) = Accepting::new(2, 1, 0);
        let (_phase, phase) = watch::channel(AcceptorPhase::Serving);
        let mut run = std::pin::pin!(accepting.run(phase, || kernel.accept()));
        // The task waits in an accept.
        assert!(poll(&mut run).is_none());
        assert_eq!(kernel.accepts.get(), 1);
        drop(shares);
        assert_eq!(poll(&mut run), Some(()));
    });
}

#[test]
fn nothing_is_accepted_before_the_loops_serve() {
    runtime().block_on(async {
        let (kernel, _clients) = kernel().await;
        let (accepting, _shares) = Accepting::new(2, 1, 0);
        let (serve, phase) = watch::channel(AcceptorPhase::Starting);
        let mut run = std::pin::pin!(accepting.run(phase, || kernel.accept()));
        assert!(poll(&mut run).is_none());
        assert_eq!(kernel.accepts.get(), 0);
        serve.send(AcceptorPhase::Serving).unwrap();
        assert!(poll(&mut run).is_none());
        assert_eq!(kernel.accepts.get(), 1);
    });

    // A run that drains, or is gone, before the loops serve accepts nothing.
    let ended: [fn(watch::Sender<AcceptorPhase>); 2] = [
        |serve| serve.send(AcceptorPhase::Draining).unwrap(),
        |serve| drop(serve),
    ];
    for end in ended {
        runtime().block_on(async {
            let (kernel, _clients) = kernel().await;
            let (accepting, _shares) = Accepting::new(2, 1, 0);
            let (serve, phase) = watch::channel(AcceptorPhase::Starting);
            let mut run = std::pin::pin!(accepting.run(phase, || kernel.accept()));
            assert!(poll(&mut run).is_none());
            end(serve);
            assert_eq!(poll(&mut run), Some(()));
            assert_eq!(kernel.accepts.get(), 0);
        });
    }
}

#[test]
fn the_drain_ends_the_task_and_leaves_the_loops_waiting() {
    runtime().block_on(async {
        let (kernel, mut clients) = kernel().await;
        let (accepting, shares) = Accepting::new(2, 1, 0);
        let (serve, phase) = watch::channel(AcceptorPhase::Serving);
        let mut run = std::pin::pin!(accepting.run(phase, || kernel.accept()));
        let first = clients.connect().await;
        assert!(poll(&mut run).is_none());
        assert_eq!(kernel.accepts.get(), 2);
        serve.send(AcceptorPhase::Draining).unwrap();
        assert_eq!(poll(&mut run), Some(()));
        // A connection that comes now stays in the kernel.
        clients.connect().await;
        assert_eq!(kernel.accepts.get(), 2);
        // What was handed out before is still taken; then the loops wait, without an error,
        // for their listeners' own drains to end them.
        assert_eq!(placed(&take(&shares[0]).unwrap()), (first, 0));
        assert!(take(&shares[0]).is_none());
        assert!(take(&shares[1]).is_none());
    });
}

#[test]
fn a_failure_to_accept_is_every_loops() {
    runtime().block_on(async {
        let (kernel, clients) = kernel().await;
        let (accepting, shares) = Accepting::new(3, 1, 0);
        let (_phase, phase) = watch::channel(AcceptorPhase::Serving);
        let mut run = std::pin::pin!(accepting.run(phase, || kernel.accept()));
        assert!(poll(&mut run).is_none());
        clients.fail();
        assert_eq!(poll(&mut run), Some(()));
        for share in &shares {
            let Some(Err(error)) = poll(&mut std::pin::pin!(share.accept())) else {
                panic!("a loop got no error");
            };
            assert!(error.description().contains("accept() failed for the test"));
        }
    });
}

#[test]
fn a_failure_to_accept_reaches_a_loop_whose_backlog_is_full() {
    runtime().block_on(async {
        let (kernel, mut clients) = kernel().await;
        let (accepting, shares) = Accepting::new(2, 1, 0);
        let (_phase, phase) = watch::channel(AcceptorPhase::Serving);
        let mut run = std::pin::pin!(accepting.run(phase, || kernel.accept()));
        clients.connect().await;
        assert!(poll(&mut run).is_none());
        // Loop 0's backlog is full, and it takes nothing from it; loop 1 has room, so the task
        // accepts, and fails. It ends at once, and every loop has the failure, ahead of what its
        // backlog holds.
        clients.fail();
        assert_eq!(poll(&mut run), Some(()));
        assert_eq!(kernel.accepts.get(), 2);
        for share in &shares {
            let Some(Err(error)) = poll(&mut std::pin::pin!(share.accept())) else {
                panic!("a loop got no error");
            };
            assert!(error.description().contains("accept() failed for the test"));
        }
    });
}

#[test]
fn overload_accept_error_backs_off_and_recovers() {
    runtime().block_on(async {
        let (kernel, mut clients) = kernel().await;
        let (accepting, shares) = Accepting::new(1, 1, 0);
        let (serve, phase) = watch::channel(AcceptorPhase::Serving);
        let backoffs = Cell::new(0usize);
        let release = Notify::new();
        let mut run = std::pin::pin!(accepting.run_with_backoff(
            phase,
            || kernel.accept(),
            || {
                backoffs.set(backoffs.get() + 1);
                release.notified()
            },
        ));
        clients.overload();
        let peer = clients.connect().await;
        // First poll observes the overload error and parks in backoff without retrying accept().
        assert!(poll(&mut run).is_none());
        assert_eq!(kernel.accepts.get(), 1);
        assert_eq!(backoffs.get(), 1);
        assert!(take(&shares[0]).is_none());
        // Additional polls before backoff finishes do not retry accept().
        assert!(poll(&mut run).is_none());
        assert_eq!(kernel.accepts.get(), 1);
        assert!(take(&shares[0]).is_none());
        // Once backoff resolves, accept() retries and hands out the queued connection.
        release.notify_one();
        assert!(poll(&mut run).is_none());
        assert_eq!(kernel.accepts.get(), 2);
        let accepted = take(&shares[0]).unwrap();
        assert_eq!(placed(&accepted), (peer, 0));
        serve.send(AcceptorPhase::Draining).unwrap();
        assert_eq!(poll(&mut run), Some(()));
    });
    // Also exercise the real sleep backoff path without timing-sensitive assertions.
    local(async {
        let (kernel, mut clients) = kernel().await;
        let kernel = Rc::new(kernel);
        let (accepting, shares) = Accepting::new(2, 1, 0);
        let (serve, phase) = watch::channel(AcceptorPhase::Serving);
        let run = spawn(accepting, phase, &kernel);
        clients.overload();
        let peer = clients.connect().await;
        let accepted = soon(shares[0].accept()).await.unwrap();
        assert_eq!(placed(&accepted), (peer, 0));
        serve.send(AcceptorPhase::Draining).unwrap();
        soon(run).await.unwrap();
    });
}

#[test]
fn overload_backoff_cancels_on_drain() {
    runtime().block_on(async {
        let (kernel, clients) = kernel().await;
        let (accepting, _shares) = Accepting::new(2, 1, 0);
        let (serve, phase) = watch::channel(AcceptorPhase::Serving);
        let mut run = std::pin::pin!(accepting.run_with_backoff(
            phase,
            || kernel.accept(),
            std::future::pending,
        ));
        clients.overload();
        assert!(poll(&mut run).is_none());
        assert_eq!(kernel.accepts.get(), 1);
        serve.send(AcceptorPhase::Draining).unwrap();
        assert_eq!(poll(&mut run), Some(()));
        assert_eq!(kernel.accepts.get(), 1);
    });
}

#[test]
fn overload_backoff_cancels_when_all_shares_close() {
    runtime().block_on(async {
        let (kernel, clients) = kernel().await;
        let (accepting, shares) = Accepting::new(2, 1, 0);
        let (_serve, phase) = watch::channel(AcceptorPhase::Serving);
        let mut run = std::pin::pin!(accepting.run_with_backoff(
            phase,
            || kernel.accept(),
            std::future::pending,
        ));
        clients.overload();
        assert!(poll(&mut run).is_none());
        assert_eq!(kernel.accepts.get(), 1);
        drop(shares);
        assert_eq!(poll(&mut run), Some(()));
        assert_eq!(kernel.accepts.get(), 1);
    });
}

#[test]
fn closing_a_share_drops_its_backlog_at_once() {
    runtime().block_on(async {
        let (kernel, mut clients) = kernel().await;
        let (accepting, shares) = Accepting::new(2, DEFAULT_BACKLOG, 0);
        let spread = Arc::clone(&accepting.spread);
        let (_phase, phase) = watch::channel(AcceptorPhase::Serving);
        let mut run = std::pin::pin!(accepting.run(phase, || kernel.accept()));
        // Loops 0, 1 and 0 again.
        for _ in 0..3 {
            clients.connect().await;
        }
        assert!(poll(&mut run).is_none());
        assert_eq!((spread.active(0), spread.active(1)), (2, 1));
        shares[0].close();
        // Its connections end at once, and count against it no more: their clients read EOF.
        assert_eq!((spread.active(0), spread.active(1)), (0, 1));
        for client in [0, 2] {
            let mut byte = [0; 1];
            let read = clients.open[client].read(&mut byte);
            assert_eq!(soon(read).await.unwrap(), 0);
        }
        // It takes nothing more, and the next connection goes to loop 1.
        assert!(take(&shares[0]).is_none());
        let peer = clients.connect().await;
        assert!(poll(&mut run).is_none());
        assert!(take(&shares[0]).is_none());
        assert_eq!(placed(&take(&shares[1]).unwrap()).1, 1);
        assert_eq!(placed(&take(&shares[1]).unwrap()), (peer, 1));
        // Closing it again changes nothing; nor does dropping it.
        shares[0].close();
        drop(shares);
        assert_eq!(poll(&mut run), Some(()));
    });
}

#[test]
fn a_connection_for_a_loop_that_closed_since_its_pick_goes_to_another() {
    runtime().block_on(async {
        let (kernel, mut clients) = kernel().await;
        let (accepting, shares) = Accepting::new(2, 1, 0);
        let spread = Arc::clone(&accepting.spread);
        let picked = Arc::clone(&shares[0].inbox);
        *lock(&accepting.on_pick) = Some(Box::new(move |index| {
            assert_eq!(index, 0);
            picked.close();
        }));
        let (_phase, phase) = watch::channel(AcceptorPhase::Serving);
        let mut run = std::pin::pin!(accepting.run(phase, || kernel.accept()));
        let peer = clients.connect().await;
        assert!(poll(&mut run).is_none());
        // Loop 0 closed between the pick and the hand-off: the connection went to loop 1, and
        // counts against it alone.
        assert_eq!((spread.active(0), spread.active(1)), (0, 1));
        assert!(take(&shares[0]).is_none());
        assert_eq!(placed(&take(&shares[1]).unwrap()), (peer, 1));
    });
}

#[test]
fn a_flood_of_ready_connections_yields_between_them() {
    runtime().block_on(async {
        let (kernel, mut clients) = kernel().await;
        let (accepting, _shares) = Accepting::new(1, DEFAULT_BACKLOG, 0);
        let (_phase, phase) = watch::channel(AcceptorPhase::Serving);
        let run = accepting.run(phase, || kernel.accept());
        let mut run = std::pin::pin!(tokio::task::coop::unconstrained(run));
        for _ in 0..2 * YIELD_AFTER_ACCEPTS + 2 {
            clients.connect().await;
        }
        // Every accept is ready: the task hands out `YIELD_AFTER_ACCEPTS` connections per poll
        // and yields, resetting its counter after each yield.
        assert!(poll(&mut run).is_none());
        assert_eq!(kernel.accepts.get(), YIELD_AFTER_ACCEPTS);
        assert!(poll(&mut run).is_none());
        assert_eq!(kernel.accepts.get(), 2 * YIELD_AFTER_ACCEPTS);
        // The remaining two are handed out and the next accept waits, ending the run.
        assert!(poll(&mut run).is_none());
        assert_eq!(kernel.accepts.get(), 2 * YIELD_AFTER_ACCEPTS + 3);
        // A burst after a waiting accept takes no yield until `YIELD_AFTER_ACCEPTS`.
        for _ in 0..YIELD_AFTER_ACCEPTS {
            clients.connect().await;
        }
        assert!(poll(&mut run).is_none());
        assert_eq!(kernel.accepts.get(), 3 * YIELD_AFTER_ACCEPTS + 3);
    });
}

#[test]
fn taking_a_connection_wakes_the_task_waiting_for_room() {
    local(async {
        let (kernel, mut clients) = kernel().await;
        let kernel = Rc::new(kernel);
        let (accepting, shares) = Accepting::new(1, 1, 0);
        let (_phase, phase) = watch::channel(AcceptorPhase::Serving);
        let run = spawn(accepting, phase, &kernel);
        let first = clients.connect().await;
        let second = clients.connect().await;
        // `first` fills the backlog, and the task waits for room, not in an accept, so only room
        // wakes it: then it hands out `second`.
        until(|| kernel.accepts.get() == 1).await;
        assert_eq!(placed(&soon(shares[0].accept()).await.unwrap()).0, first);
        assert_eq!(placed(&soon(shares[0].accept()).await.unwrap()).0, second);
        drop(shares);
        soon(run).await.unwrap();
    });
}

#[test]
fn closing_every_share_wakes_the_task() {
    // While the task waits for room, and while it waits in an accept.
    for full in [true, false] {
        local(async {
            let (kernel, mut clients) = kernel().await;
            let kernel = Rc::new(kernel);
            let (accepting, shares) = Accepting::new(2, 1, 0);
            let spread = Arc::clone(&accepting.spread);
            let (_phase, phase) = watch::channel(AcceptorPhase::Serving);
            let run = spawn(accepting, phase, &kernel);
            if full {
                clients.connect().await;
                clients.connect().await;
                until(|| spread.active(0) + spread.active(1) == 2).await;
            } else {
                until(|| kernel.accepts.get() == 1).await;
            }
            for share in &shares {
                share.close();
            }
            soon(run).await.unwrap();
            assert_eq!(kernel.accepts.get(), if full { 2 } else { 1 });
        });
    }
}

#[test]
fn finishing_binding_without_shared_sockets_ends_the_acceptor() {
    let (_serve, phase) = watch::channel(AcceptorPhase::Starting);
    let mut acceptor = Acceptor::start(phase, 2).unwrap();
    acceptor.finish_binding();
    let deadline = Instant::now() + Duration::from_secs(5);
    assert!(acceptor.state.wait_ended_by(deadline));
    assert!(acceptor.stop_sync(deadline));
    assert!(acceptor.handle.is_none());
}

#[test]
fn cancelling_startup_stops_the_acceptor_with_open_shares() {
    runtime().block_on(async {
        let (_serve, phase) = watch::channel(AcceptorPhase::Starting);
        let acceptor = Acceptor::start(phase, 2).unwrap();
        let state = Arc::clone(&acceptor.state);
        let shared = soon(acceptor.bind(BindSpec::Address {
            address: "127.0.0.1:0".to_owned(),
            default_port: 0,
        }))
        .await
        .unwrap();
        drop(acceptor);
        assert!(*lock(&state.ended));
        assert!(shared.fatal.has_changed().is_err());
    });
}

#[test]
fn sockets_on_one_acceptor_share_worker_load() {
    runtime().block_on(async {
        let (serve, phase) = watch::channel(AcceptorPhase::Starting);
        let mut acceptor = Acceptor::start(phase, 2).unwrap();
        let first = soon(acceptor.bind(BindSpec::Address {
            address: "127.0.0.1:0".to_owned(),
            default_port: 0,
        }))
        .await
        .unwrap();
        let inherited = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let address = inherited.local_addr().unwrap();
        let second = soon(acceptor.bind(BindSpec::Inherited(inherited.into())))
            .await
            .unwrap();
        assert_eq!(second.port(), address.port());
        acceptor.finish_binding();
        serve.send(AcceptorPhase::Serving).unwrap();

        // Give both workers a connection on the first socket. Only worker 0 keeps its
        // transport, so worker 1 should win even though the next tie would go to worker 0.
        let _client = TcpStream::connect(("127.0.0.1", first.port()))
            .await
            .unwrap();
        let held = super::super::boxed(soon(first.shares[0].accept()).await.unwrap());
        let _other = TcpStream::connect(("127.0.0.1", first.port()))
            .await
            .unwrap();
        drop(soon(first.shares[1].accept()).await.unwrap());
        let client = TcpStream::connect(address).await.unwrap();
        let accepted = soon(second.shares[1].accept()).await.unwrap();
        assert_eq!(placed(&accepted), (client.local_addr().unwrap(), 1));
        drop(held);
        serve.send(AcceptorPhase::Draining).unwrap();
        assert!(
            acceptor
                .stop_async(Instant::now() + Duration::from_secs(5))
                .await
        );
    });
}

/// Every loop takes one of `LOOPS` connections that a real listener accepts on the dedicated
/// acceptor OS thread, transfers across runtimes via `StdAccepted`, and each counts against its
/// loop for as long as its transport lives: once one loop's ends, the next goes to that loop.
#[test]
fn a_shared_listener_hands_its_connections_out_to_every_loop() {
    const LOOPS: usize = 4;
    runtime().block_on(async {
        let (serve, phase) = watch::channel(AcceptorPhase::Starting);
        let mut acceptor = Acceptor::start(phase, LOOPS).unwrap();
        let bound = soon(acceptor.bind(BindSpec::Address {
            address: "127.0.0.1:0".to_owned(),
            default_port: 0,
        }))
        .await
        .unwrap();
        acceptor.finish_binding();
        let port = bound.port();
        let shares = bound.shares;
        assert_ne!(port, 0);
        assert!(shares.iter().all(|share| share.port() == port));
        serve.send(AcceptorPhase::Serving).unwrap();

        let mut clients = Vec::new();
        for _ in 0..LOOPS {
            clients.push(TcpStream::connect(("127.0.0.1", port)).await.unwrap());
        }
        let expected: HashSet<_> = clients
            .iter()
            .map(|client| client.local_addr().unwrap())
            .collect();
        // Each loop takes one and can read/write bytes over the reattached socket.
        let mut transports = Vec::new();
        let mut peers = HashSet::new();
        for (expected_index, share) in shares.iter().enumerate() {
            let accepted = soon(share.accept()).await.unwrap();
            let (peer, index) = placed(&accepted);
            assert_eq!(index, expected_index);
            peers.insert(peer);
            let mut io = super::super::boxed(accepted);
            io.write_all(b"hi").await.unwrap();
            transports.push(Some(io));
        }
        assert_eq!(peers, expected);
        for client in &mut clients {
            let mut buf = [0u8; 2];
            soon(client.read_exact(&mut buf)).await.unwrap();
            assert_eq!(&buf, b"hi");
        }

        // Every loop has one connection, and the next tie would go to loop 0; once loop 1's
        // transport is dropped, the next connection goes to loop 1.
        drop(transports[1].take());
        let client = TcpStream::connect(("127.0.0.1", port)).await.unwrap();
        let accepted = soon(shares[1].accept()).await.unwrap();
        assert_eq!(placed(&accepted), (client.local_addr().unwrap(), 1));
        serve.send(AcceptorPhase::Draining).unwrap();
        assert!(
            acceptor
                .stop_async(Instant::now() + Duration::from_secs(5))
                .await
        );
    });
}

/// A shared Unix socket's connections go to every loop too, with no peer.
#[cfg(unix)]
#[test]
fn a_shared_unix_listener_hands_its_connections_out_to_every_loop() {
    const LOOPS: usize = 2;
    // A Unix socket's path is short: `TEST_TMPDIR` may be too long for one.
    let directory = std::env::var_os("TEST_TMPDIR")
        .map(std::path::PathBuf::from)
        .filter(|directory| directory.as_os_str().len() < 64)
        .unwrap_or_else(std::env::temp_dir);
    let path = directory.join(format!("stream-test-{}.sock", std::process::id()));
    let _ = std::fs::remove_file(&path);
    runtime().block_on(async {
        let (serve, phase) = watch::channel(AcceptorPhase::Starting);
        let mut acceptor = Acceptor::start(phase, LOOPS).unwrap();
        let bound = soon(acceptor.bind(BindSpec::Address {
            address: format!("unix:{}", path.display()),
            default_port: 0,
        }))
        .await
        .unwrap();
        acceptor.finish_binding();
        serve.send(AcceptorPhase::Serving).unwrap();
        let shares = bound.shares;
        let connecting = (0..LOOPS).map(|_| tokio::net::UnixStream::connect(&path));
        let _clients = futures::future::try_join_all(connecting).await.unwrap();
        for (expected, share) in shares.iter().enumerate() {
            match soon(share.accept()).await.unwrap() {
                Accepted::Socket(Socket::Unix(_), None, Some(slot)) => {
                    assert_eq!(slot.index(), expected);
                }
                Accepted::Socket(..) | Accepted::Loopback(_) => {
                    panic!("not a Unix connection with no peer and a slot")
                }
            }
        }
        serve.send(AcceptorPhase::Draining).unwrap();
        assert!(
            acceptor
                .stop_async(Instant::now() + Duration::from_secs(5))
                .await
        );
    });
    let _ = std::fs::remove_file(&path);
}

#[test]
fn publish_fatal_notifies_coordinator_and_workers_without_overwriting_existing_error() {
    runtime().block_on(async {
        let (first_accepting, first_shares) = Accepting::new(1, 2, 0);
        let (second_accepting, second_shares) = Accepting::new(1, 2, 0);
        let first_coord = first_accepting.fatal.subscribe();
        let second_coord = second_accepting.fatal.subscribe();
        let fatals = vec![
            Arc::clone(&first_accepting.fatal),
            Arc::clone(&second_accepting.fatal),
        ];

        // First socket already recorded its own fatal accept error.
        let earlier = kj::failed!("socket accept failed");
        publish_fatal(std::slice::from_ref(&first_accepting.fatal), &earlier);

        // Runtime failure on the acceptor thread must notify sockets without an error while
        // preserving any earlier error.
        let runtime_err = kj::failed!("acceptor runtime failed");
        publish_fatal(&fatals, &runtime_err);

        assert_eq!(
            first_coord.borrow().as_ref().unwrap().description(),
            "socket accept failed"
        );
        assert_eq!(
            second_coord.borrow().as_ref().unwrap().description(),
            "acceptor runtime failed"
        );
        let err0 = soon(first_shares[0].accept()).await.err().unwrap();
        let err1 = soon(second_shares[0].accept()).await.err().unwrap();
        assert_eq!(err0.description(), "socket accept failed");
        assert_eq!(err1.description(), "acceptor runtime failed");
    });
}

#[test]
fn close_and_drain_returns_queued_connections_and_closes_share() {
    runtime().block_on(async {
        let (kernel, mut clients) = kernel().await;
        let (accepting, shares) = Accepting::new(2, 2, 0);
        let spread = Arc::clone(&accepting.spread);
        let (serve, phase) = watch::channel(AcceptorPhase::Serving);
        let mut run = std::pin::pin!(accepting.run(phase, || kernel.accept()));
        let first = clients.connect().await;
        let second = clients.connect().await;
        let third = clients.connect().await;
        assert!(poll(&mut run).is_none());
        // Loop 0 gets `first` and `third`; loop 1 gets `second`.
        assert_eq!(spread.active(0), 2);
        assert_eq!(spread.active(1), 1);

        // Graceful close drains loop 0's queued connections in FIFO order while keeping their
        // load slots live until the drained transports are dropped.
        let drained = shares[0].close_and_drain();
        assert_eq!(drained.len(), 2);
        assert_eq!(placed(&drained[0]), (first, 0));
        assert_eq!(placed(&drained[1]), (third, 0));
        assert_eq!(spread.active(0), 2);
        assert!(shares[0].close_and_drain().is_empty());

        // Loop 0 is closed, so subsequent connections go only to loop 1.
        let fourth = clients.connect().await;
        assert!(poll(&mut run).is_none());
        let on_second = take(&shares[1]).unwrap();
        assert_eq!(placed(&on_second), (second, 1));
        let on_fourth = take(&shares[1]).unwrap();
        assert_eq!(placed(&on_fourth), (fourth, 1));

        drop(drained);
        assert_eq!(spread.active(0), 0);
        serve.send(AcceptorPhase::Draining).unwrap();
        assert_eq!(poll(&mut run), Some(()));
    });
}

#[test]
fn accept_yields_under_tokio_coop_budget_during_burst() {
    runtime().block_on(async {
        const BURST: usize = 140;
        let (kernel, mut clients) = kernel().await;
        let (accepting, shares) = Accepting::new(1, BURST, 0);
        let (_phase, phase) = watch::channel(AcceptorPhase::Serving);
        let mut run = std::pin::pin!(tokio::task::coop::unconstrained(
            accepting.run(phase, || kernel.accept())
        ));
        for _ in 0..BURST {
            clients.connect().await;
            clients.open.clear();
        }
        while kernel.accepts.get() < BURST {
            assert!(poll(&mut run).is_none());
        }
        // Start with a fresh coop budget and pop ready connections without yielding: Tokio's
        // cooperative budget must force a pending poll before the entire burst drains.
        tokio::task::yield_now().await;
        let mut taken = 0;
        while take(&shares[0]).is_some() {
            taken += 1;
        }
        assert!(
            taken > 0 && taken < BURST,
            "expected coop yield before draining {BURST}, got {taken}"
        );
        while taken < BURST {
            soon(shares[0].accept()).await.unwrap();
            taken += 1;
        }
    });
}
