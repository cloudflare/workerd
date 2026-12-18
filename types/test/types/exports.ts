// Types that expose `ctx.exports` take its type as an `Exports` type parameter, so that a project
// that type-checks several Workers together can give each Worker its own. Here,
// `Cloudflare.GlobalProps` describes Worker A, and Worker B passes its own exports.
import {
  DurableObject,
  WorkerEntrypoint,
  WorkflowEntrypoint,
  type WorkflowEvent,
} from 'cloudflare:workers';
import { expectTypeOf } from 'expect-type';

declare global {
  namespace Cloudflare {
    interface GlobalProps {
      mainModule: { default: typeof WorkerA };
    }
  }
}

type WorkerBExports = Cloudflare.ExportsOf<
  {
    default: typeof WorkerB;
    Counter: typeof Counter;
    Reminders: typeof Reminders;
  },
  'Counter'
>;

class WorkerA extends WorkerEntrypoint<{ WORKER_B: Service<typeof WorkerB> }> {
  test(): void {
    expectTypeOf(this.ctx.exports).toEqualTypeOf<Cloudflare.Exports>();
    expectTypeOf(this.ctx.exports.default).toEqualTypeOf<
      LoopbackServiceStub<WorkerA>
    >();
  }

  // Worker B lacks this method, so Worker B's entrypoint doesn't match Worker A's.
  async callWorkerB(): Promise<string> {
    return this.env.WORKER_B.greet();
  }
}

class WorkerB extends WorkerEntrypoint<
  unknown,
  { greeting: string },
  WorkerBExports
> {
  test(): void {
    expectTypeOf(this.ctx).toEqualTypeOf<
      ExecutionContext<{ greeting: string }, WorkerBExports>
    >();
    expectTypeOf(this.ctx.exports.Counter).toExtend<
      DurableObjectNamespace<Counter>
    >();
    // The loopback stub takes Worker B's props, not `any`.
    expectTypeOf(this.ctx.exports.default).toExtend<
      (opts: { props?: { greeting: string } }) => Fetcher<WorkerB>
    >();
    expectTypeOf(this.ctx.exports.default).not.toExtend<
      (opts: { props?: number }) => Fetcher<WorkerB>
    >();
  }

  greet(): string {
    return this.ctx.props.greeting;
  }
}

class Counter extends DurableObject<unknown, {}, WorkerBExports> {
  test(): void {
    expectTypeOf(this.ctx).toEqualTypeOf<
      DurableObjectState<{}, WorkerBExports>
    >();
    expectTypeOf(this.ctx.exports.Counter).toExtend<
      DurableObjectNamespace<Counter>
    >();
  }
}

class Reminders extends WorkflowEntrypoint<
  unknown,
  { at: number },
  WorkerBExports
> {
  override async run(
    _event: Readonly<WorkflowEvent<{ at: number }>>
  ): Promise<void> {
    expectTypeOf(this.ctx).toEqualTypeOf<
      ExecutionContext<unknown, WorkerBExports>
    >();
    expectTypeOf(this.ctx.exports.Reminders).toEqualTypeOf<
      Workflow<{ at: number }>
    >();
  }
}

const workerBHandler = {
  fetch(_request, _env, ctx): Response {
    expectTypeOf(ctx.exports).toEqualTypeOf<WorkerBExports>();
    return new Response();
  },
} satisfies ExportedHandler<unknown, unknown, unknown, unknown, WorkerBExports>;

// A handler typed with another Worker's exports is still a handler.
expectTypeOf<Service<typeof workerBHandler>>().toEqualTypeOf<
  Fetcher<undefined>
>();
expectTypeOf<LoopbackForExport<typeof workerBHandler>>().toEqualTypeOf<
  LoopbackServiceStub<undefined>
>();

// Without the type parameter, types read `Cloudflare.GlobalProps`.
expectTypeOf<ExecutionContext['exports']>().toEqualTypeOf<Cloudflare.Exports>();
expectTypeOf<DurableObjectState['exports']>().toEqualTypeOf<
  Cloudflare.Exports
>();
expectTypeOf<
  Parameters<ExportedHandlerFetchHandler>[2]
>().toEqualTypeOf<ExecutionContext>();
