// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The servers of the configs `workerd.loadConfig()` loads.
//!
//! Each config is served in-process by the Rust server (`InProcessServer`), as `workerd serve`
//! serves a config, on a worker factory of its own over the session's V8 and event loop, which C++
//! builds ([`ffi::repl_new_factory`]). Its stream sockets (HTTP, HTTPS, TCP) listen on in-process
//! (loopback) names instead of their addresses, so that the REPL can load configs whose ports are
//! taken, or load one config twice. Its UDP sockets bind their addresses. The process-wide parts
//! of a config, its V8 flags and autogates, are ignored with a warning: the REPL's process has its
//! own. Outbound connections reach the network, as `workerd serve`'s do.
//!
//! The channels to its services and sockets are the Rust server's (`in_process/host.rs`), which
//! rekeys headers between the REPL's header table and the factory's. Closing the server revokes
//! every channel it handed out, and every request to its workers still in progress, before the
//! server takes its factory apart, so that a JavaScript Fetcher or Response the REPL still holds
//! does not keep the factory alive.
//!
//! Reloading loads the config again and builds a new Rust server on it. The old one is revoked and
//! closed as closing would, and then the new one serves in its place: two servers of one config at
//! once would run two instances of each of its Durable Objects, and bind its UDP addresses twice.
//! A config that doesn't load, or that another server holds part of ([`Claims`]), leaves the old
//! server running. A server that doesn't start leaves nothing serving until a reload starts one.
//! Reloads run one at a time, in the order asked for. A watched config is reloaded whenever a file
//! the last load read changes, so one that failed is reloaded once it is fixed; the outcome is
//! printed to stderr.
//!
//! Loading a config refuses it if another server of the session holds what its server would,
//! until that server's close is done.
//!
//! Everything here runs on the event loop's thread. A reload or a close runs as a task of the
//! loop, so it goes on whether or not anyone awaits it, and outside the isolate lock of the
//! JavaScript that asked for it: the servers' workers lock isolates of their own.

use std::cell::Cell;
use std::cell::RefCell;
use std::fmt::Display;
use std::rc::Rc;
use std::rc::Weak;

use capnp::message::ReaderOptions;
use cxx::KjError;
use cxx::KjExceptionType;
use futures::FutureExt;
use futures::future::LocalBoxFuture;
use futures::future::Shared;
use kj_rs::KjMaybe;
use kj_rs::KjOwn;
use kj_rs::KjRc;
use tokio::task::AbortHandle;
use workerd_capnp::config;
use workerd_capnp::service;
use workerd_capnp::socket;
use workerd_capnp::worker;
use workerd_server::channels::SubrequestChannel;
use workerd_server::config::capnp_error;
use workerd_server::in_process::InProcessServer;

use super::bridge::ffi;

type Result<T> = std::result::Result<T, KjError>;

/// Loads configs as encoded `Config` messages: as `workerd serve` does (session.rs), or as a test
/// does.
pub trait Loader {
    /// The config at `path`, with the constant `const_name` of a Cap'n Proto config. The error
    /// describes the problems, for the user: it becomes a JavaScript error's message.
    fn load(&self, path: &str, const_name: Option<&str>) -> std::result::Result<Vec<u64>, String>;

    /// A watcher of no files yet.
    fn watcher(&self) -> std::result::Result<Box<dyn Watcher>, String>;
}

/// The files configs were loaded from, watched for changes.
pub trait Watcher {
    /// [`Loader::load`], watching each file the load reads, whether or not it succeeds.
    fn load(&self, path: &str, const_name: Option<&str>) -> std::result::Result<Vec<u64>, String>;

    /// Resolves once a watched file has changed and changes have stopped arriving for a moment,
    /// as `workerd serve --watch` waits for them.
    fn changed(&self) -> LocalBoxFuture<'static, std::result::Result<(), String>>;
}

