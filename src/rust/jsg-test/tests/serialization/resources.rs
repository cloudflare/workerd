// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! Serializable Rust resources (`jsg::ser::Serializable`), written and read by Rust JSG's
//! serializer and by C++ JSG's `jsg::Serializer` and `jsg::Deserializer`, as `jsg/ser-test.c++`
//! checks C++ types declared `JSG_SERIALIZABLE`.

use std::panic::AssertUnwindSafe;
use std::panic::catch_unwind;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;

use jsg::FromJS;
use jsg::ToJS;
use jsg::ser::Deserializable;
use jsg::ser::Deserializer;
use jsg::ser::Serializable;
use jsg::ser::Serializer;
use jsg::v8;
use jsg_macros::jsg_callable;
use jsg_macros::jsg_method;
use jsg_macros::jsg_resource;

use super::assert_deserialization_throws;
use super::assert_error;
use super::assert_round_trip;
use super::deserialize_exception;
use super::eval;
use super::header;
use super::serialize_exception;
use crate::EvalContext;
use crate::Harness;

// The tags of the types below, clear of those the C++ test types use.
const POINT_TAG: u32 = 1000;
const POINT_V1_TAG: u32 = 999;
const BOX_TAG: u32 = 1001;
const FINISHER_TAG: u32 = 1002;
const PROBER_TAG: u32 = 1003;
const FAILING_TAG: u32 = 1004;
const UNREGISTERED_TAG: u32 = 1005;
const CALLABLE_TAG: u32 = 1006;
const WIDE_TAG: u32 = 1007;
const PANICKER_TAG: u32 = 1008;
const HALF_CLASH_TAG: u32 = 1009;
const TERMINATING_WRITER_TAG: u32 = 1010;
const PENDING_READER_TAG: u32 = 1011;
const EAGER_FINISHER_TAG: u32 = 1012;
const LATE_TAG: u32 = 1013;

/// Two integers and a label, written as the integers and the label length-delimited. The first
/// format, [`POINT_V1_TAG`], had no label.
#[jsg_resource]
struct Point {
    x: u32,
    y: u32,
    label: String,
}

#[jsg_resource]
impl Point {
    #[jsg_method]
    fn describe(&self) -> String {
        format!("{} {} {}", self.x, self.y, self.label)
    }
}

impl Serializable for Point {
    const TAG: u32 = POINT_TAG;

    fn serialize(&self, _lock: &mut jsg::Lock<'_>, ser: &mut Serializer<'_>) -> jsg::Result<()> {
        ser.write_u32(self.x);
        ser.write_u32(self.y);
        ser.write_length_delimited(self.label.as_bytes())
    }
}

impl Deserializable for Point {
    const OLD_TAGS: &'static [u32] = &[POINT_V1_TAG];

    fn deserialize(
        lock: &mut jsg::Lock<'_>,
        tag: u32,
        de: &mut Deserializer<'_>,
    ) -> jsg::Result<jsg::Rc<Self>> {
        let x = de.read_u32()?;
        let y = de.read_u32()?;
        let label = if tag == POINT_TAG {
            String::from_utf8_lossy(de.read_length_delimited_bytes()?).into_owned()
        } else {
            String::new()
        };
        Ok(jsg::Rc::new(lock, Self { x, y, label }))
    }
}

/// Writes a [`Point`] in its first format, as a writer that predates the label would: a oneway
/// type, which `Point` reads.
#[jsg_resource]
struct PointV1 {
    x: u32,
    y: u32,
}

#[jsg_resource]
impl PointV1 {}

impl Serializable for PointV1 {
    const TAG: u32 = POINT_V1_TAG;

    fn serialize(&self, _lock: &mut jsg::Lock<'_>, ser: &mut Serializer<'_>) -> jsg::Result<()> {
        ser.write_u32(self.x);
        ser.write_u32(self.y);
        Ok(())
    }
}

/// Holds a JavaScript value, which it writes nested in itself.
#[jsg_resource]
struct ValueBox {
    value: v8::TracedGlobal<v8::Value>,
}

#[jsg_resource]
impl ValueBox {
    #[jsg_method]
    fn value<'s>(&self, lock: &mut jsg::Lock<'s>) -> v8::Local<'s, v8::Value> {
        self.value.as_local(lock)
    }
}

impl Serializable for ValueBox {
    const TAG: u32 = BOX_TAG;

    fn serialize(&self, lock: &mut jsg::Lock<'_>, ser: &mut Serializer<'_>) -> jsg::Result<()> {
        let value = self.value.as_local(lock);
        ser.write_value(lock, value)
    }
}

