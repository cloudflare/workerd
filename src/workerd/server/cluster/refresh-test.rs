// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The cache's tests, over a scripted `TestSource`, and helpers that the
//! tests of each source share.

use std::collections::VecDeque;

use tokio::task::JoinSet;

use super::*;

pub fn runtime() -> tokio::runtime::Runtime {
    tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap()
}

/// Answers in place of a credential endpoint.
type TestEndpoint = Arc<
    dyn Fn() -> futures::future::BoxFuture<'static, std::result::Result<Token<String>, String>>
        + Send
        + Sync,
>;

/// Credentials from a `TestEndpoint`: tokens, as messages call them.
struct TestSource(TestEndpoint);

type Test = Credentials<TestSource>;

impl Source for TestSource {
    type Value = String;
    const NOUN: &'static str = "token";

    fn describe(&self) -> String {
        "test endpoint".into()
    }

    fn hint(&self) -> &'static str {
        "Give the test an endpoint"
    }

    fn id(value: &String) -> &str {
        value
    }

    async fn fetch(&self, _: &Http, _: Duration) -> std::result::Result<Token<String>, Failure> {
        Ok((self.0)().await?)
    }
}

/// What a scripted token endpoint does with a request.
#[derive(Clone, Copy, Debug)]
enum Step {
    /// Never answers.
    Stall,
    /// Answers after `Script::open`.
    Gated,
    /// An error.
    Fail,
    /// A token, `t<n>` for the endpoint's `n`th request.
    Token,
    Panic,
}

/// A token endpoint that takes `steps` in turn, then `rest` for every
/// request after; it counts the requests.
struct Script {
    steps: Mutex<VecDeque<Step>>,
    rest: Step,
    requests: Mutex<usize>,
    gate: tokio::sync::Semaphore,
}

impl Script {
    fn requests(&self) -> usize {
        *self.requests.lock().unwrap()
    }

    /// Lets one request at `Step::Gated` answer.
    fn open(&self) {
        self.gate.add_permits(1);
    }
}

fn scripted(steps: &[Step], rest: Step, timing: Timing) -> (Test, Arc<Script>) {
    let script = Arc::new(Script {
        steps: Mutex::new(steps.iter().copied().collect()),
        rest,
        requests: Mutex::new(0),
        gate: tokio::sync::Semaphore::new(0),
    });
    let endpoint = script.clone();
    let answer: TestEndpoint = Arc::new(move || {
        let script = endpoint.clone();
        let n = {
            let mut requests = script.requests.lock().unwrap();
            *requests += 1;
            *requests
        };
        let step = script
            .steps
            .lock()
            .unwrap()
            .pop_front()
            .unwrap_or(script.rest);
        Box::pin(async move {
            match step {
                Step::Stall => std::future::pending().await,
                Step::Gated => script.gate.acquire().await.unwrap().forget(),
                Step::Fail => return Err(format!("refused request {n}")),
                Step::Token => {}
                Step::Panic => panic!("request {n} panics"),
            }
            Ok(Token::new(
                format!("t{n}"),
                Instant::now(),
                Duration::from_hours(1),
            ))
        })
    });
    let credentials = Credentials::over(TestSource(answer), Http::new().unwrap(), timing);
    (credentials, script)
}

/// Pauses no test waits through: what a test checks happens before them,
/// or is made to by setting `State::retry_at`.
pub fn patient() -> Timing {
    Timing {
        attempt: Duration::from_hours(1),
        budget: Duration::from_hours(1),
        pause: Duration::from_millis(1),
        max_pause: Duration::from_millis(1),
        backoff: Duration::from_hours(1),
        max_backoff: Duration::from_hours(3),
    }
}

/// Caches `token`, as a request that answered it would.
fn seed<S: Source>(credentials: &Credentials<S>, token: Token<S::Value>) {
    let mut state = credentials.shared.lock();
    state.token = Some(token);
    state.had_token = true;
}

/// Caches `value`, valid for an hour and due for replacement.
pub fn cache_due<S: Source<Value = String>>(credentials: &Credentials<S>, value: &str) {
    let now = Instant::now();
    seed(
        credentials,
        Token {
            value: value.into(),
            refresh_at: now,
            expires_at: now + Duration::from_hours(1),
        },
    );
}

/// Ends the pause after the last failed request.
pub fn end_pause<S: Source>(credentials: &Credentials<S>) {
    credentials.shared.lock().retry_at = Some(Instant::now());
}

