// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Short-lived bucket credentials, kept fresh: Cloud Storage's access tokens
//! (`google_auth.rs`), AWS's temporary keys (`aws_auth.rs`) and Azure's
//! Entra ID tokens (`azure_auth.rs`). A `Source` says how to request a
//! credential; `Credentials` caches the one in use and requests the next.
//!
//! A bucket call never waits for a credential while the cached one is valid:
//! once it is due for replacement, a call starts one request for a new one
//! in the background, a task of its own that outlives the call, and goes on
//! with the current one. A request has 10 s for all of it, connecting and
//! the whole answer. A failed request is retried after a pause of 10 s,
//! doubling up to 30 s, and logged once per attempt. Only calls with no
//! valid credential wait, all for the same request. Before the first
//! credential, the request is retried: attempts start for up to 30 s and
//! each has its 10 s, so a first credential is given up on within about
//! 40 s. The credential endpoint of a new pod may refuse requests for its
//! first seconds. A source may say that it is not there at all, before a
//! request (`Source::check`) or by an answer (`Failure::retry`): a first
//! credential is then given up on at once, with the source's hint on how to
//! provide credentials.
//!
//! A credential the bucket refuses is dropped, and the next call requests
//! another, once, even during a pause after a failed request; a failure is
//! not retried but starts the usual pause. When a second credential is
//! refused within 10 s of that, bucket calls wait for the pause instead.

use std::future::Future;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::PoisonError;
use std::time::Duration;
use std::time::Instant;

use crate::Error;
use crate::Result;
use crate::client::encode;
use crate::http::Http;
use crate::http::Payload;

/// How long before its expiry a credential is replaced, at most: never later
/// than halfway through its lifetime.
const REFRESH_MARGIN: Duration = Duration::from_mins(5);
/// The longest lifetime a credential is taken to have, whatever it claims.
const MAX_LIFETIME: Duration = Duration::from_hours(24);
/// The most of an error answer's text that goes into a message.
pub const MAX_ERROR_TEXT: usize = 200;

/// Where credentials come from.
pub trait Source: Send + Sync + 'static {
    /// The credential: what signs or authorizes a bucket request.
    type Value: Clone + Send + Sync + 'static;

    /// What messages call a credential, such as "token".
    const NOUN: &'static str;

    /// Where credentials come from, as messages name it.
    fn describe(&self) -> String;

    /// How to provide credentials, for an error that finds none.
    fn hint(&self) -> &'static str;

    /// What identifies `value` to `Credentials::forget`: the credential a
    /// bucket refused, as the bucket client reports it.
    fn id(value: &Self::Value) -> &str;

    /// Before the requests for a first credential: an error when the source
    /// is certainly not there.
    fn check(&self) -> impl Future<Output = std::result::Result<(), String>> + Send {
        async { Ok(()) }
    }

    /// One request for a credential over `http`, of at most `timeout` from
    /// connecting to the end of the answer.
    fn fetch(
        &self,
        http: &Http,
        timeout: Duration,
    ) -> impl Future<Output = std::result::Result<Token<Self::Value>, Failure>> + Send;
}

/// How long credential requests and the pauses between them take.
#[derive(Clone, Copy, Debug)]
pub struct Timing {
    /// One request.
    pub attempt: Duration,
    /// How long requests for a first credential start, pauses included.
    pub budget: Duration,
    /// The first pause between those requests, doubling up to `max_pause`.
    pub pause: Duration,
    pub max_pause: Duration,
    /// The pause after a failed request before the next one may start,
    /// doubling up to `max_backoff`.
    pub backoff: Duration,
    pub max_backoff: Duration,
}

impl Default for Timing {
    fn default() -> Self {
        Self {
            attempt: Duration::from_secs(10),
            budget: Duration::from_secs(30),
            pause: Duration::from_millis(500),
            max_pause: Duration::from_secs(4),
            backoff: Duration::from_secs(10),
            max_backoff: Duration::from_secs(30),
        }
    }
}

/// Where credentials come from, and the one in use. Clones share both.
pub struct Credentials<S: Source> {
    shared: Arc<Shared<S>>,
}

impl<S: Source> Clone for Credentials<S> {
    fn clone(&self) -> Self {
        Self {
            shared: self.shared.clone(),
        }
    }
}

