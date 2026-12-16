// Namespace for RPC utility types. Unfortunately, we can't use a `module` here as these types need
// to referenced by `Fetcher`. This is included in the "importable" version of the types which
// strips all `module` blocks.
declare namespace Rpc {
  // Branded types for identifying `WorkerEntrypoint`/`DurableObject`/`Target`s.
  // TypeScript uses *structural* typing meaning anything with the same shape as type `T` is a `T`.
  // For the classes exported by `cloudflare:workers` we want *nominal* typing (i.e. we only want to
  // accept `WorkerEntrypoint` from `cloudflare:workers`, not any other class with the same shape)
  export const __RPC_STUB_BRAND: '__RPC_STUB_BRAND';
  export const __RPC_TARGET_BRAND: '__RPC_TARGET_BRAND';
  export const __WORKER_ENTRYPOINT_BRAND: '__WORKER_ENTRYPOINT_BRAND';
  export const __DURABLE_OBJECT_BRAND: '__DURABLE_OBJECT_BRAND';
  export const __WORKFLOW_ENTRYPOINT_BRAND: '__WORKFLOW_ENTRYPOINT_BRAND';
  export interface RpcTargetBranded {
    [__RPC_TARGET_BRAND]: never;
  }
  export interface WorkerEntrypointBranded {
    [__WORKER_ENTRYPOINT_BRAND]: never;
  }
  export interface DurableObjectBranded {
    [__DURABLE_OBJECT_BRAND]: never;
  }
  export interface WorkflowEntrypointBranded {
    [__WORKFLOW_ENTRYPOINT_BRAND]: never;
  }
  export type EntrypointBranded =
    | WorkerEntrypointBranded
    | DurableObjectBranded
    | WorkflowEntrypointBranded;

  // Types that can be used through `Stub`s
  export type Stubable = RpcTargetBranded | ((...args: any[]) => any);

  // Types that can be passed over RPC
  // The reason for using a generic type here is to build a serializable subset of structured
  //   cloneable composite types. This allows types defined with the "interface" keyword to pass the
  //   serializable check as well. Otherwise, only types defined with the "type" keyword would pass.
  type Serializable<T> =
    // Structured cloneables
    | BaseType
    // Structured cloneable composites
    | Map<
        T extends Map<infer U, unknown> ? Serializable<U> : never,
        T extends Map<unknown, infer U> ? Serializable<U> : never
      >
    | Set<T extends Set<infer U> ? Serializable<U> : never>
    | ReadonlyMap<
        T extends ReadonlyMap<infer U, unknown> ? Serializable<U> : never,
        T extends ReadonlyMap<unknown, infer U> ? Serializable<U> : never
      >
    | ReadonlySet<T extends ReadonlySet<infer U> ? Serializable<U> : never>
    | ReadonlyArray<T extends ReadonlyArray<infer U> ? Serializable<U> : never>
    | {
        [K in keyof T]: K extends number | string ? Serializable<T[K]> : never;
      }
    // Special types
    | Stub<Stubable>
    // Serialized as stubs, see `Stubify`
    | Stubable;

  // Base type for all RPC stubs, including common memory management methods.
  // `T` is used as a marker type for unwrapping `Stub`s later.
  interface StubBase<T extends Stubable> extends Disposable {
    [__RPC_STUB_BRAND]: T;
    dup(): this;
  }
  export type Stub<T extends Stubable> = Provider<T> & StubBase<T>;