/// Awaited as each close of a server begins, so that a test can hold a close open.
pub type BeforeClose = Box<dyn Fn() -> LocalBoxFuture<'static, ()>>;

/// What the servers of one REPL session share, its environments' included: the loader, and what no
/// two of them may hold at once ([`Claims`]). C++ holds it as a handle, an `Rc` inside.
pub struct ServerRegistry(Rc<Session>);

struct Session {
    loader: Box<dyn Loader>,
    claims: Claims,
    before_close: Option<BeforeClose>,
}

impl ServerRegistry {
    #[expect(clippy::unnecessary_box_returns, reason = "cxx requires a Box")]
    pub fn new(loader: Box<dyn Loader>, before_close: Option<BeforeClose>) -> Box<Self> {
        Box::new(Self(Rc::new(Session {
            loader,
            claims: Claims::default(),
            before_close,
        })))
    }

    /// Another handle to the same registry.
    #[expect(clippy::unnecessary_box_returns, reason = "cxx requires a Box")]
    pub fn clone_handle(&self) -> Box<Self> {
        Box::new(Self(Rc::clone(&self.0)))
    }
}

/// What no two servers of a REPL session may hold at once:
///
/// - The directory of each of their durable Durable Object namespaces. Two servers over one such
///   directory would run two instances of each of its Durable Objects on one database.
/// - The address of each of their UDP sockets that names a port. The later server's bind would
///   fail; the claim refuses its config first, naming the server that has the address.
#[derive(Default)]
struct Claims {
    claims: RefCell<Vec<ClaimEntry>>,
    next_id: Cell<u64>,
}

struct ClaimEntry {
    id: u64,
    /// The config of the server, as the user named it.
    path: String,
    /// Each a phrase, such as "stores Durable Objects in /storage/counter".
    held: Vec<String>,
}

/// What one server holds, until dropped.
struct Claim {
    session: Rc<Session>,
    id: u64,
}

impl Drop for Claim {
    fn drop(&mut self) {
        self.session
            .claims
            .claims
            .borrow_mut()
            .retain(|claim| claim.id != self.id);
    }
}

impl Session {
    /// Claims `held` for the server of the config `path`. A JSG error if a claim other than
    /// `except` holds one of them.
    fn claim(
        self: &Rc<Self>,
        path: &str,
        held: Vec<String>,
        except: Option<&Claim>,
    ) -> Result<Claim> {
        let claims = &self.claims;
        for other in claims.claims.borrow().iter() {
            if except.is_some_and(|skipped| skipped.id == other.id) {
                continue;
            }
            for resource in &held {
                if other.held.contains(resource) {
                    return Err(js_error(format!(
                        "{path} {resource}, as the server for {} does. Close that server first.",
                        other.path
                    )));
                }
            }
        }
        let id = claims.next_id.get();
        claims.next_id.set(id + 1);
        claims.claims.borrow_mut().push(ClaimEntry {
            id,
            path: path.to_owned(),
            held,
        });
        Ok(Claim {
            session: Rc::clone(self),
            id,
        })
    }
}

/// A config `workerd.loadConfig()` loaded, and the server that serves it. C++ holds it as a
/// handle, an `Rc` inside. Must be closed before the last handle goes.
pub struct ReplConfigServer(Rc<Inner>);

struct Inner {
    session: Rc<Session>,
    factory_source: KjRc<ffi::ReplFactorySource>,
    /// The config file, as the user named it.
    path: String,
    /// The constant that holds a Cap'n Proto config, if not the only one.
    const_name: Option<String>,
    /// Reload whenever a file the config was loaded from changes.
    watch: ffi::Watch,
    state: RefCell<State>,
}

