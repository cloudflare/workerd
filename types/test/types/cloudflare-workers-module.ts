// `cloudflare:workers` can be re-exported, and exports every value in `CloudflareWorkersModule`.
import { expectTypeOf } from 'expect-type';

export * from 'cloudflare:workers';

expectTypeOf<keyof typeof import('cloudflare:workers')>().toEqualTypeOf<
  keyof typeof CloudflareWorkersModule
>();