  // This represents all the types that can be sent as-is over an RPC boundary
  type BaseType =
    | void
    | undefined
    | null
    | boolean
    | number
    | bigint
    | string
    | TypedArray
    | ArrayBuffer
    | DataView
    | Date
    | Error
    | RegExp
    | ReadableStream<Uint8Array>
    | WritableStream<Uint8Array>
    | Request
    | Response
    | Headers;
  // Recursively rewrite all `Stubable` types with `Stub`s
  // prettier-ignore
  type Stubify<T> =
    T extends Stubable ? Stub<T>
    : T extends Map<infer K, infer V> ? Map<Stubify<K>, Stubify<V>>
    : T extends Set<infer V> ? Set<Stubify<V>>
    : T extends ReadonlyMap<infer K, infer V> ? ReadonlyMap<Stubify<K>, Stubify<V>>
    : T extends ReadonlySet<infer V> ? ReadonlySet<Stubify<V>>
    : T extends Array<infer V> ? Array<Stubify<V>>
    : T extends ReadonlyArray<infer V> ? ReadonlyArray<Stubify<V>>
    : T extends BaseType ? T
    // When using "unknown" instead of "any", interfaces are not stubified.
    : T extends { [key: string | number]: any } ? { [K in keyof T]: Stubify<T[K]> }
    : T;

  // Recursively rewrite all `Stub<T>`s with the corresponding `T`s.
  // Note we use `StubBase` instead of `Stub` here to avoid circular dependencies:
  // `Stub` depends on `Provider`, which depends on `Unstubify`, which would depend on `Stub`.
  // prettier-ignore
  type Unstubify<T> =
    T extends StubBase<infer V> ? V
    : T extends Map<infer K, infer V> ? Map<Unstubify<K>, Unstubify<V>>
    : T extends Set<infer V> ? Set<Unstubify<V>>
    : T extends ReadonlyMap<infer K, infer V> ? ReadonlyMap<Unstubify<K>, Unstubify<V>>
    : T extends ReadonlySet<infer V> ? ReadonlySet<Unstubify<V>>
    : T extends Array<infer V> ? Array<Unstubify<V>>
    : T extends ReadonlyArray<infer V> ? ReadonlyArray<Unstubify<V>>
    : T extends BaseType ? T
    : T extends { [key: string | number]: unknown } ? { [K in keyof T]: Unstubify<T[K]> }
    : T;
  type UnstubifyAll<A extends any[]> = { [I in keyof A]: Unstubify<A[I]> };

  // Utility type for adding `Provider`/`Disposable`s to `object` types only.
  // Note `unknown & T` is equivalent to `T`.
  type MaybeProvider<T> = T extends object ? Provider<T> : unknown;
  type MaybeDisposable<T> = T extends object ? Disposable : unknown;

  // Type for method return or property on an RPC interface.
  // - Stubable types are replaced by stubs.
  // - Serializable types are passed by value, with stubable types replaced by stubs
  //   and a top-level `Disposer`.
  // Everything else can't be passed over PRC.
  // Technically, we use custom thenables here, but they quack like `Promise`s.
  // Intersecting with `(Maybe)Provider` allows pipelining.
  // prettier-ignore
  type Result<R> =
    R extends Stubable ? Promise<Stub<R>> & Provider<R>
    : R extends Serializable<R> ? Promise<Stubify<R> & MaybeDisposable<R>> & MaybeProvider<R>
    : never;

  // Type for method or property on an RPC interface.
  // For methods, unwrap `Stub`s in parameters, and rewrite returns to be `Result`s.
  // Unwrapping `Stub`s allows calling with `Stubable` arguments.
  // For properties, rewrite types to be `Result`s.
  // In each case, unwrap `Promise`s.
  type MethodOrProperty<V> = V extends (...args: infer P) => infer R
    ? (...args: UnstubifyAll<P>) => Result<Awaited<R>>
    : Result<Awaited<V>>;

  // Type for the callable part of an `Provider` if `T` is callable.
  // This is intersected with methods/properties.
  type MaybeCallableProvider<T> = T extends (...args: any[]) => any
    ? MethodOrProperty<T>
    : unknown;

  // Base type for all other types providing RPC-like interfaces.
  // Rewrites all methods/properties to be `MethodOrProperty`s, while preserving callable types.
  // `Reserved` names (e.g. stub method names like `dup()`) and symbols can't be accessed over RPC.
  export type Provider<
    T extends object,
    Reserved extends string = never,
  > = MaybeCallableProvider<T> & Pick<
    {
      [K in keyof T]: MethodOrProperty<T[K]>;
    },
    Exclude<
      keyof T,
      Reserved | symbol | keyof StubBase<never>
    >
  >
}