struct State {
    /// The running server, which owns its factory. None once closed, while a reload replaces it,
    /// and after a reload whose new server did not start.
    server: Option<Box<InProcessServer>>,
    /// The warnings the server reported as it loaded the config, or last reloaded it.
    warnings: Vec<String>,
    /// A reload has closed the server and has yet to start the new one.
    replacing: bool,
    /// The last reload asked for, settled or not.
    reloading: Shared<LocalBoxFuture<'static, ()>>,
    /// The task that waits for a watched file to change, then asks for a reload. None if the
    /// config isn't watched, or once closing has begun.
    watching: Option<AbortHandle>,
    /// What the server holds, or would. None once nothing runs.
    claim: Option<Claim>,
    /// The close, once it has begun.
    closing: Option<Shared<LocalBoxFuture<'static, Outcome>>>,
    /// The close has finished, or failed.
    close_done: bool,
}

/// What a reload or a close came to, as a shared future hands it to each of its waiters.
type Outcome = std::result::Result<(), Failure>;

#[derive(Clone)]
struct Failure(Rc<KjError>);

impl Failure {
    fn to_error(&self) -> KjError {
        KjError::new(self.0.exception_type(), self.0.description().to_owned())
    }
}

/// A reload asked for: [`ffi::repl_reload_wait`] waits for it.
pub struct PendingReload(Shared<LocalBoxFuture<'static, Outcome>>);

/// A server built and not yet serving, and its claim.
struct Prepared {
    server: Box<InProcessServer>,
    claim: Claim,
}

/// A started server, and the warnings it reported.
struct Started {
    server: Box<InProcessServer>,
    warnings: Vec<String>,
}

/// Loads the config `path` names and starts serving it. Resolves once every socket listens. A JSG
/// error listing the problems if it does not load, if it has errors, or if the server does not
/// start; the server is then closed, and a failure to close is listed with them.
pub async fn repl_server_load(
    registry: Box<ServerRegistry>,
    factory_source: KjRc<ffi::ReplFactorySource>,
    path: String,
    const_name: String,
    watch: ffi::Watch,
) -> Result<Box<ReplConfigServer>> {
    let session = Rc::clone(&registry.0);
    let const_name = (!const_name.is_empty()).then_some(const_name);
    let watched = if watch == ffi::Watch::Watched {
        Some(session.loader.watcher().map_err(internal_error)?)
    } else {
        None
    };
    let prepared = prepare(
        &session,
        &factory_source,
        &path,
        const_name.as_deref(),
        watched.as_deref(),
        None,
    )?;
    let started = serve_or_close(&path, prepared.server).await?;
    let inner = Rc::new(Inner {
        session,
        factory_source,
        path,
        const_name,
        watch,
        state: RefCell::new(State {
            server: Some(started.server),
            warnings: started.warnings,
            replacing: false,
            reloading: futures::future::ready(()).boxed_local().shared(),
            watching: None,
            claim: Some(prepared.claim),
            closing: None,
            close_done: false,
        }),
    });
    if let Some(watched) = watched {
        inner.watch_for(watched);
    }
    Ok(Box::new(ReplConfigServer(inner)))
}

/// Waits for `reload`; its failure, a JSG error, if it fails.
pub async fn repl_reload_wait(reload: Box<PendingReload>) -> Result<()> {
    reload.0.await.map_err(|failure| failure.to_error())
}

/// Waits for the close [`ReplConfigServer::begin_close`] began; its failure, if it fails.
pub async fn repl_server_wait_closed(server: Box<ReplConfigServer>) -> Result<()> {
    let closing = server.0.state.borrow().closing.clone();
    match closing {
        Some(closing) => closing.await.map_err(|failure| failure.to_error()),
        None => Err(KjError::new(
            KjExceptionType::Failed,
            "the REPL server's close was not begun".to_owned(),
        )),
    }
}

impl ReplConfigServer {
    /// Another handle to the same server.
    #[expect(clippy::unnecessary_box_returns, reason = "cxx requires a Box")]
    pub fn clone_handle(&self) -> Box<Self> {
        Box::new(Self(Rc::clone(&self.0)))
    }

    pub fn path(&self) -> &str {
        &self.0.path
    }

    /// Whether closing has begun.
    pub fn is_closed(&self) -> bool {
        self.0.is_closed()
    }

    /// Whether the close has finished, or failed; [`Self::is_closed`] is true from when it begins.
    pub fn is_close_done(&self) -> bool {
        self.0.state.borrow().close_done
    }

    /// Whether a change to a file the config was loaded from reloads it.
    pub fn is_watching(&self) -> bool {
        self.0.is_watching()
    }

    /// The warnings the server reported as it loaded the config, or last reloaded it.
    pub fn warnings(&self) -> Vec<String> {
        self.0.state.borrow().warnings.clone()
    }

    /// A channel to the config's service `name`: its `entrypoint` (the default if none), with
    /// `props` if given. A JSG error if there is no such service or entrypoint, or nothing serves
    /// the config.
    pub fn service(
        &self,
        name: &str,
        entrypoint: KjMaybe<&str>,
        props: KjMaybe<KjOwn<ffi::Frankenvalue>>,
    ) -> Result<Box<SubrequestChannel>> {
        self.0
            .with_open(|server| server.service(name, entrypoint, props))
    }

    /// A channel that sends HTTP requests to the config's socket `name`, as a client connecting
    /// to it would.
    pub fn socket(&self, name: &str) -> Result<Box<SubrequestChannel>> {
        self.0.with_open(|server| server.socket(name))
    }

    /// A channel to the Durable Object of class `class_name` that the config's service `service`
    /// exports, named by one of `name` (as `idFromName()` takes it) and `id` (as `idFromString()`
    /// does).
    pub fn durable_object(
        &self,
        service: &str,
        class_name: &str,
        name: KjMaybe<&str>,
        id: KjMaybe<&str>,
    ) -> Result<Box<SubrequestChannel>> {
        self.0
            .with_open(|server| server.actor(service, class_name, name, id))
    }

    /// Asks for a reload after the one asked for last: the config loaded again and served in place
    /// of what was loaded before, whose channels then fail. It fails with a JSG error listing the
    /// problems, leaving the server as it was, if the config does not load, or with one if the
    /// server is closed.
    #[expect(clippy::unnecessary_box_returns, reason = "cxx requires a Box")]
    pub fn queue_reload(&self) -> Box<PendingReload> {
        Box::new(PendingReload(self.0.queue_reload(false)))
    }

    /// Begins the close, unless it has begun: drains the server and takes it apart.
    pub fn begin_close(&self) {
        let inner = &self.0;
        if inner.is_closed() {
            return;
        }
        let closing = spawn_outcome(Rc::clone(inner).close_server());
        inner.state.borrow_mut().closing = Some(closing);
    }
}

impl Inner {
    fn is_closed(&self) -> bool {
        self.state.borrow().closing.is_some()
    }

    fn is_watching(&self) -> bool {
        self.watch == ffi::Watch::Watched && !self.is_closed()
    }

    /// `call` on the running server; a JSG error saying why if nothing runs.
    fn with_open<T>(&self, call: impl FnOnce(&InProcessServer) -> Result<T>) -> Result<T> {
        let state = self.state.borrow();
        if state.closing.is_some() {
            return Err(self.closed_error());
        }
        match &state.server {
            Some(server) => call(server),
            None if state.replacing => Err(js_error(format!(
                "The server for {} is reloading.",
                self.path
            ))),
            None => Err(js_error(format!(
                "Nothing serves {}: its last reload failed to start the new server. Fix the \
                 config and reload().",
                self.path
            ))),
        }
    }

    fn closed_error(&self) -> KjError {
        js_error(format!("The server for {} was closed.", self.path))
    }

    /// Asks for a reload after the one asked for last; the reload, which fails if it does
    /// unless `report` prints its outcome instead.
    fn queue_reload(self: &Rc<Self>, report: bool) -> Shared<LocalBoxFuture<'static, Outcome>> {
        let previous = self.state.borrow().reloading.clone();
        let this = Rc::clone(self);
        let reload = spawn_outcome(async move {
            previous.await;
            this.reload(report).await
        });
        self.state.borrow_mut().reloading = reload.clone().map(drop).boxed_local().shared();
        reload
    }

    async fn reload(self: Rc<Self>, report: bool) -> Result<()> {
        if report && self.is_closed() {
            // Asked for by a change noticed just before the close.
            return Ok(());
        }
        let watched = if self.is_watching() {
            Some(self.session.loader.watcher().map_err(internal_error)?)
        } else {
            None
        };
        let replaced = Rc::clone(&self).replace_server(watched.as_deref()).await;
        // Whether or not the reload worked, the files it read are the ones to watch. The watch
        // starts once the reload is done, so a change waits for it rather than queueing another
        // behind it.
        if let Some(watched) = watched
            && !self.is_closed()
        {
            self.watch_for(watched);
        }

        match replaced {
            Ok(()) => {
                if report {
                    print_line(&format!(
                        "Reloaded {}: a file it was loaded from changed.",
                        self.path
                    ));
                }
            }
            Err(error) => {
                let nothing_serves = self.state.borrow().server.is_none() && !self.is_closed();
                if nothing_serves {
                    // The reload closed the server it was to replace.
                    let outcome = format!(
                        "{} did not reload, and nothing serves it: {}",
                        self.path,
                        message_of(error.description())
                    );
                    if !report {
                        return Err(js_error(outcome));
                    }
                    print_line(&outcome);
                } else {
                    if !report {
                        return Err(error);
                    }
                    print_line(&format!(
                        "{} did not reload, and its server runs on: {}",
                        self.path,
                        message_of(error.description())
                    ));
                }
            }
        }
        Ok(())
    }

    /// Replaces the server with one of the config as it is now, `watched` watching the files the
    /// load reads.
    async fn replace_server(self: Rc<Self>, watched: Option<&dyn Watcher>) -> Result<()> {
        if self.is_closed() {
            return Err(self.closed_error());
        }
        let next = {
            let state = self.state.borrow();
            prepare(
                &self.session,
                &self.factory_source,
                &self.path,
                self.const_name.as_deref(),
                watched,
                state.claim.as_ref(),
            )?
        };

        // The old server goes before the new one serves, and its claim stands until it has gone.
        // Closing waits for this reload, so nothing closes the old server meanwhile.
        let (previous, previous_claim) = {
            let mut state = self.state.borrow_mut();
            state.replacing = true;
            state.warnings.clear();
            let previous_claim = state.claim.replace(next.claim);
            (state.server.take(), previous_claim)
        };
        let outcome = async {
            if let Some(previous) = previous {
                let reason = format!(
                    "The server for {} was reloaded. Get a new one from its service(), socket() \
                     or durableObject().",
                    self.path
                );
                if let Some(before_close) = &self.session.before_close {
                    before_close().await;
                }
                previous.revoke(&reason);
                workerd_server::in_process::close_in_process_server(previous).await?;
            }
            drop(previous_claim);
            serve_or_close(&self.path, next.server).await
        }
        .await;

        let mut state = self.state.borrow_mut();
        state.replacing = false;
        match outcome {
            Ok(started) => {
                state.server = Some(started.server);
                state.warnings = started.warnings;
                Ok(())
            }
            Err(error) => {
                // Nothing serves unless the new server starts. It never ran, so dropping its
                // claim ends nothing.
                state.claim = None;
                Err(error)
            }
        }
    }

    /// Asks for a reload once a file `watched` watches changes.
    fn watch_for(self: &Rc<Self>, watched: Box<dyn Watcher>) {
        let changed = watched.changed();
        let this = Rc::downgrade(self);
        let path = self.path.clone();
        let task = kj_rs_tokio::spawn(async move {
            let outcome = changed.await;
            drop(watched);
            match outcome {
                // The reload replaces this task, once this has returned: `reloading` holds the
                // reload.
                Ok(()) => {
                    if let Some(this) = Weak::upgrade(&this) {
                        drop(this.queue_reload(true));
                    }
                }
                Err(error) => print_line(&format!(
                    "Stopped watching the files of {path}: {}",
                    message_of(&error)
                )),
            }
        });
        // The watch this replaces stops: its files are those of an earlier load.
        let handle = task.abort_handle();
        let replaced = self.state.borrow_mut().watching.replace(handle);
        if let Some(replaced) = replaced {
            replaced.abort();
        }
    }

    async fn close_server(self: Rc<Self>) -> Result<()> {
        let outcome = self.close_and_revoke().await;
        let mut state = self.state.borrow_mut();
        state.claim = None;
        state.close_done = true;
        outcome
    }

    async fn close_and_revoke(&self) -> Result<()> {
        if let Some(before_close) = &self.session.before_close {
            before_close().await;
        }
        let (watching, reloading) = {
            let mut state = self.state.borrow_mut();
            (state.watching.take(), state.reloading.clone())
        };
        if let Some(watching) = watching {
            watching.abort();
        }
        // A reload under way finishes, and its server is the one closed. No reload starts after
        // this one: they refuse once closing has begun.
        reloading.await;
        let server = self.state.borrow_mut().server.take();
        if let Some(server) = server {
            // What the REPL holds of the server goes first: anything that still holds a request
            // or a channel would keep the factory alive.
            server.revoke(&format!("The server for {} was closed.", self.path));
            workerd_server::in_process::close_in_process_server(server).await?;
        }
        Ok(())
    }
}