impl Deserializable for ValueBox {
    fn deserialize(
        lock: &mut jsg::Lock<'_>,
        _tag: u32,
        de: &mut Deserializer<'_>,
    ) -> jsg::Result<jsg::Rc<Self>> {
        let value = de.read_value(lock)?;
        let value = v8::TracedGlobal::new(lock, value);
        Ok(jsg::Rc::new(lock, Self { value }))
    }
}

/// Passes the value it holds, once read, to the global function `afterRead`, which a reader may
/// not call itself, from a callback it gives `after_read`.
#[jsg_resource]
struct Finisher {
    value: v8::TracedGlobal<v8::Value>,
}

#[jsg_resource]
impl Finisher {}

impl Serializable for Finisher {
    const TAG: u32 = FINISHER_TAG;

    fn serialize(&self, lock: &mut jsg::Lock<'_>, ser: &mut Serializer<'_>) -> jsg::Result<()> {
        let value = self.value.as_local(lock);
        ser.write_value(lock, value)
    }
}

impl Deserializable for Finisher {
    fn deserialize(
        lock: &mut jsg::Lock<'_>,
        _tag: u32,
        de: &mut Deserializer<'_>,
    ) -> jsg::Result<jsg::Rc<Self>> {
        let value = de.read_value(lock)?;
        let value = v8::TracedGlobal::new(lock, value);
        let kept = value.clone(lock);
        de.after_read(move |lock| {
            let global = lock.global_object();
            let after_read = global.get(lock, "afterRead")?;
            let after_read = v8::Local::<v8::Function>::try_from(after_read)
                .map_err(|_| jsg::Error::new("TypeError", "afterRead is not a function"))?;
            let value = kept.as_local(lock);
            after_read.call(lock, None, &[value])?;
            Ok(())
        })?;
        Ok(jsg::Rc::new(lock, Self { value }))
    }
}

/// Passes `'eager'` to the global function `afterRead` from a callback that it gives `after_read`
/// before it reads the value it holds, which may contain a [`Finisher`].
#[jsg_resource]
struct EagerFinisher {
    value: v8::TracedGlobal<v8::Value>,
}

#[jsg_resource]
impl EagerFinisher {}

impl Serializable for EagerFinisher {
    const TAG: u32 = EAGER_FINISHER_TAG;

    fn serialize(&self, lock: &mut jsg::Lock<'_>, ser: &mut Serializer<'_>) -> jsg::Result<()> {
        let value = self.value.as_local(lock);
        ser.write_value(lock, value)
    }
}

impl Deserializable for EagerFinisher {
    fn deserialize(
        lock: &mut jsg::Lock<'_>,
        _tag: u32,
        de: &mut Deserializer<'_>,
    ) -> jsg::Result<jsg::Rc<Self>> {
        de.after_read(|lock| {
            let global = lock.global_object();
            let after_read = global.get(lock, "afterRead")?;
            let after_read = v8::Local::<v8::Function>::try_from(after_read)
                .map_err(|_| jsg::Error::new("TypeError", "afterRead is not a function"))?;
            let eager = "eager".to_js(lock)?;
            after_read.call(lock, None, &[eager])?;
            Ok(())
        })?;
        let value = de.read_value(lock)?;
        let value = v8::TracedGlobal::new(lock, value);
        Ok(jsg::Rc::new(lock, Self { value }))
    }
}

/// Registered only once the first Realm has been created.
#[jsg_resource]
struct Late;

#[jsg_resource]
impl Late {}

impl Serializable for Late {
    const TAG: u32 = LATE_TAG;

    fn serialize(&self, _lock: &mut jsg::Lock<'_>, _ser: &mut Serializer<'_>) -> jsg::Result<()> {
        Ok(())
    }
}

impl Deserializable for Late {
    fn deserialize(
        lock: &mut jsg::Lock<'_>,
        _tag: u32,
        _de: &mut Deserializer<'_>,
    ) -> jsg::Result<jsg::Rc<Self>> {
        Ok(jsg::Rc::new(lock, Self))
    }
}

/// Calls the global function `probe` while it is read, which it must not do.
#[jsg_resource]
struct Prober;

#[jsg_resource]
impl Prober {}

impl Serializable for Prober {
    const TAG: u32 = PROBER_TAG;

    fn serialize(&self, _lock: &mut jsg::Lock<'_>, _ser: &mut Serializer<'_>) -> jsg::Result<()> {
        Ok(())
    }
}

