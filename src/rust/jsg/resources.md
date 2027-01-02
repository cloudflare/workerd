# Rust JSG resources

How to define a resource: lifecycle, GC, cells, external memory, resources created by C++,
startup snapshots, constructors, properties, disposers, callable and iterable resources, static
constants and nested types. Macro syntax is in [`jsg-macros/README.md`](../jsg-macros/README.md).

## Resources

Rust resources integrate with V8's garbage collector through the existing C++ `Wrappable` infrastructure — the same GC system that C++ `jsg::Rc<T>` and `jsg::Object` use.

```rust
use jsg_macros::{jsg_resource, jsg_method};

#[jsg_resource]
struct MyResource {
    name: String,

    // jsg::Rc<T> fields — strong GC edges, automatically traced
    child: jsg::Rc<OtherResource>,
    maybe_child: Option<jsg::Rc<OtherResource>>,
    nullable_child: jsg::Nullable<jsg::Rc<OtherResource>>,
    optional_nullable_child: jsg::NullOrUndefined<jsg::Rc<OtherResource>>,

    // jsg::Weak<T> fields — weak reference, does not keep the target alive
    observer: jsg::Weak<OtherResource>,

    // jsg::v8::TracedGlobal<T> fields — JS value traced with strong↔weak dual-mode switching.
    // Allows GC to detect and collect back-reference cycles (e.g. a stored callback
    // that closes over the resource's own JS wrapper).
    // Must be wrapped in jsg::Cell<_> for interior mutability (trace takes &self).
    callback: jsg::Cell<Option<jsg::v8::TracedGlobal<jsg::v8::Value>>>,
}

#[jsg_resource]
impl MyResource {
    #[jsg_method]
    fn get_name(&self) -> Result<String, jsg::Error> {
        Ok(self.name.clone())
    }
}
```

A Rust resource's wrapper is identified by its CppHeap pointer tag, `kRustResourceWrappableTag`
(`src/workerd/jsg/wrappable-tag.h`). A `#[jsg_method]` is registered with the type's
`v8::Signature`, which V8 checks before calling it. Callbacks registered without one (accessors,
inspect properties, wildcard interceptors and `#[jsg_callable]` call handlers) get any value as
their receiver. So every `&self` callback resolves its receiver with `jsg::v8::resolve_receiver`,
which accepts any value and returns `None` for one that is not a wrapper of the type: a method
callback registered without the signature throws `TypeError: Illegal invocation` rather than
aborting.

The receiver and an argument are unwrapped differently. `this` must be a wrapper of the type
itself (`Rc::try_from_wrapper`), but a `jsg::Rc<R>` argument (`FromJS`) also accepts an object
that inherits from one, such as `Object.create(wrapper)`, as C++ JSG's
`FindInstanceInPrototypeChain()` does (`WrappableRc::from_js_in_prototype_chain` in `v8.rs`).

### Lifecycle

```rust
// Create a resource of the lock's isolate
let resource = jsg::Rc::new(&mut lock, MyResource { ... });

// Convert to a JS object (uses cached FunctionTemplate)
let js_obj = resource.to_js(&mut lock)?;

// Convert from JS back to a Ref
let r: jsg::Rc<MyResource> = jsg::Rc::from_js(&mut lock, js_val)?;
```

### Reaching the resource from a callback

A method's `&self` is only valid during the call. Code that runs later, such as a promise
reaction or a function the method creates, needs its own reference to the resource. For that,
write `this: jsg::Rc<Self>` as the first parameter instead of `&self`. It is a `jsg::Rc` of the
resource the method was called on, like `JSG_THIS` in C++ JSG. Clone it into whatever runs
later. Like any `jsg::Rc`, it lends the resource only with a lock (`this.get(lock)`), so a method
that reads the resource takes the lock after `this`.

```rust
#[jsg_resource]
struct Task {
    scheduled: Cell<bool>,
}

#[jsg_resource]
impl Task {
    /// Runs the task later: `scheduler` keeps a `jsg::Rc` of it until then.
    #[jsg_method]
    fn schedule(this: jsg::Rc<Self>, lock: &mut jsg::Lock<'_>, scheduler: jsg::Rc<Scheduler>) {
        this.get(lock).scheduled.set(true);
        scheduler.get(lock).tasks.borrow_mut(lock).push(this);
    }
}
```