declare namespace Cloudflare {
  // Type of `env`.
  //
  // The specific project can extend `Env` by redeclaring it in project-specific files. Typescript
  // will merge all declarations.
  //
  // You can use `wrangler types` to generate the `Env` type automatically.
  interface Env {}

  // Project-specific parameters used to inform types.
  //
  // This interface is, again, intended to be declared in project-specific files, and then that
  // declaration will be merged with this one.
  //
  // A project should have a declaration like this:
  //
  //     interface GlobalProps {
  //       // Declares the main module's exports. Used to populate Cloudflare.Exports aka the type
  //       // of `ctx.exports`.
  //       mainModule: typeof import("my-main-module");
  //
  //       // Declares which of the main module's exports are configured with durable storage, and
  //       // thus should behave as Durable Object namsepace bindings.
  //       durableNamespaces: "MyDurableObject" | "AnotherDurableObject";
  //     }
  //
  // You can use `wrangler types` to generate `GlobalProps` automatically.
  interface GlobalProps {}

  // Evaluates to the type of a property in GlobalProps, defaulting to `Default` if it is not
  // present.
  type GlobalProp<K extends string, Default> =
      K extends keyof GlobalProps ? GlobalProps[K] : Default;

  // The type of the program's main module exports, if known. Requires `GlobalProps` to declare the
  // `mainModule` property.
  type MainModule = GlobalProp<"mainModule", {}>;

  // The type of ctx.exports, which contains loopback bindings for all top-level exports.
  type Exports = {
    [K in keyof MainModule]:
        & LoopbackForExport<MainModule[K]>

        // If the export is listed in `durableNamespaces`, then it is also a
        // DurableObjectNamespace.
        & (K extends GlobalProp<"durableNamespaces", never>
            ?  MainModule[K] extends new (...args: any[]) => infer DoInstance
                ? DoInstance extends Rpc.DurableObjectBranded
                    ? DurableObjectNamespace<DoInstance>
                    : DurableObjectNamespace<undefined>
                : DurableObjectNamespace<undefined>
            : {});
  };
}

declare namespace CloudflareWorkersModule {
  export type RpcStub<T extends Rpc.Stubable> = Rpc.Stub<T>;
  export const RpcStub: {
    new <T extends Rpc.Stubable>(value: T): Rpc.Stub<T>;
  };

  export abstract class RpcTarget implements Rpc.RpcTargetBranded {
    [Rpc.__RPC_TARGET_BRAND]: never;
  }

  // `protected` fields don't appear in `keyof`s, so can't be accessed over RPC

  export abstract class WorkerEntrypoint<
    Env = Cloudflare.Env,
    Props = {},
  > implements Rpc.WorkerEntrypointBranded
  {
    [Rpc.__WORKER_ENTRYPOINT_BRAND]: never;

    protected ctx: ExecutionContext<Props>;
    protected env: Env;
    constructor(ctx: ExecutionContext, env: Env);

    email?(message: ForwardableEmailMessage): void | Promise<void>;
    fetch?(request: Request): Response | Promise<Response>;
    connect?(socket: Socket): void | Promise<void>;
    queue?(batch: MessageBatch): void | Promise<void>;
    scheduled?(controller: ScheduledController): void | Promise<void>;
    tail?(events: TraceItem[]): void | Promise<void>;
    tailStream?(event: TailStream.TailEvent<TailStream.Onset>): TailStream.TailEventHandlerType | undefined | Promise<TailStream.TailEventHandlerType | undefined>;
    test?(controller: TestController): void | Promise<void>;
    trace?(traces: TraceItem[]): void | Promise<void>;
  }