struct Shared<S: Source> {
    source: S,
    http: Http,
    timing: Timing,
    state: Mutex<State<S::Value>>,
    /// Counts the requests that ended, so that waiting calls wake.
    ended: tokio::sync::watch::Sender<u64>,
    #[cfg(test)]
    after_record: std::sync::OnceLock<AfterRecord<S>>,
}

/// Runs after a request recorded its answer, before its guard is dropped.
#[cfg(test)]
type AfterRecord<S> = Box<dyn Fn(&Arc<Shared<S>>) + Send + Sync>;

struct State<V> {
    token: Option<Token<V>>,
    /// A request for a credential is under way.
    requesting: bool,
    /// A request answered a credential once: a request after that, when
    /// there is none, replaces one rather than getting a first.
    had_token: bool,
    /// After a failed request, none starts before this.
    retry_at: Option<Instant>,
    /// The pause after the last failed request.
    backoff: Duration,
    /// What the last failed request answered.
    error: Option<String>,
    /// When a refused credential last cut a pause short.
    forced_at: Option<Instant>,
}

impl<V> Default for State<V> {
    fn default() -> Self {
        Self {
            token: None,
            requesting: false,
            had_token: false,
            retry_at: None,
            backoff: Duration::ZERO,
            error: None,
            forced_at: None,
        }
    }
}

/// A failed credential request.
pub struct Failure {
    pub text: String,
    /// Another request may answer differently; `false` for an answer that
    /// says the source is not there.
    pub retry: bool,
}

impl From<String> for Failure {
    fn from(text: String) -> Self {
        Self { text, retry: true }
    }
}

/// Ends its request when dropped, as failed unless it recorded an answer
/// (`recorded`), and wakes the calls waiting for it. Once the answer is
/// recorded, another request may have started: that one is left be.
struct Ending<S: Source> {
    shared: Arc<Shared<S>>,
    recorded: bool,
}

impl<S: Source> Drop for Ending<S> {
    fn drop(&mut self) {
        let shared = &self.shared;
        if !self.recorded {
            let error = "the request ended without an answer".to_owned();
            shared.record(&mut shared.lock(), Err(error));
        }
        shared.ended.send_modify(|n| *n += 1);
    }
}

/// A credential and when it is due to be replaced.
#[derive(Clone)]
pub struct Token<V> {
    pub value: V,
    pub refresh_at: Instant,
    pub expires_at: Instant,
}

impl<V> std::fmt::Debug for Token<V> {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("Token")
            .field("value", &"<redacted>")
            .field("refresh_at", &self.refresh_at)
            .field("expires_at", &self.expires_at)
            .finish()
    }
}

impl<V> Token<V> {
    /// A credential answered at `now` that is valid for `lifetime`, at most
    /// `MAX_LIFETIME`.
    pub fn new(value: V, now: Instant, lifetime: Duration) -> Self {
        let lifetime = lifetime.min(MAX_LIFETIME);
        let early = lifetime.saturating_sub(REFRESH_MARGIN).max(lifetime / 2);
        Self {
            value,
            refresh_at: now + early,
            expires_at: now + lifetime,
        }
    }
}

impl<S: Source> Credentials<S> {
    /// The credentials of `source`, requested over `http`.
    pub fn new(source: S, http: Http) -> Self {
        Self::over(source, http, Timing::default())
    }

    pub fn over(source: S, http: Http, timing: Timing) -> Self {
        Self {
            shared: Arc::new(Shared {
                source,
                http,
                timing,
                state: Mutex::default(),
                ended: tokio::sync::watch::Sender::new(0),
                #[cfg(test)]
                after_record: std::sync::OnceLock::new(),
            }),
        }
    }

    /// A valid credential. While the cached one is valid, at once; else once
    /// the request under way, which this may start, has ended.
    pub async fn token(&self) -> Result<S::Value> {
        let mut ended = self.shared.ended.subscribe();
        loop {
            if let Some(answer) = self.shared.poll() {
                return answer.map_err(|e| self.shared.error(&e));
            }
            if ended.changed().await.is_err() {
                let detail = format!("the {} request was dropped", S::NOUN);
                return Err(self.shared.error(&detail));
            }
        }
    }