/// A real-time limit for what a test waits for, generous enough for a
/// loaded machine.
pub const PATIENCE: Duration = Duration::from_secs(20);

/// `count` concurrent calls for a token, each of which must answer within
/// `deadline`.
pub async fn tokens<S: Source<Value = String>>(
    credentials: &Credentials<S>,
    count: usize,
    deadline: Duration,
) -> Vec<Result<String>> {
    let mut calls = JoinSet::new();
    for _ in 0..count {
        let credentials = credentials.clone();
        calls.spawn(async move { tokio::time::timeout(deadline, credentials.token()).await });
    }
    let mut answers = Vec::new();
    while let Some(answer) = calls.join_next().await {
        answers.push(answer.unwrap().expect("a call outlasted its deadline"));
    }
    answers
}

fn values(answers: Vec<Result<String>>) -> Vec<String> {
    answers.into_iter().map(Result::unwrap).collect()
}

/// Waits for `done`, for at most `PATIENCE`.
pub async fn until(what: &str, done: impl Fn() -> bool) {
    let start = Instant::now();
    while !done() {
        assert!(start.elapsed() < PATIENCE, "waited too long for {what}");
        tokio::time::sleep(Duration::from_millis(5)).await;
    }
}

/// Waits until `count` calls wait for the request under way.
async fn until_waiting<S: Source>(credentials: &Credentials<S>, count: usize) {
    let ended = &credentials.shared.ended;
    until("the calls to wait", || ended.receiver_count() == count).await;
}

pub fn requesting<S: Source>(credentials: &Credentials<S>) -> bool {
    credentials.shared.lock().requesting
}

/// What the last failed request answered.
pub fn last_error<S: Source>(credentials: &Credentials<S>) -> Option<String> {
    credentials.shared.lock().error.clone()
}

#[test]
fn a_valid_token_is_answered_while_its_replacement_stalls() {
    runtime().block_on(async {
        let (credentials, script) = scripted(&[], Step::Stall, patient());
        cache_due(&credentials, "old");
        // Within the 4 s a lease renewal has, while the request stalls.
        let deadline = Duration::from_secs(2);
        let answers = values(tokens(&credentials, 20, deadline).await);
        assert!(answers.iter().all(|t| t == "old"), "{answers:?}");
        assert!(requesting(&credentials));
        assert_eq!(script.requests(), 1);
    });
}

#[test]
fn a_failed_replacement_pauses_before_the_next() {
    runtime().block_on(async {
        let (credentials, script) = scripted(&[], Step::Fail, patient());
        cache_due(&credentials, "old");
        assert_eq!(credentials.token().await.unwrap(), "old");
        until("the request to fail", || !requesting(&credentials)).await;
        // Calls go on with the valid token and start no request until the
        // pause after the failure is over.
        let answers = values(tokens(&credentials, 20, PATIENCE).await);
        assert!(answers.iter().all(|t| t == "old"), "{answers:?}");
        assert!(!requesting(&credentials));
        assert_eq!(script.requests(), 1);
        assert_eq!(credentials.shared.lock().backoff, Duration::from_hours(1));
        assert_eq!(
            credentials.shared.lock().error.as_deref(),
            Some("refused request 1")
        );
        // After it, one call starts the next request; the pause doubles.
        end_pause(&credentials);
        assert_eq!(credentials.token().await.unwrap(), "old");
        until("the request to fail", || !requesting(&credentials)).await;
        assert_eq!(script.requests(), 2);
        assert_eq!(credentials.shared.lock().backoff, Duration::from_hours(2));
        end_pause(&credentials);
        credentials.token().await.unwrap();
        until("the request to fail", || !requesting(&credentials)).await;
        assert_eq!(credentials.shared.lock().backoff, Duration::from_hours(3));
    });
}

#[test]
fn a_request_outlives_the_call_that_started_it() {
    runtime().block_on(async {
        // A replacement, started by a call that is answered at once.
        let (refreshed, first) = scripted(&[], Step::Gated, patient());
        cache_due(&refreshed, "old");
        assert_eq!(refreshed.token().await.unwrap(), "old");
        // A first token, for a call that gives up waiting for it.
        let (abandoned, second) = scripted(&[], Step::Gated, patient());
        let call = tokio::time::timeout(Duration::from_millis(10), abandoned.token());
        assert!(call.await.is_err());
        first.open();
        second.open();
        for credentials in [&refreshed, &abandoned] {
            until("the token", || !requesting(credentials)).await;
            assert_eq!(credentials.token().await.unwrap(), "t1");
        }
        assert_eq!((first.requests(), second.requests()), (1, 1));
    });
}