impl Drop for Inner {
    fn drop(&mut self) {
        let state = self.state.get_mut();
        if let Some(watching) = state.watching.take() {
            watching.abort();
        }
        if state.server.is_some() {
            let message = format!(
                "a REPL server was destroyed without being closed: {}",
                self.path
            );
            // A test fails, unless it is already failing (a panic while one unwinds would abort
            // the process). Otherwise it logs.
            assert!(!cfg!(test) || std::thread::panicking(), "{message}");
            eprintln!("error: {message}");
        }
    }
}

/// Runs `future` as a task of the event loop, so that it goes on whether or not anyone awaits
/// it; what it comes to, for any number of waiters.
fn spawn_outcome(
    future: impl Future<Output = Result<()>> + 'static,
) -> Shared<LocalBoxFuture<'static, Outcome>> {
    let task = kj_rs_tokio::spawn(future);
    async move {
        match task.await {
            Ok(outcome) => outcome.map_err(|error| Failure(Rc::new(error))),
            Err(error) => Err(Failure(Rc::new(KjError::new(
                KjExceptionType::Failed,
                format!("the REPL server's task ended: {error}"),
            )))),
        }
    }
    .boxed_local()
    .shared()
}

/// Loads the config, with `watched` watching the files the load reads, claims what a server of it
/// would hold, `except` aside (the claim of a server it is to replace), and builds that server. A
/// JSG error if the config does not load, or another server holds what it would.
fn prepare(
    session: &Rc<Session>,
    factory_source: &ffi::ReplFactorySource,
    path: &str,
    const_name: Option<&str>,
    watched: Option<&dyn Watcher>,
    except: Option<&Claim>,
) -> Result<Prepared> {
    let words = match watched {
        Some(watched) => watched.load(path, const_name),
        None => session.loader.load(path, const_name),
    }
    .map_err(js_error)?;
    let claim = session.claim(path, exclusive_resources(factory_source, &words)?, except)?;
    // The server owns the factory for as long as it runs.
    let factory = ffi::repl_new_factory(factory_source, words)?;
    Ok(Prepared {
        server: workerd_server::in_process::new_in_process_server(factory),
        claim,
    })
}