  export abstract class DurableObject<
    Env = Cloudflare.Env,
    Props = {},
  > implements Rpc.DurableObjectBranded
  {
    [Rpc.__DURABLE_OBJECT_BRAND]: never;

    protected ctx: DurableObjectState<Props>;
    protected env: Env;
    constructor(ctx: DurableObjectState, env: Env);

    alarm?(alarmInfo?: AlarmInvocationInfo): void | Promise<void>;
    fetch?(request: Request): Response | Promise<Response>;
    connect?(socket: Socket): void | Promise<void>;
    webSocketMessage?(
      ws: WebSocket,
      message: string | ArrayBuffer
    ): void | Promise<void>;
    webSocketClose?(
      ws: WebSocket,
      code: number,
      reason: string,
      wasClean: boolean
    ): void | Promise<void>;
    webSocketError?(ws: WebSocket, error: unknown): void | Promise<void>;
  }

  export type WorkflowDurationLabel =
    | 'second'
    | 'minute'
    | 'hour'
    | 'day'
    | 'week'
    | 'month'
    | 'year';

  export type WorkflowSleepDuration =
    | `${number} ${WorkflowDurationLabel}${'s' | ''}`
    | number;

  export type WorkflowDelayDuration = WorkflowSleepDuration;

  export type WorkflowDynamicDelayContext = {
    ctx: WorkflowStepContext<WorkflowDelayFunction>;
    error: Error;
  };

  export type WorkflowDelayFunction = (
    input: WorkflowDynamicDelayContext
  ) => WorkflowDelayDuration | Promise<WorkflowDelayDuration>;

  export type WorkflowTimeoutDuration = WorkflowSleepDuration;

  export type WorkflowRetentionDuration = WorkflowSleepDuration;

  export type WorkflowBackoff = 'constant' | 'linear' | 'exponential';

  export type WorkflowStepSensitivity = 'output';

  export type WorkflowStepConfig = {
    retries?: {
      limit: number;
      delay: WorkflowDelayDuration | number | WorkflowDelayFunction;
      backoff?: WorkflowBackoff;
    };
    timeout?: WorkflowTimeoutDuration | number;
    sensitive?: WorkflowStepSensitivity;
  };

  // Internal discriminators used only for `WorkflowStep.do` overload
  // resolution. They mirror `WorkflowStepConfig` but pin `retries.delay` to a
  // single kind so the callback context can be narrowed based on the shape of
  // the config argument (rather than on an inferred type parameter, which is
  // lost when the caller supplies an explicit return-type argument). Not
  // exported: they must not widen the public type surface.
  type WorkflowStepConfigWithStaticDelay = Omit<WorkflowStepConfig, 'retries'> & {
    retries?: {
      limit: number;
      delay: WorkflowDelayDuration | number;
      backoff?: WorkflowBackoff;
    };
  };

  type WorkflowStepConfigWithDelayFunction = Omit<WorkflowStepConfig, 'retries'> & {
    retries: {
      limit: number;
      delay: WorkflowDelayFunction;
      backoff?: WorkflowBackoff;
    };
  };

  export type WorkflowStepRollbackConfig = Pick<
    WorkflowStepConfig,
    'retries' | 'timeout'
  >;

  export type WorkflowCronSchedule = {
    /** Cron expression that triggered this event. */
    cron: string;
    /** Timestamp of the scheduled trigger, in milliseconds since the Unix epoch. */
    scheduledTime: number;
  };

  export type WorkflowEvent<T> = {
    payload: Readonly<T>;
    timestamp: Date;
    instanceId: string;
    workflowName: string;
    schedule?: WorkflowCronSchedule;
  };

  export type WorkflowStepEvent<T> = {
    payload: Readonly<T>;
    timestamp: Date;
    type: string;
    sensitive?: WorkflowStepSensitivity;
  };

  export type WorkflowStepContext<
    Delay = WorkflowDelayDuration | number,
  > = {
    step: {
      name: string;
      count: number;
    };
    attempt: number;
    config: {
      retries?: {
        limit: number;
        backoff?: WorkflowBackoff;
      } & (Delay extends WorkflowDelayFunction
        ? {}
        : { delay: WorkflowDelayDuration | number });
      timeout?: WorkflowTimeoutDuration | number;
      sensitive?: WorkflowStepSensitivity;
    };
  };