#[test]
fn calls_without_a_token_share_one_request() {
    runtime().block_on(async {
        let (credentials, script) = scripted(&[], Step::Gated, patient());
        let calls = tokio::spawn({
            let credentials = credentials.clone();
            async move { tokens(&credentials, 20, PATIENCE).await }
        });
        until_waiting(&credentials, 20).await;
        script.open();
        let answers = values(calls.await.unwrap());
        assert!(answers.iter().all(|t| t == "t1"), "{answers:?}");
        assert_eq!(script.requests(), 1);
        // An expired token is waited for as well.
        let now = Instant::now();
        seed(
            &credentials,
            Token {
                value: "old".into(),
                refresh_at: now,
                expires_at: now,
            },
        );
        let calls = tokio::spawn({
            let credentials = credentials.clone();
            async move { tokens(&credentials, 20, PATIENCE).await }
        });
        until_waiting(&credentials, 20).await;
        script.open();
        let answers = values(calls.await.unwrap());
        assert!(answers.iter().all(|t| t == "t2"), "{answers:?}");
        assert_eq!(script.requests(), 2);
    });
}

#[test]
fn a_first_token_is_retried_until_one_is_had() {
    runtime().block_on(async {
        let timing = Timing {
            attempt: Duration::from_millis(50),
            ..patient()
        };
        let script = [Step::Fail, Step::Stall, Step::Fail];
        let (credentials, script) = scripted(&script, Step::Token, timing);
        let answers = values(tokens(&credentials, 10, PATIENCE).await);
        assert!(answers.iter().all(|t| t == "t4"), "{answers:?}");
        assert_eq!(script.requests(), 4);
    });
}

#[test]
fn a_first_token_is_given_up_on() {
    runtime().block_on(async {
        let timing = Timing {
            budget: Duration::from_millis(200),
            pause: Duration::from_millis(10),
            max_pause: Duration::from_millis(20),
            ..patient()
        };
        let (credentials, script) = scripted(&[], Step::Fail, timing);
        let Ok(Err(Error::Http(message))) =
            tokio::time::timeout(PATIENCE, credentials.token()).await
        else {
            panic!("expected an error");
        };
        let attempts = script.requests();
        assert!(attempts >= 2, "{attempts} attempts");
        let prefix = format!(
            "token from test endpoint: refused request {attempts} ({attempts} attempts in "
        );
        assert!(message.starts_with(&prefix), "{message}");
        // Until the pause after that is over, calls fail the same way, at once.
        let Err(Error::Http(again)) = credentials.token().await else {
            panic!("expected an error");
        };
        assert_eq!(again, message);
        assert_eq!(script.requests(), attempts);
    });
}

#[test]
fn a_failed_replacement_of_an_expired_token_is_one_request() {
    runtime().block_on(async {
        let (credentials, script) = scripted(&[], Step::Fail, patient());
        let now = Instant::now();
        seed(
            &credentials,
            Token {
                value: "old".into(),
                refresh_at: now,
                expires_at: now,
            },
        );
        let Err(Error::Http(message)) = credentials.token().await else {
            panic!("expected an error");
        };
        assert_eq!(message, "token from test endpoint: refused request 1");
        assert_eq!(script.requests(), 1);
    });
}

#[test]
fn a_refused_token_is_replaced_despite_a_pause() {
    runtime().block_on(async {
        let (credentials, script) = scripted(&[Step::Fail], Step::Token, patient());
        cache_due(&credentials, "old");
        assert_eq!(credentials.token().await.unwrap(), "old");
        until("the request to fail", || !requesting(&credentials)).await;
        // During the pause after that, the bucket refuses the valid token:
        // calls that held it share one request for another.
        let mut calls = JoinSet::new();
        for _ in 0..20 {
            let credentials = credentials.clone();
            calls.spawn(async move {
                assert!(credentials.forget("old"));
                credentials.token().await.unwrap()
            });
        }
        while let Some(token) = calls.join_next().await {
            assert_eq!(token.unwrap(), "t2");
        }
        assert_eq!(script.requests(), 2);
        // A second refusal soon after waits out a pause: no call retries.
        assert!(!credentials.forget("t2"));
        let Err(Error::Http(message)) = credentials.token().await else {
            panic!("expected an error");
        };
        assert_eq!(
            message,
            "token from test endpoint: the bucket refused two tokens within 3600 s"
        );
        assert_eq!(script.requests(), 2);
        // After the pause, one request.
        end_pause(&credentials);
        assert_eq!(credentials.token().await.unwrap(), "t3");
    });
}