/// Serves `server`, the config `path`'s, and hands it back with the warnings it reported. A JSG
/// error listing the problems if it doesn't start, having closed it.
async fn serve_or_close(path: &str, server: Box<InProcessServer>) -> Result<Started> {
    let failure = server.start().await.err();
    let mut errors = Vec::new();
    let mut warnings = Vec::new();
    for report in server.take_reports() {
        if report.error {
            errors.push(report.message);
        } else {
            warnings.push(report.message);
        }
    }
    if let Some(failure) = failure
        && errors.is_empty()
    {
        errors.push(failure.description().to_owned());
    }
    if errors.is_empty() {
        return Ok(Started { server, warnings });
    }
    // The config's errors are why the load failed, so a failure to close joins them rather than
    // taking their place.
    if let Err(error) = workerd_server::in_process::close_in_process_server(server).await {
        errors.push(format!(
            "Closing the server then failed: {}",
            error.description()
        ));
    }
    Err(js_error(format!(
        "Failed to load {path}:\n  {}",
        errors.join("\n  ")
    )))
}

/// What a server of the config `words` would hold that no other server may ([`Claims`]):
///
/// - The directory of each durable Durable Object namespace, as the server finds it: the path of
///   the worker's `localDisk` service from the working directory, then the namespace's
///   `uniqueKey`.
/// - The address of each UDP socket that names a port, as the config writes it.
fn exclusive_resources(
    factory_source: &ffi::ReplFactorySource,
    words: &[u64],
) -> Result<Vec<String>> {
    let bytes: Vec<u8> = words.iter().flat_map(|word| word.to_le_bytes()).collect();
    let message = capnp::serialize::read_message(
        bytes.as_slice(),
        *ReaderOptions::new().traversal_limit_in_words(None),
    )
    .map_err(capnp_error)?;
    let config = message.get_root::<config::Reader>().map_err(capnp_error)?;
    let services = config.get_services().map_err(capnp_error)?;
    let disk_path = |name: &str| -> Result<Option<String>> {
        for service in services {
            if text_bytes(service.get_name())? == name.as_bytes()
                && let Ok(service::Which::Disk(disk)) = service.which()
            {
                let disk = disk.map_err(capnp_error)?;
                if disk.has_path() {
                    return Ok(Some(lossy(text_bytes(disk.get_path())?)));
                }
            }
        }
        Ok(None)
    };

    let mut held = Vec::new();
    for service in services {
        let Ok(service::Which::Worker(worker)) = service.which() else {
            continue;
        };
        let worker = worker.map_err(capnp_error)?;
        let Ok(worker::durable_object_storage::Which::LocalDisk(disk)) =
            worker.get_durable_object_storage().which()
        else {
            continue;
        };
        let Some(path) = disk_path(&lossy(text_bytes(disk)?))? else {
            continue;
        };
        let Some(directory) = from_working_directory(factory_source, &path) else {
            continue;
        };
        for namespace in worker
            .get_durable_object_namespaces()
            .map_err(capnp_error)?
        {
            if let Ok(worker::durable_object_namespace::Which::UniqueKey(key)) = namespace.which() {
                held.push(format!(
                    "stores Durable Objects in {directory}/{}",
                    lossy(text_bytes(key)?)
                ));
            }
        }
    }
    for socket in config.get_sockets().map_err(capnp_error)? {
        if let Ok(socket::Which::Udp(_)) = socket.which()
            && socket.has_address()
        {
            let address = lossy(text_bytes(socket.get_address())?);
            if names_port(&address) {
                held.push(format!("listens for UDP datagrams on {address}"));
            }
        }
    }
    Ok(held)
}