    /// Drops the credential that `id` identifies (`Source::id`), which the
    /// bucket refused, unless it was replaced already, and lets a request for
    /// another start at once, unless one did for a refusal within the last
    /// `timing.backoff`. Answers whether to retry the call: whether the
    /// credential can have a replacement without a pause.
    pub fn forget(&self, id: &str) -> bool {
        let backoff = self.shared.timing.backoff;
        let now = Instant::now();
        let mut state = self.shared.lock();
        if state.token.as_ref().is_some_and(|t| S::id(&t.value) == id) {
            state.token = None;
            match state.forced_at.map(|at| at + backoff) {
                Some(until) if now < until => {
                    state.retry_at = Some(state.retry_at.map_or(until, |at| at.max(until)));
                    state.error = Some(format!(
                        "the bucket refused two {}s within {} s",
                        S::NOUN,
                        backoff.as_secs()
                    ));
                }
                _ => {
                    state.forced_at = Some(now);
                    state.retry_at = None;
                }
            }
        }
        state.token.is_some() || state.requesting || state.retry_at.is_none_or(|at| now >= at)
    }

    /// Where credentials come from, as messages name it.
    #[cfg(test)]
    pub fn describe(&self) -> String {
        self.shared.source.describe()
    }
}

impl<S: Source> Shared<S> {
    fn lock(&self) -> std::sync::MutexGuard<'_, State<S::Value>> {
        self.state.lock().unwrap_or_else(PoisonError::into_inner)
    }

    /// A valid credential, or the error of the last request when none is
    /// valid and none may start yet, or `None` to wait for the request under
    /// way. Starts a request when one is due.
    fn poll(self: &Arc<Self>) -> Option<std::result::Result<S::Value, String>> {
        let now = Instant::now();
        let mut state = self.lock();
        let may_start = !state.requesting && state.retry_at.is_none_or(|at| now >= at);
        if let Some(token) = state.token.as_ref().filter(|t| now < t.expires_at) {
            let value = token.value.clone();
            if now >= token.refresh_at && may_start {
                state.requesting = true;
                tokio::spawn(self.clone().request(false));
            }
            return Some(Ok(value));
        }
        if may_start {
            state.requesting = true;
            let first = !state.had_token && state.error.is_none();
            tokio::spawn(self.clone().request(first));
            return None;
        }
        if state.requesting {
            return None;
        }
        Some(Err(state.error.clone().unwrap_or_default()))
    }

    /// One request for a credential, or with `first` the requests for a
    /// first one; records what it got and wakes the waiting calls. A request
    /// that ends without an answer, by a panic or by its task being dropped,
    /// counts as a failed one.
    async fn request(self: Arc<Self>, first: bool) {
        let mut ending = Ending {
            shared: self.clone(),
            recorded: false,
        };
        let got = if first {
            self.first_token().await
        } else {
            self.fetch(self.timing.attempt).await.map_err(|f| f.text)
        };
        self.record(&mut self.lock(), got);
        ending.recorded = true;
        #[cfg(test)]
        if let Some(hook) = self.after_record.get() {
            hook(&self);
        }
        drop(ending);
    }

    /// Records the end of the request under way.
    fn record(
        &self,
        state: &mut State<S::Value>,
        got: std::result::Result<Token<S::Value>, String>,
    ) {
        state.requesting = false;
        let error = match got {
            Ok(token) => {
                state.token = Some(token);
                state.had_token = true;
                state.retry_at = None;
                state.backoff = Duration::ZERO;
                state.error = None;
                return;
            }
            Err(error) => error,
        };
        let now = Instant::now();
        let backoff = if state.backoff.is_zero() {
            self.timing.backoff
        } else {
            (state.backoff * 2).min(self.timing.max_backoff)
        };
        state.backoff = backoff;
        state.retry_at = Some(now + backoff);
        let valid = state.token.as_ref().filter(|t| now < t.expires_at);
        let (noun, what) = (S::NOUN, self.source.describe());
        if let Some(token) = valid {
            tracing::warn!(
                "cluster: a {noun} from {what}: {error}; the current one expires in {} s; next \
                 attempt in {} s",
                (token.expires_at - now).as_secs(),
                backoff.as_secs()
            );
        } else {
            tracing::warn!(
                "cluster: a {noun} from {what}: {error}; next attempt in {} s",
                backoff.as_secs()
            );
        }
        state.error = Some(error);
    }

    /// Requests a credential until one is had or `timing.budget` is spent:
    /// no request starts after that, but each has all of `timing.attempt`,
    /// so that the error is that of a whole request. An answer saying that
    /// the source is not there ends the requests at once.
    async fn first_token(&self) -> std::result::Result<Token<S::Value>, String> {
        self.source.check().await?;
        let start = Instant::now();
        let deadline = start + self.timing.budget;
        let mut pause = self.timing.pause;
        let mut attempts = 0;
        loop {
            attempts += 1;
            let error = match self.fetch(self.timing.attempt).await {
                Ok(token) => return Ok(token),
                Err(Failure { text, retry: false }) => {
                    let hint = self.source.hint();
                    return Err(format!("no credentials found: {text}. {hint}"));
                }
                Err(Failure { text, .. }) => text,
            };
            if Instant::now() + pause >= deadline {
                let spent = start.elapsed().as_secs_f64();
                return Err(format!("{error} ({attempts} attempts in {spent:.1} s)"));
            }
            tokio::time::sleep(pause).await;
            pause = (pause * 2).min(self.timing.max_pause);
        }
    }

    /// One credential request, of at most `timeout` from connecting to the
    /// end of the answer.
    async fn fetch(&self, timeout: Duration) -> std::result::Result<Token<S::Value>, Failure> {
        tokio::time::timeout(timeout, self.source.fetch(&self.http, timeout))
            .await
            .unwrap_or_else(|_| {
                let timeout = timeout.as_secs_f64();
                Err(format!("no answer within {timeout:.1} s").into())
            })
    }

    fn error(&self, detail: &str) -> Error {
        let (noun, what) = (S::NOUN, self.source.describe());
        Error::Http(format!("{noun} from {what}: {detail}"))
    }
}