#[test]
fn a_replacement_for_a_refused_token_is_one_request() {
    runtime().block_on(async {
        let (credentials, script) = scripted(&[Step::Token, Step::Fail], Step::Token, patient());
        assert_eq!(credentials.token().await.unwrap(), "t1");
        // Not a first token: no retries, but the usual pause after a failure.
        assert!(credentials.forget("t1"));
        let Err(Error::Http(message)) = credentials.token().await else {
            panic!("expected an error");
        };
        assert_eq!(message, "token from test endpoint: refused request 2");
        assert_eq!(script.requests(), 2);
        end_pause(&credentials);
        assert_eq!(credentials.token().await.unwrap(), "t3");
    });
}

#[test]
fn a_refused_token_is_forgotten_unless_replaced() {
    let (credentials, script) = scripted(&[], Step::Token, patient());
    let token = Token::new("current".into(), Instant::now(), Duration::from_mins(1));
    seed(&credentials, token);
    assert!(credentials.forget("older"));
    assert!(credentials.shared.lock().token.is_some());
    assert!(credentials.forget("current"));
    assert!(credentials.shared.lock().token.is_none());
    assert_eq!(script.requests(), 0);
}

#[test]
fn a_request_that_panics_fails_its_calls() {
    runtime().block_on(async {
        let (credentials, script) = scripted(&[Step::Panic], Step::Token, patient());
        let answers = tokens(&credentials, 5, PATIENCE).await;
        for answer in answers {
            let Err(Error::Http(message)) = answer else {
                panic!("expected an error");
            };
            assert_eq!(
                message,
                "token from test endpoint: the request ended without an answer"
            );
        }
        assert!(!requesting(&credentials));
        end_pause(&credentials);
        assert_eq!(credentials.token().await.unwrap(), "t2");
        assert_eq!(script.requests(), 2);
    });
}

#[test]
fn a_request_ends_only_itself() {
    runtime().block_on(async {
        let (credentials, script) = scripted(&[Step::Token], Step::Stall, patient());
        cache_due(&credentials, "t0");
        // Once the replacement is recorded, and before the request that got
        // it is done, the bucket refuses it and a call starts another.
        let hook: AfterRecord<TestSource> = Box::new(|shared| {
            let refused = Credentials {
                shared: shared.clone(),
            };
            assert!(refused.forget("t1"));
            assert!(shared.poll().is_none());
        });
        assert!(credentials.shared.after_record.set(hook).is_ok());
        let mut ended = credentials.shared.ended.subscribe();
        assert_eq!(credentials.token().await.unwrap(), "t0");
        tokio::time::timeout(PATIENCE, ended.changed())
            .await
            .unwrap()
            .unwrap();
        // The first request's end leaves the second under way, without an
        // error or a pause.
        assert_eq!(script.requests(), 2);
        assert!(requesting(&credentials));
        let state = credentials.shared.lock();
        let (error, retry_at, backoff) = (state.error.clone(), state.retry_at, state.backoff);
        drop(state);
        assert_eq!((error, retry_at, backoff), (None, None, Duration::ZERO));
    });
}

#[test]
fn error_text_is_scrubbed() {
    // Never the request's credential, should the endpoint echo it; an empty
    // one is no credential.
    assert_eq!(
        scrubbed("bad sa.jwt here", Some("sa.jwt")),
        "bad <redacted> here"
    );
    assert_eq!(scrubbed("bad", Some("")), "bad");
    // No control characters, which could forge or garble a log line, such
    // as the line breaks of Entra ID's descriptions or a terminal's escapes.
    assert_eq!(scrubbed("a\r\nb\u{1b}[2K\tc", None), "ab[2Kc");
    let long = "x".repeat(10_000);
    assert_eq!(scrubbed(&long, None).chars().count(), MAX_ERROR_TEXT);
}