impl Deserializable for Prober {
    fn deserialize(
        lock: &mut jsg::Lock<'_>,
        _tag: u32,
        _de: &mut Deserializer<'_>,
    ) -> jsg::Result<jsg::Rc<Self>> {
        let global = lock.global_object();
        let probe = global.get(lock, "probe")?;
        let probe = v8::Local::<v8::Function>::try_from(probe)
            .map_err(|_| jsg::Error::new("TypeError", "probe is not a function"))?;
        probe.call(lock, None, &[])?;
        Ok(jsg::Rc::new(lock, Self))
    }
}

/// Fails to be written, and to be read.
#[jsg_resource]
struct Failing;

#[jsg_resource]
impl Failing {}

impl Serializable for Failing {
    const TAG: u32 = FAILING_TAG;

    fn serialize(&self, _lock: &mut jsg::Lock<'_>, _ser: &mut Serializer<'_>) -> jsg::Result<()> {
        Err(jsg::Error::new("TypeError", "cannot write a Failing"))
    }
}

impl Deserializable for Failing {
    fn deserialize(
        _lock: &mut jsg::Lock<'_>,
        _tag: u32,
        _de: &mut Deserializer<'_>,
    ) -> jsg::Result<jsg::Rc<Self>> {
        Err(jsg::Error::new("RangeError", "cannot read a Failing"))
    }
}

/// Written, but with a tag that no reader is registered for.
#[jsg_resource]
struct Unregistered;

#[jsg_resource]
impl Unregistered {}

impl Serializable for Unregistered {
    const TAG: u32 = UNREGISTERED_TAG;

    fn serialize(&self, _lock: &mut jsg::Lock<'_>, _ser: &mut Serializer<'_>) -> jsg::Result<()> {
        Ok(())
    }
}

/// Claims [`Point`]'s tag.
#[jsg_resource]
struct PointClash;

#[jsg_resource]
impl PointClash {}

impl Serializable for PointClash {
    const TAG: u32 = POINT_TAG;

    fn serialize(&self, _lock: &mut jsg::Lock<'_>, _ser: &mut Serializer<'_>) -> jsg::Result<()> {
        Ok(())
    }
}

impl Deserializable for PointClash {
    fn deserialize(
        lock: &mut jsg::Lock<'_>,
        _tag: u32,
        _de: &mut Deserializer<'_>,
    ) -> jsg::Result<jsg::Rc<Self>> {
        Ok(jsg::Rc::new(lock, Self))
    }
}

/// A resource that JavaScript can call, and that is serializable, as a Durable Object stub is.
#[jsg_resource]
struct CallablePoint {
    x: u32,
}

#[jsg_resource]
impl CallablePoint {
    #[jsg_callable]
    fn call(&self) -> u32 {
        self.x
    }
}

impl Serializable for CallablePoint {
    const TAG: u32 = CALLABLE_TAG;

    fn serialize(&self, _lock: &mut jsg::Lock<'_>, ser: &mut Serializer<'_>) -> jsg::Result<()> {
        ser.write_u32(self.x);
        Ok(())
    }
}

impl Deserializable for CallablePoint {
    fn deserialize(
        lock: &mut jsg::Lock<'_>,
        _tag: u32,
        de: &mut Deserializer<'_>,
    ) -> jsg::Result<jsg::Rc<Self>> {
        let x = de.read_u32()?;
        Ok(jsg::Rc::new(lock, Self { x }))
    }
}

/// A 64-bit integer, and, once read, the version of V8's format it was read from.
#[jsg_resource]
struct Wide {
    value: u64,
    version: u32,
}

#[jsg_resource]
impl Wide {
    #[jsg_method]
    fn describe(&self) -> String {
        format!("{} {}", self.value, self.version)
    }
}

impl Serializable for Wide {
    const TAG: u32 = WIDE_TAG;

    fn serialize(&self, _lock: &mut jsg::Lock<'_>, ser: &mut Serializer<'_>) -> jsg::Result<()> {
        ser.write_u64(self.value);
        Ok(())
    }
}

impl Deserializable for Wide {
    fn deserialize(
        lock: &mut jsg::Lock<'_>,
        _tag: u32,
        de: &mut Deserializer<'_>,
    ) -> jsg::Result<jsg::Rc<Self>> {
        let value = de.read_u64()?;
        let version = de.version();
        Ok(jsg::Rc::new(lock, Self { value, version }))
    }
}

/// Where a [`Panicker`] panics.
#[derive(Clone, Copy, Debug)]
enum PanicAt {
    Serialize,
    Deserialize,
    AfterRead,
}

/// Panics where its [`PanicAt`] says.
#[jsg_resource]
struct Panicker {
    at: u32,
}

#[jsg_resource]
impl Panicker {}

impl Serializable for Panicker {
    const TAG: u32 = PANICKER_TAG;