Whatever holds the `jsg::Rc` must visit it in its `Traced::trace`, just as a resource visits
its `jsg::Rc` fields. A field it later moves the `jsg::Rc` out of, for example to run the
task, is a `jsg::Cell` or `jsg::RefCell` (here `tasks: jsg::RefCell<Vec<jsg::Rc<Task>>>`),
which make the `jsg::Rc` strong on the way out; see [Cells](#cells).

Don't give the callback the resource's state through an `std::rc::Rc` instead, which a resource
can't hold anyway. See [Safety rules](safety.md), rules 2 and 5.

The callback's `jsg::Rc` keeps the resource alive, even after JavaScript drops the resource.
Cycles are fine if they go through a `TracedGlobal`: if the resource holds the callback in a
`TracedGlobal`, GC collects both once JavaScript drops them. A cycle through a
`jsg::v8::Global` is never collected. If the callback shouldn't keep the resource alive, give
it a `jsg::Weak<Self>` (`this.downgrade(lock)`) instead.

Calling the method on something that isn't a resource of this type throws a `TypeError`, as it
does for `&self` methods. A method that takes `this` has no Fast API callback.

### Cells

A resource's methods take `&self`, so state that changes after construction lives in a cell.
For traced state, that is a `jsg::Cell` or a `jsg::RefCell`:

- `jsg::Cell<T>` moves its value in and out whole, like `std::cell::Cell`: `set(value)`,
  `take(lock)` and `replace(lock, value)`.
- `jsg::RefCell<T>` hands out borrows, like `std::cell::RefCell`: `borrow()` and
  `borrow_mut(lock)`.

`take`, `replace` and `borrow_mut` take the lock and detach what leaves the cell from its owner, as
a typed promise's reaction does with its value: every `jsg::Rc` and `TracedGlobal` in it is strong
again and forgets its owner. `borrow_mut` detaches the whole value, since the borrower can move any
of it out. GC visits a `jsg::Rc` or a `TracedGlobal` where it finds it, and once the owner is
reachable only through its wrapper the visit makes the reference weak and leaves it to the owner's
trace. Moved out of the owner by a plain Rust move, the reference would be neither strong nor
traced. The cells make it strong before it can leave, so whatever a method takes out, or pops from a
borrowed `Vec`, stays valid for as long as the method holds it. A reference that stays in the cell
is made weak again by the next GC visit. Everything in a mutably borrowed `jsg::RefCell` is strong,
so a GC that runs during the borrow, which cannot look inside, loses nothing.

```rust
#[jsg_resource]
struct Scheduler {
    pending: jsg::Cell<Option<jsg::Rc<Task>>>,
    queue: jsg::RefCell<Vec<jsg::Rc<Task>>>,
}

#[jsg_resource]
impl Scheduler {
    #[jsg_method]
    fn run(&self, lock: &mut jsg::Lock<'_>) {
        if let Some(task) = self.pending.take(lock) {
            task.get(lock).run(lock); // `task` is strong, whatever ran in between
        }
        // Moved out of the borrow first, so that `run`, which can run JavaScript, doesn't find
        // the queue borrowed.
        let tasks = std::mem::take(&mut *self.queue.borrow_mut(lock));
        for task in tasks {
            task.get(lock).run(lock);
        }
    }
}
```

`std::cell::Cell` and `std::cell::RefCell` are `Traced` only for types that hold no GC
references, which the marker trait `jsg::HoldsNoGcReferences` marks; a `jsg::Rc` or a
`TracedGlobal` in one is a compile error. It is exactly `Traced` + `jsg::NoGcReferences`, which
says the same of a type GC never traces, and can't be implemented by hand. Wrappers and
collections have `NoGcReferences` when their contents do, and `#[jsg_traced]`, `#[jsg_struct]`
and `#[jsg_oneof]` derive it when every field or variant has it, so for them it can't be claimed
by hand. `#[jsg_no_gc_references]` derives it for a struct or enum that is not `Traced`, such as
the value of an `IoContext`'s `IoOwned`, which nothing traces and which may hold something GC must
not drop, such as a `kj_rs::LoopChecked`. `Traced::holds_gc_references()` gives the same answer
where generic code can't ask for the bound. It is hidden, true by default and false in every
`HoldsNoGcReferences` impl; `wrap_opaque` reads it to wrap a value with no strong reference, as
C++ `wrapOpaque()` does. So a `jsg::Rc` or `TracedGlobal` that leaves a traced
field of a live resource is strong, unless a hand-written `impl Traced` reaches it through a std
cell; see [Safety rules](safety.md), rule 2, for the exceptions.

### GC Behavior

- **No JS wrapper**: Dropping the last `Rc` under the isolate lock immediately destroys the resource (no GC needed).
- **With JS wrapper**: Dropping all `Rc`s makes the wrapper eligible for V8 GC. When collected, the resource is destroyed.
- **Tracing**: The `#[jsg_resource]` macro auto-generates `Traced::trace` and calls it on every field:

| Field type | Traced? | Notes |
|---|---|---|
| `jsg::Rc<T>` | Yes — strong edge | Keeps target alive through GC |
| `Option<jsg::Rc<T>>` | Yes — when `Some` | |
| `jsg::Nullable<jsg::Rc<T>>` | Yes — when `Some` | |
| `jsg::NullOrUndefined<jsg::Rc<T>>` | Yes — when `Some` | |
| `jsg::LenientOption<jsg::Rc<T>>` | Yes — when `Some` | |
| `jsg::Cell<Option<jsg::Rc<T>>>` | Yes — when `Some` | Use `jsg::Cell` when the field is set after construction; `take` and `replace` make the `Rc` strong |
| `jsg::Cell<jsg::Nullable<jsg::Rc<T>>>` | Yes — when `Some` | |
| `jsg::Cell<jsg::NullOrUndefined<jsg::Rc<T>>>` | Yes — when `Some` | |
| `jsg::RefCell<Vec<jsg::Rc<T>>>` | Yes — each element | Use `jsg::RefCell` when the field is changed in place; `borrow_mut` makes every `Rc` strong |
| `Cell<T>` / `RefCell<T>` where `T` holds a `jsg::Rc` or a `TracedGlobal` | Compile error — no `Traced` impl | Use `jsg::Cell` / `jsg::RefCell` ([Cells](#cells)) |
| `Vec<jsg::Rc<T>>` | Yes — each element | Iterates and visits every `Rc` in the vec |
| `HashMap<K, jsg::Rc<T>>` | Yes — each value | Iterates `.values()` and visits each `Rc` |
| `BTreeMap<K, jsg::Rc<T>>` | Yes — each value | Iterates `.values()` and visits each `Rc` |
| `jsg::Dict<jsg::Rc<T>>` | Yes — each value | Visits the value of every entry |
| `HashSet<jsg::Rc<T>>` | Yes — each element | Iterates and visits every `Rc` |
| `BTreeSet<jsg::Rc<T>>` | Yes — each element | Iterates and visits every `Rc` |
| `jsg::Cell<Vec<jsg::Rc<T>>>` | Yes — each element | `jsg::Cell` variant of above |
| `jsg::Cell<HashMap<K, jsg::Rc<T>>>` | Yes — each value | `jsg::Cell` variant of above |
| Same patterns with `jsg::v8::TracedGlobal<T>` | Yes | All collection forms work with `TracedGlobal<T>` too, in `jsg::` cells |
| `jsg::v8::TracedGlobal<T>` | Yes — dual strong/traced | Enables cycle collection; see below |
| `Option<jsg::v8::TracedGlobal<T>>` | Yes — when `Some` | |
| `jsg::Nullable<jsg::v8::TracedGlobal<T>>` | Yes — when `Some` | |
| `jsg::NullOrUndefined<jsg::v8::TracedGlobal<T>>` | Yes — when `Some` | |
| `jsg::Cell<jsg::v8::TracedGlobal<T>>` | Yes — dual strong/traced | Required when set after construction; `replace` makes the handle strong again |
| `jsg::Cell<Option<jsg::v8::TracedGlobal<T>>>` | Yes — when `Some` | |
| `jsg::Weak<T>` | No | Doesn't keep target alive |
| `jsg::v8::Global<T>` | Compile error — no `Traced` impl | Use `TracedGlobal<T>` in resource fields |
| `jsg::TracedAsyncContextFrame` | Yes — like `TracedGlobal<T>` | Nothing to trace for the root frame |
| `jsg::AsyncContextFrame` | Compile error — no `Traced` impl | Use `TracedAsyncContextFrame` in resource fields |
| `std::sync::Arc<T>`, `std::sync::Mutex<T>` | No | Only for `T: HoldsNoGcReferences`, and `Sync` for `Arc` |
| `jsg::ExternalMemoryAdjustment`, `jsg::ExternalMemoryTarget` | No | Hold no GC reference; see [External memory](#external-memory) |
| `std::rc::Rc<T>` | Compile error — not `Send`, so not `Traced` | Share a resource through a `jsg::Rc` or `jsg::Weak`, and plain data with a future through an `Arc` ([Safety rules](safety.md), rules 2 and 5) |
| Any `T: Traced` | Depends on `T` | `#[jsg_resource]` calls `Traced::trace` on every field |

- **Cells for interior mutability**: `Traced::trace` takes `&self`. Fields that need to be mutated after construction (e.g. a callback set in a method) use a cell: `jsg::Cell<T>` or `jsg::RefCell<T>` for a field that holds a `jsg::Rc` or a `TracedGlobal`, and `std::cell::Cell<T>` or `RefCell<T>` for anything else; see [Cells](#cells).
- **`Traced` drives field tracing**: `#[jsg_resource]` now traces every named field via `Traced::trace(&self.field, visitor)`. Types with no GC edges use no-op `Traced` impls, which `#[jsg_traced]` generates for a struct or enum whose fields all hold no GC references (and `jsg::jsg_traced_unchecked!` for a type whose fields can't implement the marker); `trace` has no default, so a hand-written impl can't leave it out. Wrappers/collections delegate recursively.
- **Nested wrappers are supported by composition**: `Option<Vec<jsg::Rc<T>>>` works as long as each layer implements `Traced`.
- **`#[jsg_resource(custom_trace)]`**: suppresses the generated `Traced` impl so you can write your own. `GarbageCollected` (`memory_name`), `Type`, `ToJS`, and `FromJS` are still generated.
- **Startup snapshots**: `#[jsg_resource(snapshot_stateless)]` declares that any fresh instance of the type is interchangeable with any other, as C++ `jsgSnapshotStateless` does, and requires `Default`. It generates a `jsg::SnapshotTransfer` impl with an empty snapshot; a type with state implements `SnapshotTransfer` itself. See [Startup snapshots](#startup-snapshots).
- **Heap snapshots**: every resource is a node of its own, linked to its JavaScript wrapper, as a C++ resource is. `#[jsg_resource(memory_info)]` has it also report its fields through a `jsg::VisitForMemoryInfo` impl generated from the named fields (`#[jsg_memory_info(skip)]` leaves one out), the counterpart of C++ `visitForMemoryInfo`; `#[jsg_resource(custom_memory_info)]` takes a hand-written impl instead, which reports with `tracker.track_field(c"name", &self.field)` for any `jsg::MemoryInfo`; a helper type implements `jsg::MemoryRetainer`, the counterpart of `JSG_MEMORY_INFO`, and registers it with `jsg::jsg_memory_retainer!`. See `memory.rs` and [`jsg-macros/README.md`](../jsg-macros/README.md#heap-snapshots).
- **`jsg::v8::TracedGlobal<T>` cycle collection**: Uses the same strong↔traced dual-mode as C++ `jsg::V8Ref<T>`. While the parent resource has strong Rust refs the JS handle stays strong. Once all Rust `Rc`s are dropped, `visit_traced_global` downgrades the handle to a `v8::TracedReference` that cppgc can follow — allowing cycles (e.g. a resource holding a callback that captures its own wrapper) to be detected and collected.
- **Circular references** through `jsg::Rc<T>` are **not** collected, matching C++ `jsg::Rc<T>` behavior.

### Dropping references

An `Rc` holds its C++ `Wrappable`, whose allocation holds the resource, in a `kj::Rc`, and a `Weak`
holds a `kj::WeakRc` of it. None of their reference counts is atomic: the isolate lock is what keeps
two threads from updating them at once. Releasing a strong reference may also touch the resource's
wrapper. Yet an `Rc` or a `Weak` can be dropped without the lock, for example by C++ code that
owns the Rust object holding it. So each one keeps the state of the isolate its resource was
created in, which the `Realm` shares with every persistent handle of it, and a drop:

- under the isolate lock, releases the reference at once, even while the isolate is torn down,
  until it is about to be disposed. So what teardown drops is destroyed under the lock, as C++
  JSG objects are, along with any resource it alone holds through a `jsg::Rc`;
- without the lock, on any thread, moves its parts into a queue without touching any count, and
  the next `IsolateBase::Lock` releases them, before it resets the queued handles of `Global`s and
  `TracedGlobal`s. Until then the reference keeps the resource alive, as a C++ `jsg::Ref` in the
  deferred destruction queue does;
- once the `Realm` is dropped, without the lock, keeps the reference until the isolate is
  disposed. Until then the thread holding the lock still detaches wrappers and destroys the
  `CppgcShim`s that own `Wrappable`s. Once the isolate is disposed, the kept references are
  released, and so are later drops. Those releases only give back the counts, with no wrapper
  left to update. No lock serializes them, so they go through the queue, which one thread at a
  time drains. Nothing else touches the counts by then: every other operation takes a lock of
  the isolate, and panics once its `Realm` is dropped.

### External memory

A resource reports memory it owns outside the V8 heap through `jsg::ExternalMemoryAdjustment`,
using the same accounting as C++ JSG. Create an adjustment under the isolate lock, keep it in a
field, and use `set(total)` as the allocation size changes:

```rust
#[jsg_resource]
struct ExternalBuffer {
    data: RefCell<Vec<u8>>,
    external_memory: RefCell<jsg::ExternalMemoryAdjustment>,
}

let external_memory = lock.external_memory_adjustment(data.len());
// ... and when the buffer grows:
self.external_memory.borrow_mut().set(data.len());
```

Keep one adjustment per resource for its significant native allocations, updated at construction,
growth, and release. Each adjustment allocates an FFI wrapper and holds an atomic reference to the
target; avoid creating one per string or small allocation, or updating it on every small change.

Adjustments are `Send` and `Sync` and can be updated or dropped on any thread. Dropping one removes
its charge, including when V8 collects the resource. To create adjustments without the lock, first
obtain an `ExternalMemoryTarget` with `lock.external_memory_target()`, then call
`target.adjustment(amount)` on any thread. Both types can outlive the isolate; after its destruction,
updates no longer reach V8.

Use `adjust(delta)` when tracking changes rather than a total. Lowering an adjustment below zero
returns an internal error and leaves the amount unchanged, matching C++. An amount or change of
32 GiB or more aborts the process, including after isolate destruction.

External memory accounting is separate from heap snapshots: a resource reports its allocations
through `visit_for_memory_info`. See [`external_memory.rs`](external_memory.rs) for reporting and
deferral details.

### Creating resources from C++

C++ code that creates a Rust resource, for example to pass it to JavaScript as a handler argument,
calls an `extern "Rust"` function in the crate that defines the resource. The function returns the
resource's wrapper through `jsg::v8::run_ffi_callback`, which enters the caller's scope. If the
closure fails or panics, it returns an empty handle with an exception pending, which C++
propagates:

```rust
#[cxx::bridge(namespace = "workerd::rust::my_api")]
mod ffi {
    #[namespace = "workerd::rust::jsg"]
    unsafe extern "C++" {
        include!("workerd/rust/jsg/ffi.h");
        type Isolate = jsg::v8::ffi::Isolate;
        type Local = jsg::v8::ffi::Local;
        type MaybeLocal = jsg::v8::ffi::MaybeLocal;
    }

    extern "Rust" {
        unsafe fn my_resource_new(isolate: *mut Isolate, label: &str) -> MaybeLocal;
        unsafe fn is_my_resource(isolate: *mut Isolate, value: Local) -> KjMaybe<bool>;
    }
}

use kj_rs::KjMaybe;

/// # Safety
/// C++ calls this with the isolate locked, a context entered and a `HandleScope` open.
unsafe fn my_resource_new(isolate: *mut ffi::Isolate, label: &str) -> ffi::MaybeLocal {
    use jsg::ToJS as _;
    // SAFETY: forwarded from the caller.
    unsafe {
        jsg::v8::run_ffi_callback(isolate, |lock| {
            let resource = jsg::Rc::new(lock, MyResource { label: label.to_owned() });
            resource.to_js(lock)
        })
    }
}

/// # Safety
/// As for `my_resource_new`, and `value` is a handle in the caller's scope.
unsafe fn is_my_resource(isolate: *mut ffi::Isolate, value: ffi::Local) -> KjMaybe<bool> {
    // SAFETY: forwarded from the caller.
    unsafe { jsg::resource::ffi_is::<MyResource>(isolate, value) }
}
```

- The wrapper owns the resource. C++ keeps it alive by holding the wrapper. For a typed reference,
  C++ holds a `RustRef<Tag>`, which `RustResourceWrapper` lets C++ JSG signatures take and return;
  see [`../jsg-cpp/AGENTS.md`](../jsg-cpp/AGENTS.md). Without one, C++ holds the wrapper in a
  `jsg::JsRef` (or a `v8::Global`) and checks its type with a function like `is_my_resource`.
- `jsg::resource::ffi_is::<R>` returns `kj::none`, as `v8::Maybe<bool>` returns `Nothing`, when an
  exception is pending: the check panicked, leaving an internal error pending and execution
  terminating. C++ propagates it as `jsg::JsExceptionThrown`; throwing a `TypeError` for a
  mismatch instead would replace the termination:

  ```c++
  KJ_IF_SOME(isMine, rust::my_api::is_my_resource(isolate, value)) {
    JSG_REQUIRE(isMine, TypeError, "expected a MyResource");
  } else {
    throw jsg::JsExceptionThrown();
  }
  ```

- `jsg::resource::is::<R>` creates no `jsg::Rc`, so use it rather than a conversion to `jsg::Rc`
  when only the type matters.
- The resource's template comes from the isolate's Rust `Realm`, which `Worker::Isolate` creates
  for every worker isolate.

Tested by `src/rust/jsg-test/tests/resource_from_cpp.rs`, through a C++ helper that holds the
wrapper only in a `v8::Global` across a full GC.

### Startup snapshots

A Worker whose top level leaves a resource reachable can start from a V8 startup snapshot
([`docs/startup-snapshot.md`](../../../docs/startup-snapshot.md)) only if the resource's type
implements `jsg::SnapshotTransfer`, the counterpart of C++ `Wrappable::snapshotClone()`. The
zygote calls `snapshot()` on the live instance and stores the `Snapshot` it returns, which holds
no GC reference and is `Send` and `Sync`, as the threads of the Workers started from it read it.
Each Worker started from the snapshot calls `restore()` on it, with no lock, and attaches the
result to the restored wrapper. A type without the impl makes the Worker start without the
snapshot. `#[jsg_resource(snapshot_stateless)]` implements it for a `Default` type with no state,
such as `UrlUtil`; a type with state copies it into its `Snapshot`:

```rust
impl jsg::SnapshotTransfer for Point {
    type Snapshot = (f64, f64);

    fn snapshot(&self) -> (f64, f64) {
        (self.x, self.y)
    }

    fn restore(&(x, y): &(f64, f64)) -> Self {
        Self { x, y }
    }
}
```

A restored instance is new, so a `jsg::Rc` it holds would not be to the resource behind the
restored wrapper that JavaScript sees. `snapshot_references()` lists the references whose identity
JavaScript can observe, and `snapshot_relink()` takes the restored resources in the same order,
with a lock, as C++ `snapshotReferences()` and `snapshotRelink()` do. `RestoredReferences::next`
returns `None` for a resource the snapshot did not carry, such as one the context reaches only
through Rust, which the instance then rebuilds from its own `Snapshot`; see
`jsg-test/tests/startup_snapshot.rs`.

A function that `v8::Function::from_callback` creates carries over a snapshot. One that
`v8::Function::new` creates, and a pending promise reaction, fail the zygote, as a function
that C++ JSG wraps does: the Wrappable that owns their data has no snapshot form.

## Constructors

To allow JavaScript to create instances of a resource via `new MyResource(args)`, mark a static method with `#[jsg_constructor]`:

```rust
use jsg_macros::{jsg_resource, jsg_method, jsg_constructor};

#[jsg_resource]
struct Greeting {
    message: String,
}

#[jsg_resource]
impl Greeting {
    #[jsg_constructor]
    fn constructor(message: String) -> Self {
        Self { message }
    }

    #[jsg_method]
    fn get_message(&self) -> String {
        self.message.clone()
    }
}
// JS: let g = new Greeting("hello"); g.getMessage() === "hello"
```

**Rules:**

- The method must be static (no `self` receiver) and must return `Self` or `Result<Self, E>`. An `Err` is converted with `Into<jsg::Error>` and thrown to the caller, as for `#[jsg_method]`.
- Only one `#[jsg_constructor]` is allowed per impl block.
- The first parameter may be `&mut Lock` (or `&mut jsg::Lock`) if the constructor needs isolate access; it is not exposed as a JS argument.
- If no `#[jsg_constructor]` is present, `new MyResource()` throws an `Illegal constructor` error, matching C++ JSG behavior.
- Calling the constructor without `new` throws a `TypeError`, matching C++ JSG behavior.

## Properties

Three macros expose properties on resource types: `#[jsg_property]` for prototype accessors,
instance data properties and lazily computed instance data properties, `#[jsg_inspect_property]`
for debug-only symbol-keyed properties, and `#[jsg_wildcard_property]` for properties of any name
(see [Wildcard properties](#wildcard-properties)).

Full reference documentation (arguments, naming rules, compat-flag behavior, examples) lives in
**[`jsg-macros/README.md`](../jsg-macros/README.md#jsg_propertyplacement-name----readonly)**.
The summary below covers the most common patterns:

```rust
use std::cell::{Cell, RefCell};
use jsg_macros::{jsg_resource, jsg_property, jsg_inspect_property};

#[jsg_resource]
impl Counter {
    // Prototype property (on the proto chain; use this in almost all cases)
    #[jsg_property(prototype)]
    pub fn get_value(&self) -> u32 { /* ... */ }

    #[jsg_property(prototype)]
    pub fn set_value(&self, v: u32) { /* ... */ }

    // Read-only prototype property (no paired `set_value`)
    #[jsg_property(prototype, readonly)]
    pub fn get_label(&self) -> String { /* ... */ }

    // Own data property (use sparingly; inhibits minor-GC)
    #[jsg_property(instance)]
    pub fn get_id(&self) -> String { /* ... */ }

    // Own data property computed on first access, then stored (use sparingly, as above)
    #[jsg_property(lazy_instance)]
    pub fn get_details(&self) -> Vec<String> { /* ... */ }

    // Inspect-only: shown by util.inspect() / console.log, invisible to JS
    #[jsg_inspect_property]
    pub fn debug_info(&self) -> String { /* ... */ }
}
```

Methods **must** start with `get_` (getter) or `set_` (setter). The prefix is stripped for the
JS name. Omitting the setter (or adding `readonly`) makes a `prototype` or `instance` property
read-only. A `lazy_instance` property has no setter and is writable unless marked `readonly`.

### Wildcard properties

`#[jsg_wildcard_property]`, the equivalent of C++ JSG's `JSG_WILDCARD_PROPERTY`, answers reads
of string-named properties that neither the object nor its prototypes have:

```rust
#[jsg_resource]
impl Headers {
    // `None` if there is no such property.
    #[jsg_wildcard_property]
    pub fn get_named(&self, name: String) -> Option<String> { /* ... */ }
}
```

A wildcard property behaves as in C++ JSG:

- The method takes `&self`, optionally `lock: &mut jsg::Lock`, and the name as a `String`,
  `&str`, `jsg::Wtf8String` or `&jsg::Wtf8String`. As in C++ JSG, which copies the name out of
  V8 as a C string, the name ends at its first NUL, so `obj['a\0b']` is looked up as `a`. It
  returns `Option<T>` or `Result<Option<T>, E>`, or an alias of either. A type has at most one,
  though `custom_members` may choose between several by compatibility flag.
- Properties of the object and its prototypes, such as methods and `toString`, take precedence;
  the method is called only for names that neither has.
- Only string names reach it. A symbol, or an integer key such as `obj[1]`, is looked up as
  usual.
- Besides reads, `name in obj`, `Reflect.has()`, `propertyIsEnumerable()` and assignment ask
  V8 whether the property exists, which calls the method too. So the method must not have side
  effects, and an error it returns is thrown from those as well.
- A read throws an error from converting the value with `ToJS` as it throws one the method
  returns. Only reads convert the value; `name in obj` and the other existence checks don't.
- Assignment and `Object.defineProperty()` define an own property, which then takes precedence.
- Wildcard properties are not own properties: `hasOwnProperty()` is false,
  `Object.getOwnPropertyDescriptor()` is undefined, `delete` has no effect on them, and
  `Object.keys()`, `for...in` and spreading omit them. `propertyIsEnumerable()` is true for them
  all the same.
- An object that inherits from the resource, as `Object.create(obj)` does, reads them too.
- A wildcard property named `then` makes the object a thenable, which `await` would call.
  Return `None` for `then` unless that is intended.

## Explicit resource management

`#[jsg_dispose]` installs a method as `Symbol.dispose` of the prototype, which `using` calls when
the variable goes out of scope, like C++ JSG's `JSG_DISPOSE`. `#[jsg_async_dispose]` installs one
as `Symbol.asyncDispose`, which `await using` calls and whose returned promise it awaits, like
`JSG_ASYNC_DISPOSE`:

```rust
#[jsg_resource]
impl Connection {
    // close() and [Symbol.dispose](), like JSG_METHOD(close); JSG_DISPOSE(close);
    #[jsg_method]
    #[jsg_dispose]
    pub fn close(&self) { /* ... */ }
}

#[jsg_resource]
impl Flusher {
    // Only [Symbol.asyncDispose](). The Rust name is irrelevant: without #[jsg_method], the
    // method has no JavaScript name of its own.
    #[jsg_async_dispose]
    pub fn shutdown<'s>(&self, lock: &mut jsg::Lock<'s>) -> jsg::Result<jsg::Promise<'s, ()>> {
        /* ... */
    }
}
```

- The method takes `&self`, or `this: jsg::Rc<Self>` in its place, and is called like a
  `#[jsg_method]`, with the type's `v8::Signature`. It is a non-enumerable property of the
  prototype, with `.length` 0, that cannot be called with `new`. It may also be a
  `#[jsg_method]` or a `#[jsg_callable]`, but not a `#[jsg_property]`, an
  `#[jsg_inspect_property]` or a `#[jsg_wildcard_property]`, which are registered without the
  signature its callback uses.
- An async disposer should return a promise (`jsg::Promise<'s, T>` or
  `v8::Local<'s, v8::Promise>`, optionally in a `Result`). `await using` awaits whatever it
  returns, so any other value makes it a sync disposer that finishes a microtask later: write a
  `#[jsg_dispose]` instead, which `await using` calls too.
- A type has at most one disposer of each kind, as in C++ JSG. It may have both a sync and an
  async one, as Node.js's `readline/promises` `Interface` does, though C++ JSG discourages it:
  `using` calls only the sync one and `await using` prefers the async one. One method cannot be
  both. With automatic registration a second disposer of a kind is a compile error;
  `custom_members` may choose between several by compatibility flag, registering
  `Self::<name>_dispose_member()` or `Self::<name>_async_dispose_member()`, and registering two of
  a kind panics when the template is created.
- RTTI does not describe disposers. C++ RTTI does, but its TypeScript generator ignores them.

As for C++ JSG (see the comment on `JSG_DISPOSE` in `src/workerd/jsg/jsg.h`):

- Prefer `#[jsg_dispose]`: `await using` accepts a sync disposer too.
- Disposal usually runs because the scope threw. Expose clean shutdown as an explicit method, and
  make the disposer only release the resource.
- The disposer is not told about the exception, and an error it returns replaces the exception,
  which becomes the `suppressed` of a `SuppressedError`.
- JavaScript can call the disposer directly, any number of times, so it must be idempotent. It
  must also be safe to re-enter: a disposer that runs JavaScript, such as a callback or an event
  listener, can be called again before it returns. Mark the resource disposed before calling out,
  so the nested call finds nothing left to do, and hold no `RefCell` borrow across the call.

## Callable resources

`#[jsg_callable]`, the equivalent of C++ JSG's `JSG_CALLABLE`, makes the instances of a resource
type callable as functions:

```rust
#[jsg_resource]
impl Statement {
    // `statement(1, 2)` runs the method.
    #[jsg_callable]
    pub fn run(&self, lock: &mut jsg::Lock, a: f64, b: Option<f64>) -> String {
        /* ... */
    }
}
```

A callable resource behaves as in C++ JSG:

- The method takes `&self`, or `this: jsg::Rc<Self>` in its place, and otherwise has the shape
  of a `#[jsg_method]`: an optional `lock: &mut jsg::Lock`, then the JavaScript arguments, which
  are converted as a method's are. An argument error names the method `(called as function)`.
  A type is callable at most one way, though `custom_members` may choose between several by
  compatibility flag. The method may also be a `#[jsg_method]`, to be callable both ways.
- The method is the call handler of the instance template (V8 `SetCallAsFunctionHandler`).
- The method runs whether the instance is called with or without `new`. With `new`, V8 16.0.66
  and later throw a `TypeError` after the method returns, unless it returned an object.
- `this` is always the instance, however the call names it: a callable read from another object
  (`const f = obj.method; f()`), or called with `Reflect.apply()` and another receiver, still runs
  on the instance. The resource cannot tell how it was called.
- `typeof` is `"function"`, but the instance is an ordinary instance of the resource type: its
  prototype is the type's prototype, not `Function.prototype`, so it has no `call`, `apply` or
  `bind`, and `instanceof Function` is false.
- Only the instance is callable: an object that inherits from it, as `Object.create(obj)` does,
  is not.
- With a [wildcard property](#wildcard-properties) as well, every property can be callable, which
  is how C++ JSG's RPC stubs are built.
- RTTI describes the method as the type's call signature (the `callable` of its structure), as
  C++ RTTI describes a `JSG_CALLABLE`. The TypeScript generator does not read it, so C++ types
  declare their call signatures with `JSG_TS_OVERRIDE`.

## Iterable resources

`#[jsg_iterable]`, the equivalent of C++ JSG's `JSG_ITERABLE`, makes a method the
`[Symbol.iterator]()` of a resource type, so its instances work with `for...of`, spread,
destructuring and `Array.from()`. `inherit_intrinsic = IteratorPrototype` on the impl block, the
equivalent of `JSG_INHERIT_INTRINSIC(v8::kIteratorPrototype)`, makes an iterator type inherit
from `Iterator.prototype`:

```rust
#[jsg_struct]
pub struct Next {
    pub done: bool,
    pub value: Option<Vec<String>>,
}

#[jsg_resource(inherit_intrinsic = IteratorPrototype)]
impl AttributesIterator {
    #[jsg_method]
    pub fn next(&self) -> Result<Next, jsg::Error> { /* ... */ }

    #[jsg_iterable]
    pub fn iterator(this: jsg::Rc<Self>) -> jsg::Rc<Self> {
        this
    }
}
```

They behave as in C++ JSG:

- The `#[jsg_iterable]` method takes `&self`, or `this: jsg::Rc<Self>` in its place, and
  otherwise has the shape of a `#[jsg_method]`. It is a method of the prototype keyed by
  `Symbol.iterator`, installed as a disposer is: not enumerable, unlike the type's other
  methods, and with the type's `v8::Signature`, so it throws `TypeError: Illegal invocation` on
  anything but an instance. It may also be a `#[jsg_method]`, as `entries()` often is; the two
  are separate functions. A type has at most one. It is registered as a `Member::Iterable`.
- The iterator is an object with a `next()` that returns `{ done, value }`; when `value` is
  `None`, a `#[jsg_struct]` leaves it out without `fast_jsg_struct`, and makes it an own
  `undefined` property with it, as C++ JSG does for a `jsg::Optional`. An error that
  `next()` returns is thrown to the code that is iterating, such as the `for...of` loop or an
  iterator helper, which stops.
- With `inherit_intrinsic = IteratorPrototype`, `Iterator.prototype` is the [[Prototype]] of the
  type's prototype (`FunctionTemplate::Inherit`), for every instance in every context. Instances get
  the iterator helpers (`map()`, `filter()`, `take()`, `toArray()`, ...), are `instanceof Iterator`,
  and are returned as they are by `Iterator.from()`. They also inherit
  `Iterator.prototype[Symbol.iterator]()`, which returns `this`, so such an iterator is iterable
  without a `#[jsg_iterable]`; C++ JSG iterators register `JSG_ITERABLE(self)` anyway, and a port
  can keep it.
- Without `set_to_string_tag`, a type has no `Symbol.toStringTag` of its own, so an iterator
  that inherits `Iterator.prototype` reads as `[object Iterator]`.
- A type inherits from at most one intrinsic. `custom_members` sets it with
  `registry.inherit_intrinsic(jsg::Intrinsic::IteratorPrototype)`, a setting of the structure
  like `registry.ts_override(..)`, and registers the iterator method with its factory
  `<name>_iterable_member()`. Two of either panic when the template is created.
- RTTI describes them as C++ RTTI does: the method as the structure's `iterator`, with
  `iterable` set, and the intrinsic as its `extends`, which the TypeScript generator declares as
  `[Symbol.iterator]()` and `extends Iterator<unknown>`.

## Static Constants

To expose numeric constants on a resource class (equivalent to `JSG_STATIC_CONSTANT` in C++), use `#[jsg_static_constant]` on `const` items inside a `#[jsg_resource]` impl block:

```rust
use jsg_macros::jsg_static_constant;

#[jsg_resource]
impl WebSocket {
    #[jsg_static_constant]
    pub const CONNECTING: i32 = 0;

    #[jsg_static_constant]
    pub const OPEN: i32 = 1;
}
// JS: WebSocket.CONNECTING === 0, instance.OPEN === 1
```

Constants are set on both the constructor and prototype as read-only, non-configurable properties per Web IDL. The name is used as-is (no camelCase conversion). Only numeric types are supported (`i8`..`i64`, `u8`..`u64`, `f32`, `f64`).

## Nested Types

To expose other resource types' constructors on a resource class (equivalent to `JSG_NESTED_TYPE` and `JSG_NESTED_TYPE_NAMED` in C++), list them in `nested_types(...)` on the `#[jsg_resource]` impl block:

```rust
#[jsg_resource(nested_types(Database, Stmt = Statement))]
impl Module {}
// JS: instance.Database, instance.Stmt
```

Each nested type's constructor is a property of the prototype, named after the type's JavaScript class name unless given a name. It is the same function as `jsg::resource::function_template_of::<T>()`, so `instanceof` works on instances created from Rust. A nested type without a `#[jsg_constructor]` throws `Illegal constructor` when called with `new`.

- Nested types are added to the prototype after its other members, so they come last in `Object.keys(prototype)`.
- As in C++ JSG, V8 names a function after the property through which it is first instantiated. The `name` of a renamed nested type's constructor is the property name if the constructor is first reached through that property, for every later access too.
- A resource type must not nest itself, directly or through other nested types. Creating its template panics, naming the types in the cycle.
- Listing a type twice without a name, or giving a name twice, does not compile. `nested_types(...)` on the struct, or together with `custom_members`, does not compile either.