/// `path`, a native path, from the working directory, as the server finds it: as KJ resolves it
/// against the current path of the session's filesystem (which follows `$PWD` when that is the
/// working directory). None if it is not one, which the server reports.
fn from_working_directory(factory_source: &ffi::ReplFactorySource, path: &str) -> Option<String> {
    ffi::repl_from_working_directory(factory_source, path)
        .ok()
        .map(lossy)
}

/// A text field's bytes, as C++ compares and copies them: without requiring UTF-8.
fn text_bytes(text: capnp::Result<capnp::text::Reader<'_>>) -> Result<Vec<u8>> {
    text.map(|text| text.as_bytes().to_vec())
        .map_err(capnp_error)
}

/// `bytes` as text, as JavaScript reads a C++ string: invalid UTF-8 becomes U+FFFD.
fn lossy(bytes: Vec<u8>) -> String {
    String::from_utf8(bytes)
        .unwrap_or_else(|error| String::from_utf8_lossy(error.as_bytes()).into_owned())
}

/// Whether the UDP socket address `address` names a port, rather than leaving the system to choose
/// one each time it is bound: whether it ends in a port other than 0, after a host, or after an
/// IPv6 address in brackets. A bare IPv6 address has colons of its own.
fn names_port(address: &str) -> bool {
    let mut host = address;
    if let Some(bracketed) = address.strip_prefix('[')
        && let Some((_, after)) = bracketed.split_once(']')
    {
        host = after;
        if !host.starts_with(':') {
            return false;
        }
    }
    match host.rsplit_once(':') {
        Some((before, port)) if !before.contains(':') => {
            // Port 0, however it is written, leaves the choice to the system.
            port.chars().any(|c| c != '0')
        }
        _ => false,
    }
}