    fn serialize(&self, _lock: &mut jsg::Lock<'_>, ser: &mut Serializer<'_>) -> jsg::Result<()> {
        assert!(
            self.at != PanicAt::Serialize as u32,
            "intentional panic in serialize"
        );
        ser.write_u32(self.at);
        Ok(())
    }
}

impl Deserializable for Panicker {
    fn deserialize(
        lock: &mut jsg::Lock<'_>,
        _tag: u32,
        de: &mut Deserializer<'_>,
    ) -> jsg::Result<jsg::Rc<Self>> {
        let at = de.read_u32()?;
        assert!(
            at != PanicAt::Deserialize as u32,
            "intentional panic in deserialize"
        );
        if at == PanicAt::AfterRead as u32 {
            de.after_read(|_lock| panic!("intentional panic in an after-read callback"))?;
        }
        Ok(jsg::Rc::new(lock, Self { at }))
    }
}

/// Lists [`Point`]'s tag as an old one of its own.
#[jsg_resource]
struct HalfClash;

#[jsg_resource]
impl HalfClash {}

impl Serializable for HalfClash {
    const TAG: u32 = HALF_CLASH_TAG;

    fn serialize(&self, _lock: &mut jsg::Lock<'_>, _ser: &mut Serializer<'_>) -> jsg::Result<()> {
        Ok(())
    }
}

impl Deserializable for HalfClash {
    const OLD_TAGS: &'static [u32] = &[POINT_TAG];

    fn deserialize(
        lock: &mut jsg::Lock<'_>,
        _tag: u32,
        _de: &mut Deserializer<'_>,
    ) -> jsg::Result<jsg::Rc<Self>> {
        Ok(jsg::Rc::new(lock, Self))
    }
}

static WRITE_VALUE_FAILED_WHILE_TERMINATING: AtomicBool = AtomicBool::new(false);

/// Is terminated while it is written, then writes a value, which must fail and leave the
/// termination pending.
#[jsg_resource]
struct TerminatingWriter;

#[jsg_resource]
impl TerminatingWriter {
    /// Serializes `value`, as `structuredClone()` would.
    #[jsg_method]
    fn serialize<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        value: v8::Local<'s, v8::Value>,
    ) -> jsg::Result<()> {
        jsg::ser::serialize(lock, value).map(drop)
    }
}

impl Serializable for TerminatingWriter {
    const TAG: u32 = TERMINATING_WRITER_TAG;

    fn serialize(&self, lock: &mut jsg::Lock<'_>, ser: &mut Serializer<'_>) -> jsg::Result<()> {
        Harness::terminate_and_deliver(lock);
        let value = lock.undefined();
        let result = ser.write_value(lock, value);
        WRITE_VALUE_FAILED_WHILE_TERMINATING.store(
            result.as_ref().is_err_and(jsg::Error::is_pending) && lock.is_execution_terminating(),
            Ordering::SeqCst,
        );
        result
    }
}

static READ_VALUE_FAILED_WHILE_PENDING: AtomicBool = AtomicBool::new(false);

/// Throws while it is read, then reads a value, which must fail and leave the exception pending.
/// (No termination can be delivered while V8 reads: that takes running JavaScript.)
#[jsg_resource]
struct PendingReader;

#[jsg_resource]
impl PendingReader {}

impl Serializable for PendingReader {
    const TAG: u32 = PENDING_READER_TAG;

    fn serialize(&self, lock: &mut jsg::Lock<'_>, ser: &mut Serializer<'_>) -> jsg::Result<()> {
        let value = lock.undefined();
        ser.write_value(lock, value)
    }
}

impl Deserializable for PendingReader {
    fn deserialize(
        lock: &mut jsg::Lock<'_>,
        _tag: u32,
        de: &mut Deserializer<'_>,
    ) -> jsg::Result<jsg::Rc<Self>> {
        lock.throw_exception(&jsg::Error::new("RangeError", "thrown before the read"));
        let result = de.read_value(lock);
        READ_VALUE_FAILED_WHILE_PENDING.store(
            result.as_ref().is_err_and(jsg::Error::is_pending),
            Ordering::SeqCst,
        );
        result?;
        Ok(jsg::Rc::new(lock, Self))
    }
}

/// Registers the readers, as a process does at startup, before the first Realm: the harness calls
/// it before it creates one.
pub fn register() {
    jsg::ser::register_deserializable::<Point>();
    jsg::ser::register_deserializable::<ValueBox>();
    jsg::ser::register_deserializable::<Finisher>();
    jsg::ser::register_deserializable::<EagerFinisher>();
    jsg::ser::register_deserializable::<Prober>();
    jsg::ser::register_deserializable::<Failing>();
    jsg::ser::register_deserializable::<CallablePoint>();
    jsg::ser::register_deserializable::<Wide>();
    jsg::ser::register_deserializable::<Panicker>();
    jsg::ser::register_deserializable::<PendingReader>();
}