  // The rollback handler receives the step context, so it mirrors the same
  // delay discriminant as the step callback: when the step was configured with
  // a dynamic delay function the resolved `config.retries.delay` is omitted,
  // otherwise it is present. `Delay` is threaded from the `WorkflowStep.do`
  // overload that matched the step config.
  export type WorkflowRollbackContext<
    T = unknown,
    Delay = WorkflowDelayDuration | number,
  > = {
    ctx: WorkflowStepContext<Delay>;
    error: Error;
    output: T | undefined;
    /** @deprecated Use `ctx.step.name` and `ctx.step.count` instead. */
    stepName: string;
  };

  export type WorkflowRollbackHandler<
    T = unknown,
    Delay = WorkflowDelayDuration | number,
  > = (ctx: WorkflowRollbackContext<T, Delay>) => Promise<void>;

  export type WorkflowStepRollbackOptions<
    T = unknown,
    Delay = WorkflowDelayDuration | number,
  > = {
    rollback: WorkflowRollbackHandler<T, Delay>;
    rollbackConfig?: WorkflowStepRollbackConfig;
  };

  export abstract class WorkflowStep {
    do<T extends Rpc.Serializable<T>>(
      name: string,
      callback: (ctx: WorkflowStepContext) => Promise<T>,
      rollbackOptions?: WorkflowStepRollbackOptions<T>
    ): Promise<T>;
    // The config overloads discriminate on the shape of `config.retries.delay`
    // so the callback context reflects whether the resolved delay is present
    // (static delay) or omitted (dynamic delay function). Each has a single
    // type parameter, so an explicit return-type argument (`do<T>(...)`) still
    // resolves here. ORDERING IS LOAD-BEARING: the broad `WorkflowStepConfig`
    // fallback MUST remain last, otherwise it shadows the discriminating
    // overloads and narrowing is silently lost.
    do<T extends Rpc.Serializable<T>>(
      name: string,
      config: WorkflowStepConfigWithDelayFunction,
      callback: (ctx: WorkflowStepContext<WorkflowDelayFunction>) => Promise<T>,
      rollbackOptions?: WorkflowStepRollbackOptions<T, WorkflowDelayFunction>
    ): Promise<T>;
    do<T extends Rpc.Serializable<T>>(
      name: string,
      config: WorkflowStepConfigWithStaticDelay,
      callback: (
        ctx: WorkflowStepContext<WorkflowDelayDuration | number>
      ) => Promise<T>,
      rollbackOptions?: WorkflowStepRollbackOptions<
        T,
        WorkflowDelayDuration | number
      >
    ): Promise<T>;
    do<T extends Rpc.Serializable<T>>(
      name: string,
      config: WorkflowStepConfig,
      callback: (ctx: WorkflowStepContext) => Promise<T>,
      rollbackOptions?: WorkflowStepRollbackOptions<T>
    ): Promise<T>;
    sleep: (name: string, duration: WorkflowSleepDuration) => Promise<void>;
    sleepUntil: (name: string, timestamp: Date | number) => Promise<void>;
    waitForEvent<T extends Rpc.Serializable<T>>(
      name: string,
      options: {
        type: string;
        timeout?: WorkflowTimeoutDuration | number;
      }
    ): Promise<WorkflowStepEvent<T>>;
  }

  export type WorkflowInstanceStatus =
    | 'queued'
    | 'running'
    | 'paused'
    | 'errored'
    | 'terminated'
    | 'complete'
    | 'waiting'
    | 'waitingForPause'
    | 'unknown';

