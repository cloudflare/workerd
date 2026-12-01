// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Tests the rewriter and token handles as the facade drives them: with writeAsync() and
// endAsync(), which run lol-html on a fiber, in the requests of a real worker.

#include <workerd/api/html-rewriter/ffi.rs.h>
#include <workerd/io/compatibility-date.capnp.h>
#include <workerd/rust/jsg/ffi-inl.h>
#include <workerd/tests/test-fixture.h>

#include <capnp/message.h>
#include <kj/test.h>

namespace workerd::api::html_rewriter::test {
namespace {

// `rewriter(ons, docs, sink, encoding, streams)` creates a rewriter with the handlers of `on()`
// calls, `[selector, handlers]`, and of `onDocument()` calls, `handlers`, for a document in
// `encoding`; `sink` gets the output the dispatcher takes before each handler, as a string, and
// `streams[id](sink)` writes the streaming content numbered `id`. A handler gets the token's
// handle and `endTags`, an array of the end tag handlers that `onEndTag(index)` refers to.
// `rewrite(chunks, ons, docs, encoding, streams)` rewrites the document written in `chunks`, and
// returns a promise for the output: what the dispatcher takes before each handler, and what the
// calls return after the last. `log` collects what the tests read, `error(f)` returns the message
// of what `f` throws, `rejection(f)` a promise for that of what the promise `f` returns rejects
// with, and `enc` and `dec` convert between Latin-1 strings and bytes.
constexpr kj::StringPtr PRELUDE = R"(
const enc = (s) => Uint8Array.from(s, (c) => c.charCodeAt(0));
const dec = (b) => (b === undefined ? '' : String.fromCharCode(...b));
const names = ['element', 'comments', 'text', 'doctype', 'comments', 'text', 'end'];
const log = [];
function rewriter(ons, docs = [], sink = () => {}, encoding = 'utf-8', streams = []) {
  const endTags = [];
  const element = ons.map(([selector, h]) => ({
    selector: utils.parseSelector(selector),
    element: !!h.element, comments: !!h.comments, text: !!h.text,
  }));
  const document = docs.map((h) => ({
    doctype: !!h.doctype, comments: !!h.comments, text: !!h.text, end: !!h.end,
  }));
  const handle = utils.newRewriter(element, document, encoding, (kind, id, token) => {
    sink(dec(handle.takeOutput()));
    if (kind === 7) return endTags[id](token);
    if (kind === 8) return streams[id](token);
    return (kind < 3 ? ons[id][1] : docs[id])[names[kind]](token, endTags);
  });
  return handle;
}
async function rewrite(chunks, ons = [], docs = [], encoding = 'utf-8', streams = []) {
  let out = '';
  const rw = rewriter(ons, docs, (s) => { out += s; }, encoding, streams);
  // The dispatcher appends to `out` during each call, so read it after the call.
  for (const chunk of [].concat(chunks)) {
    const written = dec(await rw.writeAsync(enc(chunk)));
    out += written;
  }
  const ended = dec(await rw.endAsync());
  return out + ended;
}
function error(f) {
  try { f(); } catch (e) { return `${e.name}: ${e.message}`; }
  return 'no error';
}
async function rejection(f) {
  try { await f(); } catch (e) { return `${e.name}: ${e.message}`; }
  return 'no error';
}
)"_kj;

// The key of the async context frame value that `runInFrame()` sets and `frameValue()` reads.
const kj::Arc<jsg::AsyncContextFrame::StorageKey>& frameKey() {
  static const auto key = kj::arc<jsg::AsyncContextFrame::StorageKey>();
  return key;
}

// runInFrame(value, f): calls `f` in a new async context frame with `value`, and returns what it
// returns.
void runInFrame(const v8::FunctionCallbackInfo<v8::Value>& info) {
  auto& js = jsg::Lock::from(info.GetIsolate());
  jsg::AsyncContextFrame::StorageScope scope(js, frameKey().addRef(), js.v8Ref(info[0]));
  v8::Local<v8::Value> result;
  if (info[1]
          .As<v8::Function>()
          ->Call(js.v8Context(), js.v8Undefined(), 0, nullptr)
          .ToLocal(&result)) {
    info.GetReturnValue().Set(result);
  }
}

// frameValue(): the value of the current async context frame, or "none".
void frameValue(const v8::FunctionCallbackInfo<v8::Value>& info) {
  auto& js = jsg::Lock::from(info.GetIsolate());
  KJ_IF_SOME(frame, jsg::AsyncContextFrame::current(js)) {
    KJ_IF_SOME(value, frame.get(*frameKey())) {
      info.GetReturnValue().Set(value.getHandle(js));
      return;
    }
  }
  info.GetReturnValue().Set(v8::Local<v8::Value>(js.str("none"_kj)));
}

v8::Local<v8::Value> runScript(const TestFixture::Environment& env, kj::StringPtr source) {
  auto v8Context = env.isolate->GetCurrentContext();
  auto script =
      jsg::check(v8::Script::Compile(v8Context, v8::Local<v8::String>(env.js.str(source))));
  return jsg::check(script->Run(v8Context));
}

// Runs `source`, a script, in `request`, and returns its value as a string.
kj::String runIn(TestFixture& fixture, IoContext::IncomingRequest& request, kj::StringPtr source) {
  kj::String value;
  fixture.enterContext(request, [&](const TestFixture::Environment& env) {
    value = env.js.toString(jsg::JsValue(runScript(env, source)));
  });
  return value;
}

// Runs `source` in a request of its own. A request whose last pending event completes is aborted
// as hung once the thread is idle, so a test reads, and continues, in requests of their own.
kj::String evaluate(TestFixture& fixture, kj::StringPtr source) {
  auto request = fixture.newIncomingRequest();
  auto value = runIn(fixture, *request, source);
  fixture.drainAndDestroy(kj::mv(request));
  return value;
}

// Defines `utils`, the HtmlRewriterUtils class, `runInFrame()`, `frameValue()`, and the globals of
// PRELUDE.
void setUp(TestFixture& fixture) {
  auto request = fixture.newIncomingRequest();
  fixture.enterContext(*request, [&](const TestFixture::Environment& env) {
    auto context = env.isolate->GetCurrentContext();
    auto define = [&](kj::StringPtr name, v8::Local<v8::Value> value) {
      KJ_ASSERT(jsg::check(
          context->Global()->Set(context, v8::Local<v8::Value>(env.js.str(name)), value)));
    };
    define(
        "utils"_kj, jsg::check(rust::jsg::maybe_local_from_ffi<v8::Value>(new_utils(env.isolate))));
    define("runInFrame"_kj, jsg::check(v8::Function::New(context, runInFrame)));
    define("frameValue"_kj, jsg::check(v8::Function::New(context, frameValue)));
    runScript(env, PRELUDE);
  });
  fixture.drainAndDestroy(kj::mv(request));
}

// Runs `body`, the body of an async function, in a request of its own until the event loop is
// idle, and returns what the function's promise settled with, as a string: its value, or
// `threw <name>: <message>`.
kj::String settle(TestFixture& fixture, kj::StringPtr body) {
  auto request = fixture.newIncomingRequest();
  runIn(fixture, *request,
      kj::str("var settled = 'unsettled';\n(async () => {\n", body, "\n})().then(\n",
          "  (v) => { settled = String(v); },\n",
          "  (e) => { settled = `threw ${e.name}: ${e.message}`; });\n"));
  fixture.pollEventLoop();
  fixture.drainAndDestroy(kj::mv(request));
  return evaluate(fixture, "settled");
}

KJ_TEST("a document passes through without handlers") {
  TestFixture fixture;
  setUp(fixture);
  KJ_EXPECT(settle(fixture, "return rewrite(['<!doctype html><p cl', 'ass=a>hi</p><!-- c -->'])") ==
      "<!doctype html><p class=a>hi</p><!-- c -->");
}

KJ_TEST("element handles rewrite the element") {
  TestFixture fixture;
  setUp(fixture);
  KJ_EXPECT(settle(fixture, R"(
    return rewrite('<div><p a=1>x</p></div>', [['p', { element(el) {
      el.setAttribute('b', '2');
      el.removeAttribute('a');
      el.before('<i>', false);
      el.after('<i>', true);
      el.prepend('[', false);
      el.append(']', false);
      el.setTagName('span');
    } }]]);
  )") == "<div>&lt;i&gt;<span b=\"2\">[x]</span><i></div>");
  KJ_EXPECT(settle(fixture, R"(
    let n = -1;
    return rewrite('<p>a</p><p>b</p><p>c</p>', [['p', { element(el) {
      if (el.hasAttribute('id')) throw new Error(`unexpected ${el.getAttribute('id')}`);
      [() => el.remove(), () => el.removeAndKeepContent(),
       () => el.setInnerContent('<b>', true)][++n]();
    } }]]);
  )") == "b<p><b></p>");
  KJ_EXPECT(settle(fixture, R"(
    const seen = [];
    await rewrite('<svg><g></g></svg><div></div>', [['*', { element(el) {
      seen.push(`${el.tagName()} ${el.namespaceUri()} ${el.removed()}`);
      el.remove();
      seen.push(el.removed());
    } }]]);
    return seen.join();
  )") ==
      "svg http://www.w3.org/2000/svg false,true,g http://www.w3.org/2000/svg true,true,"
      "div http://www.w3.org/1999/xhtml false,true");
}

KJ_TEST("element handles list attributes") {
  TestFixture fixture;
  setUp(fixture);
  KJ_EXPECT(settle(fixture, R"(
    let seen;
    await rewrite('<p A=1 b>', [['p', { element(el) {
      seen = [el.attributeCount(), el.attribute(0), el.attribute(1), el.attribute(2)];
    } }]]);
    return JSON.stringify(seen);
  )") == R"([2,["a","1"],["b",""],null])");
}

KJ_TEST("handlers get their kind, id and token") {
  TestFixture fixture;
  setUp(fixture);
  KJ_EXPECT(settle(fixture, R"(
    const seen = [];
    const push = (name) => () => { seen.push(name); };
    await rewrite('<!doctype html><!--x--><p>t</p>', [
      ['p', { element: push('el0'),
              text: (t) => { seen.push(`text0 ${t.text()} ${t.lastInTextNode()}`); } }],
      ['p', { element: push('el1') }],
    ], [{
      doctype: (d) => { seen.push(`doctype ${d.name()} ${d.publicId()} ${d.systemId()}`); },
      comments: (c) => { seen.push(`comment ${c.text()} ${c.removed()}`); },
      end: (e) => { e.append('<!--end-->', true); seen.push('end'); },
    }]);
    return seen.join();
  )") == "doctype html undefined undefined,comment x false,el0,el1,text0 t false,text0  true,end");
}

KJ_TEST("text and comment handles rewrite their token") {
  TestFixture fixture;
  setUp(fixture);
  KJ_EXPECT(settle(fixture, R"(
    return rewrite('<p>ab<!--c--></p>', [['p', {
      text(t) {
        if (t.text()) { t.before('<', false); t.after('>', true); t.replace('x', false); }
      },
      comments(c) { c.setText('d'); c.before('1', false); c.after('2', false); },
    }]]);
  )") == "<p>&lt;x>1<!--d-->2</p>");
  KJ_EXPECT(settle(fixture, R"(
    return rewrite('<p>ab<!--c--></p>', [['p', {
      text(t) { t.remove(); }, comments(c) { c.replace('r', false); },
    }]]);
  )") == "<p>r</p>");
  KJ_EXPECT(settle(fixture, R"(
    let message;
    await rewrite('<!--c-->', [], [{ comments(c) { message = error(() => c.setText('-->')); } }]);
    return message;
  )") == "TypeError: Parser error: Comment text shouldn't contain a comment-closing sequence.");
}

KJ_TEST("end tag handlers run for the element's end tag") {
  TestFixture fixture;
  setUp(fixture);
  KJ_EXPECT(settle(fixture, R"(
    return rewrite('<p>x</p><p>y</p>', [['p', { element(el, endTags) {
      endTags.push((t) => { t.before('!', false); t.setName('div'); });
      el.onEndTag(endTags.length - 1);
      // A second registration replaces the first.
      endTags.push((t) => { t.after(t.name(), false); });
      el.onEndTag(endTags.length - 1);
    } }]]);
  )") == "<p>x</p>p<p>y</p>p");
  KJ_EXPECT(settle(fixture, R"(
    let message;
    await rewrite('<br>', [['br', { element(el) { message = error(() => el.onEndTag(0)); } }]]);
    return message;
  )") == "TypeError: Parser error: No end tag.");
}

KJ_TEST("takeOutput() returns the output before the handler, which the call then doesn't") {
  TestFixture fixture;
  setUp(fixture);
  KJ_EXPECT(settle(fixture, R"(
    const parts = [];
    const rw = rewriter([['p', { element() {} }]], [], (s) => parts.push(s));
    const written = dec(await rw.writeAsync(enc('<a></a><p>x')));
    parts.push(`|${written}`);
    const ended = dec(await rw.endAsync());
    parts.push(`|${ended}`);
    return JSON.stringify(parts);
  )") == R"(["<a></a>","|<p>x","|"])");
}

KJ_TEST("a call returns the output that the dispatcher did not take") {
  TestFixture fixture;
  setUp(fixture);
  KJ_EXPECT(settle(fixture, R"(
    const element = [{
      selector: utils.parseSelector('p'), element: true, comments: false, text: false,
    }];
    const rw = utils.newRewriter(element, [], 'utf-8', () => {});
    const written = dec(await rw.writeAsync(enc('<a></a><p>x')));
    const ended = dec(await rw.endAsync());
    return `${written}|${ended}`;
  )") == "<a></a><p>x|");
}

KJ_TEST("tokens are invalid after their handler") {
  TestFixture fixture;
  setUp(fixture);
  KJ_EXPECT(settle(fixture, R"(
    let kept;
    await rewrite('<p>', [['p', { element(el) { kept = el; } }]]);
    return error(() => kept.tagName());
  )") ==
      "TypeError: This content token is no longer valid. Content tokens are only valid during "
      "the execution of the relevant content handler.");
}

KJ_TEST("ended and aborted rewriters fail") {
  TestFixture fixture;
  setUp(fixture);
  KJ_EXPECT(settle(fixture, R"(
    const ended = rewriter([]);
    await ended.endAsync();
    const aborted = rewriter([]);
    aborted.abort();
    return [error(() => ended.writeAsync(enc('x'))), error(() => ended.endAsync()),
            error(() => aborted.writeAsync(enc('x'))), error(() => aborted.endAsync())].join('\n');
  )") ==
      "TypeError: This HTMLRewriter has already ended.\n"
      "TypeError: This HTMLRewriter has already ended.\n"
      "TypeError: This HTMLRewriter has failed.\n"
      "TypeError: This HTMLRewriter has failed.");
}

KJ_TEST("invalid input fails with parser errors") {
  TestFixture fixture;
  setUp(fixture);
  KJ_EXPECT(settle(fixture, R"(
    return [
      error(() => utils.parseSelector('p:hover')),
      await rejection(() => rewrite('', [], [], 'no-such-encoding')),
      await rejection(() => rewrite('', [], [], 'utf-16le')),
      await rejection(() => rewrite('<p>', [['p', { element: (el) => el.setTagName('') }]])),
      await rejection(
          () => rewrite('<p>', [['p', { element: (el) => el.setAttribute('a b', '') }]])),
    ].join('\n');
  )") ==
      "TypeError: Parser error: Unsupported pseudo-class or pseudo-element in selector.\n"
      "TypeError: Parser error: Unknown character encoding has been provided.\n"
      "TypeError: Parser error: Expected ASCII-compatible encoding.\n"
      "TypeError: Parser error: Tag name can't be empty.\n"
      "TypeError: Parser error: ` ` character is forbidden in the attribute name");
}

KJ_TEST("the document encoding applies to input and output") {
  TestFixture fixture;
  setUp(fixture);
  // "\xe9" is "é" in windows-1252. `after()` runs for both chunks of the text node, including the
  // empty last one.
  KJ_EXPECT(settle(fixture, R"(
    let text;
    const out = await rewrite('<p>\xe9</p>', [['p', { text(t) {
      text ??= t.text();
      t.after('\xe9', false);
    } }]], [], 'windows-1252');
    return JSON.stringify([text, out]);
  )") == R"(["é","<p>ééé</p>"])");
}

// Returns the message of what onEndTag() throws for <esi:include>, and the output.
constexpr kj::StringPtr ESI_INCLUDE = R"(
  let message;
  const out = await rewrite('<esi:include src=a>x</esi:include>', [['*', { element(el, endTags) {
    endTags.push((t) => { t.before('!', false); });
    message = error(() => el.onEndTag(endTags.length - 1));
  } }]]);
  return `${message} ${out}`;
)"_kj;

KJ_TEST("<esi:include> has an end tag without the esi_include_is_void_tag flag") {
  TestFixture fixture;
  setUp(fixture);
  KJ_EXPECT(settle(fixture, ESI_INCLUDE) == "no error <esi:include src=a>x!</esi:include>");
}

KJ_TEST("the esi_include_is_void_tag flag makes <esi:include> a void tag") {
  capnp::MallocMessageBuilder message;
  auto flags = message.initRoot<CompatibilityFlags>();
  flags.setEsiIncludeIsVoidTag(true);
  TestFixture fixture({.featureFlags = flags.asReader()});
  setUp(fixture);
  KJ_EXPECT(settle(fixture, ESI_INCLUDE) ==
      "TypeError: Parser error: No end tag. <esi:include src=a>x</esi:include>");
}

KJ_TEST("streaming content is written where the token inserted it") {
  TestFixture fixture;
  setUp(fixture);
  // `streams[id]` writes `[name]`, the name of where content numbered `id` is inserted.
  constexpr kj::StringPtr streams = R"(
    const streams = ['b', 'p', 'ap', 'a', 'i', 'r', 'eb', 'ea', 'tb', 'tr', 'ta']
        .map((name) => (sink) => { sink.write(enc(`[${name}]`)); });
  )"_kj;
  KJ_EXPECT(settle(fixture, kj::str(streams, R"(
    return rewrite('<p>x</p>', [['p', { element(el) {
      el.beforeStream(0, true);
      el.prependStream(1, true);
      el.appendStream(2, true);
      el.afterStream(3, true);
    } }]], [], 'utf-8', streams);
  )")) == "[b]<p>[p]x[ap]</p>[a]");
  KJ_EXPECT(settle(fixture, kj::str(streams, R"(
    return rewrite('<p>x</p><div>y</div>', [
      ['p', { element(el) { el.setInnerContentStream(4, true); } }],
      ['div', { element(el) { el.replaceStream(5, true); } }],
    ], [], 'utf-8', streams);
  )")) == "<p>[i]</p>[r]");
  KJ_EXPECT(settle(fixture, kj::str(streams, R"(
    return rewrite('<p>x</p>', [['p', { element(el, endTags) {
      endTags.push((t) => { t.beforeStream(6, true); t.afterStream(7, true); });
      el.onEndTag(endTags.length - 1);
    } }]], [], 'utf-8', streams);
  )")) == "<p>x[eb]</p>[ea]");
  KJ_EXPECT(settle(fixture, kj::str(streams, R"(
    return rewrite('<p>x</p>', [['p', { text(t) {
      if (t.text()) { t.beforeStream(8, true); t.replaceStream(9, true); t.afterStream(10, true); }
    } }]], [], 'utf-8', streams);
  )")) == "<p>[tb][tr][ta]</p>");
}

KJ_TEST("streaming content is UTF-8, as HTML or as text") {
  TestFixture fixture;
  setUp(fixture);
  // "é" is 0xC3 0xA9 in UTF-8, written in two chunks; the output is UTF-8 too, which `dec` reads
  // as two Latin-1 characters.
  KJ_EXPECT(settle(fixture, R"(
    const streams = [(sink) => {
      sink.write(enc('<b>'));
      sink.write(Uint8Array.of(0xc3));
      sink.write(Uint8Array.of(0xa9));
    }];
    return rewrite('<p>x</p><i>y</i>', [
      ['p', { element(el) { el.replaceStream(0, true); } }],
      ['i', { element(el) { el.replaceStream(0, false); } }],
    ], [], 'utf-8', streams);
  )") == "<b>\u00c3\u00a9&lt;b&gt;\u00c3\u00a9");
}

KJ_TEST("invalid streaming content fails the call") {
  TestFixture fixture;
  setUp(fixture);
  KJ_EXPECT(settle(fixture, R"(
    let kept;
    const streams = [(sink) => { kept = sink; sink.write(Uint8Array.of(0xff)); }];
    return [
      await rejection(() => rewrite('<p>', [['p', { element(el) { el.replaceStream(0, true); } }]],
                                    [], 'utf-8', streams)),
      error(() => kept.write(enc('x'))),
    ].join('\n');
  )") ==
      "TypeError: Parser error: Invalid UTF-8\n"
      "TypeError: This content token is no longer valid. Content tokens are only valid during "
      "the execution of the relevant content handler.");
}

KJ_TEST("an async handler keeps lol-html waiting, and can use its token until it settles") {
  TestFixture fixture;
  setUp(fixture);
  auto request = fixture.newIncomingRequest();
  // The gate opens in a later request. A call's wait holds no pending event, so the request holds
  // one meanwhile, as a request waiting on I/O would, or it would be aborted as hung.
  auto pending = request->getContext().registerPendingEvent();
  runIn(fixture, *request, R"(
    var out = '';
    var release;
    const gate = new Promise((resolve) => { release = resolve; });
    var kept;
    var rw = rewriter([['p', { async element(el) {
      kept = el;
      log.push('handler');
      await gate;
      el.setAttribute('a', '1');
      el.append('!', false);
      log.push('resumed');
    } }]], [], (s) => { out += s; });
    rw.writeAsync(enc('<div><p>x</p>')).then((v) => { out += dec(v); log.push('written'); });
  )");
  fixture.pollEventLoop();
  KJ_EXPECT(evaluate(fixture, "log.join()") == "handler");
  KJ_EXPECT(evaluate(fixture, "out") == "<div>");

  evaluate(fixture, "release()");
  fixture.pollEventLoop();
  KJ_EXPECT(evaluate(fixture, "log.join()") == "handler,resumed,written");
  KJ_EXPECT(evaluate(fixture, "out") == "<div><p a=\"1\">x!</p>");
  KJ_EXPECT(evaluate(fixture, "error(() => kept.tagName())") ==
      "TypeError: This content token is no longer valid. Content tokens are only valid during "
      "the execution of the relevant content handler.");

  auto ender = fixture.newIncomingRequest();
  runIn(fixture, *ender, "rw.endAsync().then((v) => { log.push(`ended ${dec(v)}`); })");
  fixture.pollEventLoop();
  fixture.drainAndDestroy(kj::mv(ender));
  KJ_EXPECT(evaluate(fixture, "log.at(-1)") == "ended ");
  KJ_EXPECT(evaluate(fixture, "error(() => rw.writeAsync(enc('x')))") ==
      "TypeError: This HTMLRewriter has already ended.");
  pending = nullptr;
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a handler's rejection rejects the call with its reason, and fails the rewriter") {
  TestFixture fixture;
  setUp(fixture);
  auto request = fixture.newIncomingRequest();
  runIn(fixture, *request, R"(
    const thrown = new RangeError('boom');
    var rw = rewriter([['p', { async element() { await null; throw thrown; } }]]);
    rw.writeAsync(enc('<p>')).then(() => log.push('fulfilled'), (e) => {
      log.push(e === thrown);
      log.push(error(() => rw.writeAsync(enc('x'))));
    });
  )");
  fixture.pollEventLoop();
  KJ_EXPECT(
      evaluate(fixture, "log.join('\\n')") == "true\nTypeError: This HTMLRewriter has failed.");
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a handler that throws rejects the call with its exception, and fails the rewriter") {
  TestFixture fixture;
  setUp(fixture);
  auto request = fixture.newIncomingRequest();
  runIn(fixture, *request, R"(
    const thrown = new RangeError('boom');
    let calls = 0;
    var rw = rewriter([['p', { element() { ++calls; throw thrown; } }]]);
    rw.writeAsync(enc('<p><p>')).then(() => log.push('fulfilled'), (e) => {
      log.push(e === thrown, calls);
      log.push(error(() => rw.writeAsync(enc('x'))), error(() => rw.endAsync()));
    });
  )");
  fixture.pollEventLoop();
  KJ_EXPECT(evaluate(fixture, "log.join()") ==
      "true,1,TypeError: This HTMLRewriter has failed.,TypeError: This HTMLRewriter has failed.");
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("lol-html's errors reject the call with a parser error") {
  TestFixture fixture;
  setUp(fixture);
  auto request = fixture.newIncomingRequest();
  runIn(fixture, *request, R"(
    var rw = rewriter([['br', { element(el) { el.onEndTag(0); } }]]);
    rw.writeAsync(enc('<br>')).catch((e) => log.push(`${e.name}: ${e.message}`));
  )");
  fixture.pollEventLoop();
  // onEndTag() throws in the handler, so the call fails with that error.
  KJ_EXPECT(evaluate(fixture, "log.join()") == "TypeError: Parser error: No end tag.");
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("a handler can't use the rewriter that is running it") {
  TestFixture fixture;
  setUp(fixture);
  auto request = fixture.newIncomingRequest();
  runIn(fixture, *request, R"(
    var rw = rewriter([['p', { element() {
      log.push(error(() => rw.writeAsync(enc('x'))));
      log.push(error(() => rw.endAsync()));
    } }]]);
    rw.writeAsync(enc('<p>')).then((v) => log.push(dec(v)));
  )");
  fixture.pollEventLoop();
  KJ_EXPECT(evaluate(fixture, "log.join('\\n')") ==
      "TypeError: An HTMLRewriter handler can't use the rewriter that is running it.\n"
      "TypeError: An HTMLRewriter handler can't use the rewriter that is running it.\n"
      "<p>");
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("endAsync() runs the document end handlers") {
  TestFixture fixture;
  setUp(fixture);
  auto request = fixture.newIncomingRequest();
  runIn(fixture, *request, R"(
    var rw = rewriter([], [{ async end(end) { await null; end.append('<!--end-->', true); } }]);
    rw.writeAsync(enc('<p>x'))
        .then((v) => { log.push(dec(v)); return rw.endAsync(); })
        .then((v) => log.push(dec(v)));
  )");
  fixture.pollEventLoop();
  KJ_EXPECT(evaluate(fixture, "log.join('|')") == "<p>x|<!--end-->");
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("handlers run in the async context frame the rewriter was created in") {
  TestFixture fixture;
  setUp(fixture);
  auto request = fixture.newIncomingRequest();
  runIn(fixture, *request, R"(
    var rw = runInFrame('created', () => rewriter([['p', { async element() {
      log.push(frameValue());
      await null;
      log.push(frameValue());
    } }]]));
    runInFrame('called', () => rw.writeAsync(enc('<p>'))
        .then(() => log.push(`then ${frameValue()}`)));
    var sync = runInFrame('created', () => rewriter([['b', { element() {
      log.push(`sync ${frameValue()}`);
    } }]]));
  )");
  fixture.pollEventLoop();
  KJ_EXPECT(evaluate(fixture, "log.join()") == "created,created,then called");
  KJ_EXPECT(settle(fixture, R"(
    await runInFrame('called', () => sync.writeAsync(enc('<b>')));
    return log.at(-1);
  )") == "sync created");
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("lol-html decodes and encodes a document on the fiber's stack") {
  TestFixture fixture;
  setUp(fixture);
  auto request = fixture.newIncomingRequest();
  // "\xe9" is "é" in windows-1252, which encoding_rs decodes on the fiber.
  runIn(fixture, *request, R"(
    const text = 'caf\xe9 '.repeat(4096);
    let seen = '';
    let out = '';
    var rw = rewriter([['p', { text(t) { seen += t.text(); t.after('\xe9', false); } }]],
                      [], (s) => { out += s; }, 'windows-1252');
    rw.writeAsync(enc(`<p>${text}</p>`))
        .then((v) => {
          out += dec(v);
          log.push(seen === text.replaceAll('\xe9', '\u00e9'));
          log.push(out.startsWith(`<p>caf\xe9 caf\xe9`) && out.endsWith(' \xe9\xe9</p>'));
        });
  )");
  fixture.pollEventLoop();
  KJ_EXPECT(evaluate(fixture, "log.join()") == "true,true");
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("streaming content can be written after an await") {
  TestFixture fixture;
  setUp(fixture);
  auto request = fixture.newIncomingRequest();
  runIn(fixture, *request, R"(
    let out = '';
    const streams = [async (sink) => {
      sink.write(enc('<b>'));
      await null;
      sink.write(enc('</b>'));
    }];
    var rw = rewriter([['p', { element(el) { el.replaceStream(0, true); } }]], [],
                      (s) => { out += s; }, 'utf-8', streams);
    rw.writeAsync(enc('<div><p>x</p></div>')).then((v) => log.push(out + dec(v)));
  )");
  fixture.pollEventLoop();
  KJ_EXPECT(evaluate(fixture, "log.join()") == "<div><b></b></div>");
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("streaming content goes to its rewriter when calls interleave") {
  TestFixture fixture;
  setUp(fixture);
  auto request = fixture.newIncomingRequest();
  // A waits in a handler while B runs, then writes its content.
  runIn(fixture, *request, R"(
    var release;
    const gate = new Promise((resolve) => { release = resolve; });
    const outs = { a: '', b: '' };
    const make = (name, wait) => rewriter([['p', { async element(el) {
      el.replaceStream(0, false);
      if (wait) await gate;
    } }]], [], (s) => { outs[name] += s; }, 'utf-8', [(sink) => { sink.write(enc(name)); }]);
    const a = make('a', true);
    const b = make('b', false);
    a.writeAsync(enc('<p>1</p>!')).then((v) => {
      outs.a += dec(v);
      log.push(`a ${outs.a}`);
    });
    b.writeAsync(enc('<p>2</p>!')).then((v) => {
      outs.b += dec(v);
      log.push(`b ${outs.b}`);
      release();
    });
  )");
  fixture.pollEventLoop();
  KJ_EXPECT(evaluate(fixture, "log.join()") == "b b!,a a!");
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("destroying the IoContext cancels a waiting call, and fails the rewriter") {
  TestFixture fixture;
  setUp(fixture);
  auto request = fixture.newIncomingRequest();
  runIn(fixture, *request, R"(
    var kept;
    var rw = rewriter([['p', { async element(el) { kept = el; await new Promise(() => {}); } }]]);
    rw.writeAsync(enc('<p>')).then(() => log.push('fulfilled'), () => log.push('rejected'));
  )");
  fixture.pollEventLoop();
  fixture.drainAndDestroy(kj::mv(request));

  KJ_EXPECT(evaluate(fixture, "log.join()") == "");
  KJ_EXPECT(evaluate(fixture, "error(() => kept.tagName())") ==
      "TypeError: This content token is no longer valid. Content tokens are only valid during "
      "the execution of the relevant content handler.");
  KJ_EXPECT(evaluate(fixture, "error(() => rw.writeAsync(enc('x')))") ==
      "TypeError: This HTMLRewriter has failed.");
}

KJ_TEST("a call whose fiber never starts fails the rewriter") {
  TestFixture fixture;
  setUp(fixture);
  auto request = fixture.newIncomingRequest();
  runIn(fixture, *request, R"(
    var rw = rewriter([['p', { element() { log.push('handler'); } }]]);
    rw.writeAsync(enc('<p>')).then(() => log.push('fulfilled'), () => log.push('rejected'));
  )");
  // Destroying the request before the event loop runs destroys its IoContext, and with it the
  // task that would start the fiber, and the chunk that the task held.
  request = nullptr;

  KJ_EXPECT(evaluate(fixture, "log.join()") == "");
  KJ_EXPECT(evaluate(fixture, "error(() => rw.writeAsync(enc('x')))") ==
      "TypeError: This HTMLRewriter has failed.");
}

KJ_TEST("abort() stops a call that waits for a handler, which then can't resume lol-html") {
  TestFixture fixture;
  setUp(fixture);
  auto request = fixture.newIncomingRequest();
  // The gate opens in a later request. A call's wait holds no pending event, so the request holds
  // one meanwhile, as a request waiting on I/O would, or it would be aborted as hung.
  auto pending = request->getContext().registerPendingEvent();
  runIn(fixture, *request, R"(
    var out = '';
    var release;
    const gate = new Promise((resolve) => { release = resolve; });
    var rw = rewriter([['p', { async element(el) {
      log.push('handler');
      await gate;
      el.setAttribute('a', '1');
    } }]], [], (s) => { out += s; });
    rw.writeAsync(enc('<div><p>x</p><p>y</p>')).then(
        (v) => log.push(`fulfilled ${dec(v)}`),
        (e) => log.push(`rejected ${e.name}: ${e.message}`));
  )");
  fixture.pollEventLoop();
  KJ_EXPECT(evaluate(fixture, "log.join()") == "handler");
  KJ_EXPECT(evaluate(fixture, R"(
    rw.abort();
    [error(() => rw.writeAsync(enc('x'))), error(() => rw.endAsync())].join('\n');
  )") == "TypeError: This HTMLRewriter has failed.\nTypeError: This HTMLRewriter has failed.");

  evaluate(fixture, "release()");
  fixture.pollEventLoop();
  KJ_EXPECT(evaluate(fixture, "log.join('\\n')") ==
      "handler\nrejected TypeError: This HTMLRewriter has failed.");
  KJ_EXPECT(evaluate(fixture, "out") == "<div>");
  KJ_EXPECT(evaluate(fixture, "error(() => rw.writeAsync(enc('x')))") ==
      "TypeError: This HTMLRewriter has failed.");
  pending = nullptr;
  fixture.drainAndDestroy(kj::mv(request));
}

KJ_TEST("abort() before a call's fiber starts stops the call") {
  TestFixture fixture;
  setUp(fixture);
  KJ_EXPECT(settle(fixture, R"(
    const rw = rewriter([['p', { element() { log.push('handler'); } }]]);
    const written = rw.writeAsync(enc('<p>'));
    rw.abort();
    return [await rejection(() => written), log.length].join();
  )") == "TypeError: This HTMLRewriter has failed.,0");
}

}  // namespace
}  // namespace workerd::api::html_rewriter::test