fn set_finishers(lock: &mut jsg::Lock<'_>, ctx: &EvalContext<'_>) {
    for (name, text) in [("first", "one"), ("second", "two")] {
        let value = eval(lock, ctx, &format!("'{text}'"));
        let value = v8::TracedGlobal::new(lock, value);
        let finisher = jsg::Rc::new(lock, Finisher { value });
        ctx.set_global(lock, name, finisher);
    }
}

fn set_point(lock: &mut jsg::Lock<'_>, ctx: &EvalContext<'_>, name: &str, label: &str) {
    let point = jsg::Rc::new(
        lock,
        Point {
            x: 3,
            y: 4,
            label: label.to_owned(),
        },
    );
    ctx.set_global(lock, name, point);
}

#[test]
fn resources_round_trip() {
    Harness::new().run_in_context(|lock, ctx| {
        set_point(lock, ctx, "point", "héllo");
        assert_round_trip(
            lock,
            ctx,
            "point",
            "v !== point && v.describe() === '3 4 héllo'",
        );
        // Each copy is a resource of its own, and one written twice is read back once.
        assert_round_trip(
            lock,
            ctx,
            "({ a: point, b: [point], n: 1 })",
            "v.a.describe() === '3 4 héllo' && v.b[0] === v.a && v.n === 1",
        );
        set_point(lock, ctx, "empty", "");
        assert_round_trip(lock, ctx, "empty", "v.describe() === '3 4 '");
        Ok(())
    });
}

#[test]
fn an_old_format_is_read() {
    Harness::new().run_in_context(|lock, ctx| {
        let old = jsg::Rc::new(lock, PointV1 { x: 5, y: 6 });
        ctx.set_global(lock, "old", old);
        // Written by the oneway type, read by the type that lists its tag as an old one.
        assert_round_trip(
            lock,
            ctx,
            "old",
            "v.constructor.name === 'Point' && v.describe() === '5 6 '",
        );
        Ok(())
    });
}

#[test]
fn nested_values_round_trip() {
    Harness::new().run_in_context(|lock, ctx| {
        let value = eval(
            lock,
            ctx,
            "globalThis.inner = { s: 'x', m: new Map([[1, 2]]) }",
        );
        let value = v8::TracedGlobal::new(lock, value);
        let boxed = jsg::Rc::new(lock, ValueBox { value });
        ctx.set_global(lock, "boxed", boxed);
        assert_round_trip(
            lock,
            ctx,
            "boxed",
            "v.value() !== inner && v.value().s === 'x' && v.value().m.get(1) === 2",
        );
        // An object the box holds and the value around it also holds is the same object when
        // read, as V8 refers back to it.
        assert_round_trip(lock, ctx, "[inner, boxed]", "v[1].value() === v[0]");
        // A resource nested in another's value.
        set_point(lock, ctx, "point", "p");
        let point = eval(lock, ctx, "point");
        let value = v8::TracedGlobal::new(lock, point);
        let outer = jsg::Rc::new(lock, ValueBox { value });
        ctx.set_global(lock, "outer", outer);
        assert_round_trip(lock, ctx, "outer", "v.value().describe() === '3 4 p'");
        Ok(())
    });
}

#[test]
fn after_read_callbacks_run_once_the_value_is_read() {
    Harness::new().run_in_context(|lock, ctx| {
        eval(
            lock,
            ctx,
            "globalThis.seen = [];
             globalThis.afterRead = (v) => { seen.push(v); };",
        );
        set_finishers(lock, ctx);
        // In the order the resources were read, by both readers.
        assert_round_trip(
            lock,
            ctx,
            "[first, second]",
            "seen.splice(0).join() === 'one,two'",
        );
        // A reader's callback that it adds before it reads a nested resource runs before the
        // nested resource's, as in C++ JSG.
        let first = eval(lock, ctx, "first");
        let value = v8::TracedGlobal::new(lock, first);
        let eager = jsg::Rc::new(lock, EagerFinisher { value });
        ctx.set_global(lock, "eager", eager);
        assert_round_trip(
            lock,
            ctx,
            "[eager, second]",
            "seen.splice(0).join() === 'eager,one,two'",
        );
        Ok(())
    });
}