  export abstract class WorkflowEntrypoint<
    Env = unknown,
    T extends Rpc.Serializable<T> | unknown = unknown,
  > implements Rpc.WorkflowEntrypointBranded
  {
    [Rpc.__WORKFLOW_ENTRYPOINT_BRAND]: never;

    protected ctx: ExecutionContext;
    protected env: Env;

    constructor(ctx: ExecutionContext, env: Env);

    run(
      event: Readonly<WorkflowEvent<T>>,
      step: WorkflowStep
    ): Promise<unknown>;
  }

  export function waitUntil(promise: Promise<unknown>): void;

  export function withEnv(newEnv: unknown, fn: () => unknown): unknown;
  export function withExports(
    newExports: unknown,
    fn: () => unknown
  ): unknown;
  export function withEnvAndExports(
    newEnv: unknown,
    newExports: unknown,
    fn: () => unknown
  ): unknown;

  export const env: Cloudflare.Env;
  export const exports: Cloudflare.Exports;
  export const cache: CacheContext;
  export const tracing: Tracing;
}

// Named exports rather than `export =`, so that other modules can
// `export * from 'cloudflare:workers'`. Add new namespace members here too.
declare module 'cloudflare:workers' {
  export import RpcStub = CloudflareWorkersModule.RpcStub;
  export import RpcTarget = CloudflareWorkersModule.RpcTarget;
  export import WorkerEntrypoint = CloudflareWorkersModule.WorkerEntrypoint;
  export import DurableObject = CloudflareWorkersModule.DurableObject;
  export import WorkflowDurationLabel = CloudflareWorkersModule.WorkflowDurationLabel;
  export import WorkflowSleepDuration = CloudflareWorkersModule.WorkflowSleepDuration;
  export import WorkflowDelayDuration = CloudflareWorkersModule.WorkflowDelayDuration;
  export import WorkflowDynamicDelayContext = CloudflareWorkersModule.WorkflowDynamicDelayContext;
  export import WorkflowDelayFunction = CloudflareWorkersModule.WorkflowDelayFunction;
  export import WorkflowTimeoutDuration = CloudflareWorkersModule.WorkflowTimeoutDuration;
  export import WorkflowRetentionDuration = CloudflareWorkersModule.WorkflowRetentionDuration;
  export import WorkflowBackoff = CloudflareWorkersModule.WorkflowBackoff;
  export import WorkflowStepSensitivity = CloudflareWorkersModule.WorkflowStepSensitivity;
  export import WorkflowStepConfig = CloudflareWorkersModule.WorkflowStepConfig;
  export import WorkflowStepRollbackConfig = CloudflareWorkersModule.WorkflowStepRollbackConfig;
  export import WorkflowCronSchedule = CloudflareWorkersModule.WorkflowCronSchedule;
  export import WorkflowEvent = CloudflareWorkersModule.WorkflowEvent;
  export import WorkflowStepEvent = CloudflareWorkersModule.WorkflowStepEvent;
  export import WorkflowStepContext = CloudflareWorkersModule.WorkflowStepContext;
  export import WorkflowRollbackContext = CloudflareWorkersModule.WorkflowRollbackContext;
  export import WorkflowRollbackHandler = CloudflareWorkersModule.WorkflowRollbackHandler;
  export import WorkflowStepRollbackOptions = CloudflareWorkersModule.WorkflowStepRollbackOptions;
  export import WorkflowStep = CloudflareWorkersModule.WorkflowStep;
  export import WorkflowInstanceStatus = CloudflareWorkersModule.WorkflowInstanceStatus;
  export import WorkflowEntrypoint = CloudflareWorkersModule.WorkflowEntrypoint;
  export import waitUntil = CloudflareWorkersModule.waitUntil;
  export import withEnv = CloudflareWorkersModule.withEnv;
  export import withExports = CloudflareWorkersModule.withExports;
  export import withEnvAndExports = CloudflareWorkersModule.withEnvAndExports;
  export import env = CloudflareWorkersModule.env;
  export import exports = CloudflareWorkersModule.exports;
  export import cache = CloudflareWorkersModule.cache;
  export import tracing = CloudflareWorkersModule.tracing;
}