/// The body of a source's 200 answer to a `GET` of `url`, or with `form`
/// a `POST` of it (`form_body`), with `headers`, within `timeout`. Any
/// other answer fails, with its status and what `detail` reads in its body.
pub async fn fetch_answer(
    http: &Http,
    url: &str,
    headers: Vec<String>,
    form: Option<String>,
    timeout: Duration,
    detail: impl FnOnce(&[u8]) -> String,
) -> std::result::Result<Vec<u8>, Failure> {
    let (method, headers, body) = match form {
        Some(form) => {
            let mut headers = headers;
            headers.extend(["content-type", "application/x-www-form-urlencoded"].map(String::from));
            ("POST", headers, form.into_bytes())
        }
        None => ("GET", headers, Vec::new()),
    };
    let body = Payload::Bytes(body.into());
    let response = http
        .send(
            method.into(),
            url.to_owned(),
            headers,
            body,
            None,
            (timeout, timeout),
        )
        .await
        .map_err(|error| error.message)?;
    if response.status != 200 {
        let text = format!("{} {}", response.status, detail(&response.body));
        return Err(text.trim_end().to_owned().into());
    }
    Ok(response.body)
}

/// A credential request's `application/x-www-form-urlencoded` body.
pub fn form_body(fields: &[(&str, &str)]) -> String {
    let fields = fields
        .iter()
        .map(|(name, value)| format!("{}={}", encode(name, true), encode(value, true)));
    fields.collect::<Vec<_>>().join("&")
}

/// An error answer's `text` as a message may hold it: without `secret`,
/// the request's credential, should the endpoint echo it, and without
/// control characters, such as the line breaks of Entra ID's descriptions
/// or a terminal's escapes; at most `MAX_ERROR_TEXT` characters.
pub fn scrubbed(text: &str, secret: Option<&str>) -> String {
    let text = match secret.filter(|secret| !secret.is_empty()) {
        Some(secret) => text.replace(secret, "<redacted>"),
        None => text.to_owned(),
    };
    text.chars()
        .filter(|c| !c.is_control())
        .take(MAX_ERROR_TEXT)
        .collect()
}

#[cfg(test)]
#[path = "refresh-test.rs"]
pub mod tests;