#[test]
fn a_reader_that_runs_javascript_throws_data_clone_error() {
    Harness::new().run_in_context(|lock, ctx| {
        eval(
            lock,
            ctx,
            "globalThis.probeCalls = 0; globalThis.probe = () => { probeCalls++; };",
        );
        let prober = jsg::Rc::new(lock, Prober);
        ctx.set_global(lock, "prober", prober);
        let value = eval(lock, ctx, "prober");
        let data = jsg::ser::serialize(lock, value).unwrap();
        assert_eq!(data, Harness::cpp_serialize(lock, value));
        assert_deserialization_throws(
            lock,
            ctx,
            &data,
            "DataCloneError",
            "Deserialization failed: the value can't be read without running JavaScript.",
        );
        assert!(ctx.eval::<bool>(lock, "probeCalls === 0").unwrap());
        Ok(())
    });
}

#[test]
fn errors_of_serialize_and_deserialize_are_thrown() {
    Harness::new().run_in_context(|lock, ctx| {
        let failing = jsg::Rc::new(lock, Failing);
        ctx.set_global(lock, "failing", failing);
        let exception = serialize_exception(lock, ctx, "[failing]");
        assert_error(lock, ctx, exception, "TypeError", "cannot write a Failing");
        let value = eval(lock, ctx, "[failing]");
        let caught = lock
            .try_catch(|lock| Harness::cpp_try_serialize(lock, value))
            .unwrap();
        let exception = caught.expect_err("C++ JSG should throw");
        assert_error(lock, ctx, exception, "TypeError", "cannot write a Failing");

        // A Failing as Point would write one, with Failing's tag.
        set_point(lock, ctx, "point", "");
        let value = eval(lock, ctx, "point");
        let mut data = jsg::ser::serialize(lock, value).unwrap();
        // The tag, then x, y and the empty label's length, one byte each.
        let tag_at = data.len() - 5;
        assert_eq!(
            data[tag_at..tag_at + 2],
            [0xe8, 0x07],
            "Point's tag as a varint"
        );
        data[tag_at..tag_at + 2].copy_from_slice(&[0xec, 0x07]);
        assert_deserialization_throws(lock, ctx, &data, "RangeError", "cannot read a Failing");
        Ok(())
    });
}

#[test]
fn malformed_data_throws_data_clone_error() {
    Harness::new().run_in_context(|lock, ctx| {
        set_point(lock, ctx, "point", "label");
        let value = eval(lock, ctx, "point");
        let data = jsg::ser::serialize(lock, value).unwrap();
        // Cut inside the label, and inside the integers.
        for cut in [data.len() - 2, data.len() - 7] {
            assert_deserialization_throws(
                lock,
                ctx,
                &data[..cut],
                "DataCloneError",
                "Deserialization failed: the data is malformed.",
            );
        }
        Ok(())
    });
}

#[test]
fn an_unregistered_tag_is_an_internal_error() {
    Harness::new().run_in_context(|lock, ctx| {
        let unregistered = jsg::Rc::new(lock, Unregistered);
        ctx.set_global(lock, "unregistered", unregistered);
        let value = eval(lock, ctx, "unregistered");
        let data = jsg::ser::serialize(lock, value).unwrap();
        assert_eq!(data, Harness::cpp_serialize(lock, value));
        let exception = deserialize_exception(lock, &data);
        ctx.set_global(lock, "e", exception);
        assert!(
            ctx.eval::<bool>(lock, "e.message.startsWith('internal error')")
                .unwrap()
        );
        Ok(())
    });
}

#[test]
#[should_panic(expected = "serialization tag 1000 is registered for both")]
fn a_tag_registered_for_two_types_panics() {
    // Registers Point.
    drop(Harness::new());
    jsg::ser::register_deserializable::<PointClash>();
}

#[test]
#[should_panic(expected = "is registered after the first Realm was created")]
fn a_registration_after_the_first_realm_panics() {
    drop(Harness::new());
    jsg::ser::register_deserializable::<Late>();
}

#[test]
fn the_reserved_tags_are_those_cpp_jsg_reads_itself() {
    assert_eq!(
        crate::ffi::cpp_reserved_serialization_tags(),
        jsg::ser::RESERVED_TAGS
    );
}