/// A KJ exception with `message` that tunnels no JSG error: JavaScript sees an internal error, as
/// for a C++ exception.
fn internal_error(message: impl Display) -> KjError {
    KjError::new(KjExceptionType::Failed, message.to_string())
}

/// A JSG `Error` with `message`, as a KJ exception tunnels it to JavaScript.
fn js_error(message: impl Display) -> KjError {
    KjError::new(KjExceptionType::Failed, format!("jsg.Error: {message}"))
}

/// A JSG error's message without its type, for the console and for errors that report it, as C++
/// reads one: the message `jsg::tunneledErrorType()` (`jsg/exception.c++`) finds in
/// `description`, then, for a JSG error, what follows its type and ": ". `jsg.Error: text`,
/// `remote.jsg.Error: text` and `expected ...; jsg.Error: text` are "text"; any other description
/// is what is left of it once those prefixes are peeled. Rust JSG's `Error::from_kj_description()`
/// peels the same prefixes, but makes an error of them, which for any other description holds all
/// of it.
fn message_of(description: &str) -> &str {
    // What follows the first "; ", if there is one.
    fn past_delimiter(text: &str) -> Option<&str> {
        text.split_once("; ").map(|(_, rest)| rest)
    }
    fn jsg_error(text: &str) -> Option<&str> {
        text.strip_prefix("jsg.")
            .or_else(|| text.strip_prefix("jsg-internal."))
    }

    let mut message = description;
    while let Some(rest) = message.strip_prefix("remote exception: ") {
        message = rest;
    }
    while let Some(rest) = message.strip_prefix("remote.") {
        message = rest;
    }
    let error = if message.starts_with("expected ") {
        // A failed expectation: peel delimiters until one is followed by a JSG error.
        let mut found = None;
        while let Some(rest) = past_delimiter(message) {
            message = rest;
            if let Some(error) = jsg_error(message) {
                found = Some(error);
                break;
            }
        }
        found
    } else {
        // A "broken." prefix without a delimiter after it stays.
        while message.starts_with("broken.") {
            let Some(rest) = past_delimiter(message) else {
                break;
            };
            message = rest;
        }
        jsg_error(message)
    };
    let Some(error) = error else {
        return message;
    };
    // As JSG reads it: the type, then ": ".
    match error.split_once(':') {
        Some((_, text)) => text.trim_start_matches(' '),
        None => error,
    }
}

/// Writes a line to stderr, where the console writes its own messages.
fn print_line(line: &str) {
    eprintln!("{line}");
}

#[cfg(test)]
#[path = "server-test.rs"]
mod tests;