#[test]
fn after_read_callbacks_throw_data_clone_error_where_javascript_is_disallowed() {
    Harness::new().run_in_context(|lock, ctx| {
        eval(
            lock,
            ctx,
            "globalThis.seen = [];
             globalThis.afterRead = (v) => { seen.push(v); };",
        );
        set_finishers(lock, ctx);
        set_point(lock, ctx, "point", "p");
        let finishers = eval(lock, ctx, "[first, second]");
        let finishers = jsg::ser::serialize(lock, finishers).unwrap();
        let point = eval(lock, ctx, "point");
        let point = jsg::ser::serialize(lock, point).unwrap();

        Harness::set_javascript_execution_disallowed(lock, true);
        let rust = lock
            .try_catch(|lock| jsg::ser::deserialize(lock, &finishers))
            .unwrap();
        let cpp = lock
            .try_catch(|lock| Harness::cpp_try_deserialize(lock, &finishers))
            .unwrap();
        // A resource that leaves nothing until the value is read is read.
        let rust_point = jsg::ser::deserialize(lock, &point).unwrap();
        let cpp_point = Harness::cpp_deserialize(lock, &point);
        Harness::set_javascript_execution_disallowed(lock, false);

        for caught in [rust, cpp] {
            assert_error(
                lock,
                ctx,
                caught.expect_err("the read should throw"),
                "DataCloneError",
                "This value cannot be deserialized here.",
            );
        }
        assert!(ctx.eval::<bool>(lock, "seen.length === 0").unwrap());
        for copy in [rust_point, cpp_point] {
            ctx.set_global(lock, "v", copy);
            assert!(ctx.eval::<bool>(lock, "v.describe() === '3 4 p'").unwrap());
        }
        Ok(())
    });
}

#[test]
fn a_failing_after_read_callback_stops_the_read() {
    Harness::new().run_in_context(|lock, ctx| {
        eval(
            lock,
            ctx,
            "globalThis.seen = [];
             globalThis.afterRead = (v) => {
               seen.push(v);
               throw new RangeError(`stopped at ${v}`);
             };",
        );
        set_finishers(lock, ctx);
        let value = eval(lock, ctx, "[first, second]");
        let data = jsg::ser::serialize(lock, value).unwrap();
        assert_eq!(data, Harness::cpp_serialize(lock, value));
        // Each reader throws the first callback's error, and runs none after it.
        let exception = deserialize_exception(lock, &data);
        assert_error(lock, ctx, exception, "RangeError", "stopped at one");
        assert!(
            ctx.eval::<bool>(lock, "seen.splice(0).join() === 'one'")
                .unwrap()
        );
        let caught = lock
            .try_catch(|lock| Harness::cpp_try_deserialize(lock, &data))
            .unwrap();
        let exception = caught.expect_err("C++ JSG should throw");
        assert_error(lock, ctx, exception, "RangeError", "stopped at one");
        assert!(
            ctx.eval::<bool>(lock, "seen.splice(0).join() === 'one'")
                .unwrap()
        );
        Ok(())
    });
}

/// Runs `f`, which must throw, in a context of its own, where the global `panicker` is a
/// [`Panicker`] that panics at `at`, and `f` is given what it writes (nothing if it panics when
/// written). Checks that `f` threw an internal error that doesn't give the panic's message, and
/// terminated execution.
fn assert_panic_is_an_internal_error(
    at: PanicAt,
    f: impl for<'s> Fn(&mut jsg::Lock<'s>, &[u8]) -> Result<(), jsg::Error>,
) {
    Harness::new().run_in_context(|lock, ctx| {
        let panicker = jsg::Rc::new(lock, Panicker { at: at as u32 });
        ctx.set_global(lock, "panicker", panicker);
        let data = if matches!(at, PanicAt::Serialize) {
            Vec::new()
        } else {
            let value = eval(lock, ctx, "panicker");
            jsg::ser::serialize(lock, value).unwrap()
        };
        let caught = lock.try_catch(|lock| f(lock, &data)).unwrap();
        let exception = caught.expect_err("a panic should throw");
        let err = jsg::Error::from_js(lock, exception).unwrap();
        assert!(
            err.message.contains("internal error"),
            "{at:?}: {}",
            err.message
        );
        assert!(
            !err.message.contains("intentional panic"),
            "{at:?}: {}",
            err.message
        );
        // The harness reports a termination as a failure or as a null exception.
        match ctx.eval_raw(lock, "1") {
            Err(crate::EvalError::EvalFailed) => {}
            Err(crate::EvalError::Exception(exception)) => assert!(exception.is_null()),
            other => panic!("{at:?}: execution was not terminated: {other:?}"),
        }
        Ok(())
    });
}

#[test]
fn panics_are_internal_errors_that_terminate_execution() {
    fn panicker<'s>(lock: &mut jsg::Lock<'s>) -> v8::Local<'s, v8::Value> {
        let global = lock.global_object();
        global.get(lock, "panicker").unwrap()
    }
    assert_panic_is_an_internal_error(PanicAt::Serialize, |lock, _data| {
        let value = panicker(lock);
        jsg::ser::serialize(lock, value).map(drop)
    });
    assert_panic_is_an_internal_error(PanicAt::Serialize, |lock, _data| {
        let value = panicker(lock);
        Harness::cpp_try_serialize(lock, value).map(drop)
    });
    for at in [PanicAt::Deserialize, PanicAt::AfterRead] {
        assert_panic_is_an_internal_error(at, |lock, data| {
            jsg::ser::deserialize(lock, data).map(drop)
        });
        assert_panic_is_an_internal_error(at, |lock, data| {
            Harness::cpp_try_deserialize(lock, data).map(drop)
        });
    }
}

#[test]
fn a_serializable_callable_resource_writes_itself_under_an_external_handler() {
    Harness::new().run_in_context(|lock, ctx| {
        let callable = jsg::Rc::new(lock, CallablePoint { x: 7 });
        ctx.set_global(lock, "callable", callable);
        let value = eval(lock, ctx, "callable");
        // Written by the resource, not handed to the handler as a function: no reader without
        // the handler could read what the handler writes.
        let data = Harness::cpp_try_serialize_with_external_handler(lock, value).unwrap();
        super::assert_read(
            lock,
            ctx,
            &data,
            "v !== callable && typeof v === 'function' && v() === 7",
        );
        // Without a handler, V8 refuses to write a function before it asks the delegate, as it
        // does for a callable C++ type.
        let exception = serialize_exception(lock, ctx, "callable");
        assert_error(
            lock,
            ctx,
            exception,
            "DataCloneError",
            "#<CallablePoint> could not be cloned.",
        );
        Ok(())
    });
}

#[test]
fn write_value_fails_while_execution_is_terminating() {
    Harness::new().run_in_context(|lock, ctx| {
        let writer = jsg::Rc::new(lock, TerminatingWriter);
        ctx.set_global(lock, "writer", writer);
        // The harness reports a termination as a failure or as a null exception.
        match ctx.eval_raw(lock, "writer.serialize(writer)") {
            Err(crate::EvalError::EvalFailed) => {}
            Err(crate::EvalError::Exception(exception)) => assert!(exception.is_null()),
            other => panic!("the script was not terminated: {other:?}"),
        }
        assert!(WRITE_VALUE_FAILED_WHILE_TERMINATING.load(Ordering::SeqCst));
        Ok(())
    });
}

#[test]
fn read_value_fails_while_an_exception_is_pending() {
    Harness::new().run_in_context(|lock, ctx| {
        let reader = jsg::Rc::new(lock, PendingReader);
        ctx.set_global(lock, "reader", reader);
        let value = eval(lock, ctx, "reader");
        let data = jsg::ser::serialize(lock, value).unwrap();
        assert_deserialization_throws(lock, ctx, &data, "RangeError", "thrown before the read");
        assert!(READ_VALUE_FAILED_WHILE_PENDING.load(Ordering::SeqCst));
        Ok(())
    });
}

#[test]
fn u64s_and_the_version_are_read_back() {
    Harness::new().run_in_context(|lock, ctx| {
        let latest = header(lock)[1];
        let wide = jsg::Rc::new(
            lock,
            Wide {
                value: u64::MAX,
                version: 0,
            },
        );
        ctx.set_global(lock, "wide", wide);
        assert_round_trip(
            lock,
            ctx,
            "wide",
            &format!("v.describe() === '{} {latest}'", u64::MAX),
        );
        let value = eval(lock, ctx, "wide");
        let options = jsg::ser::SerializeOptions { version: Some(13) };
        let data = jsg::ser::serialize_with_options(lock, value, options).unwrap();
        super::assert_read(
            lock,
            ctx,
            &data,
            &format!("v.describe() === '{} 13'", u64::MAX),
        );
        Ok(())
    });
}

#[test]
fn a_registration_that_panics_registers_no_tag() {
    // Registers Point.
    let harness = Harness::new();
    // HalfClash's own tag is new; its old one is Point's.
    let registered = catch_unwind(AssertUnwindSafe(
        jsg::ser::register_deserializable::<HalfClash>,
    ));
    assert!(registered.is_err());
    harness.run_in_context(|lock, ctx| {
        let half_clash = jsg::Rc::new(lock, HalfClash);
        ctx.set_global(lock, "halfClash", half_clash);
        let value = eval(lock, ctx, "halfClash");
        let data = jsg::ser::serialize(lock, value).unwrap();
        let exception = deserialize_exception(lock, &data);
        ctx.set_global(lock, "e", exception);
        assert!(
            ctx.eval::<bool>(lock, "e.message.startsWith('internal error')")
                .unwrap()
        );
        // Point's readers are untouched.
        set_point(lock, ctx, "point", "p");
        assert_round_trip(lock, ctx, "point", "v.describe() === '3 4 p'");
        Ok(())
    });
}
