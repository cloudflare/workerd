// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import assert from 'node:assert';
import { WorkflowEntrypoint } from 'cloudflare:workers';

const delivered = [];
const scheduledTimes = [];

export class Flow extends WorkflowEntrypoint {
  async run(_event, step) {
    await step.sleep('nap', '2 minutes');
    return 'awake';
  }
}

async function until(instance, type, timeoutMs = 10_000) {
  const sub = await instance.subscribe();
  const deadline = Date.now() + timeoutMs;
  try {
    while (true) {
      const remaining = deadline - Date.now();
      if (remaining <= 0) throw new Error(`timed out waiting for ${type}`);
      let timer;
      const next = sub.next();
      const timeout = new Promise((_, reject) => {
        timer = setTimeout(
          () => reject(new Error(`timed out waiting for ${type}`)),
          remaining
        );
      });
      next.catch(() => {});
      const { value, done } = await Promise.race([next, timeout]).finally(() =>
        clearTimeout(timer)
      );
      if (done) throw new Error(`workflow ended before ${type}`);
      if (value.type === type) return value;
    }
  } finally {
    sub[Symbol.dispose]?.();
  }
}

async function waitUntil(pred, label, timeoutMs = 10_000) {
  const deadline = Date.now() + timeoutMs;
  while (!pred()) {
    const remaining = deadline - Date.now();
    if (remaining <= 0) throw new Error(`timed out waiting for ${label}`);
    await new Promise((r) => setTimeout(r, Math.min(remaining, 50)));
  }
}

const postClock = (binding, ms) =>
  binding.fetch(`http://x/clock?advance=${ms}`, { method: 'POST' });

async function cronClock(env, ms = 0) {
  const res = await postClock(env.CRON, ms);
  assert.strictEqual(res.status, 200);
  return await res.json();
}

export default {
  async queue(batch) {
    for (const msg of batch.messages) delivered.push(msg.body);
  },
  async scheduled(controller) {
    scheduledTimes.push(controller.scheduledTime);
  },
};

export const sharedClockAcrossBuiltins = {
  async test(_ctrl, env) {
    // Services without TEST_CLOCK still reject POST /clock.
    for (const binding of [env.RATELIMIT, env.QUEUES, env.WORKFLOWS]) {
      assert.strictEqual((await postClock(binding, 1000)).status, 404);
    }

    // Align away from a 60 s rate-limit window boundary using cron's /clock.
    const init = await cronClock(env);
    const rem = 60_000 - (init.now % 60_000);
    if (rem < 30_000) await cronClock(env, rem + 1000);

    // Arm state across KV, RateLimit, Queues, and Workflows.
    await env.KV.put('expiring', 'v1', { expirationTtl: 60 });
    assert.strictEqual(await env.KV.get('expiring'), 'v1');
    assert.strictEqual((await env.LIMITER.limit({ key: 'k' })).success, true);
    assert.strictEqual((await env.LIMITER.limit({ key: 'k' })).success, false);
    await env.JOBS.send('delayed', { contentType: 'text', delaySeconds: 60 });
    const wf = await env.FLOW.create({ id: 'sleep-shared-clock' });
    await until(wf, 'workflow_waiting');
    const beforeCron = await cronClock(env);

    // Advance once via KV and verify all five built-in Workers observe it.
    assert.strictEqual((await postClock(env.KV_WORKER, 130_000)).status, 200);
    assert.strictEqual(await env.KV.get('expiring'), null);
    assert.strictEqual((await env.LIMITER.limit({ key: 'k' })).success, true);
    await env.JOBS.send('immediate', { contentType: 'text' });
    await waitUntil(() => delivered.length >= 2, 'queue deliveries');
    assert.deepStrictEqual([...delivered].sort(), ['delayed', 'immediate']);
    await wf.status();
    await until(wf, 'workflow_completed');
    assert.strictEqual((await wf.status()).output, 'awake');
    let afterCron = await cronClock(env);
    assert.ok(afterCron.now - beforeCron.now >= 129_000);

    // Reverse direction: advancing via Cron fires the hourly scheduled handler
    // and expires a KV key. Let an imminent occurrence fire first so the jump
    // is guaranteed > 60 s.
    if (afterCron.at.app - afterCron.now < 70_000) {
      const imminent = afterCron.at.app;
      if (imminent >= afterCron.now) {
        await cronClock(env, imminent - afterCron.now + 1000);
      }
      await waitUntil(
        () => scheduledTimes.some((t) => t >= imminent),
        `imminent cron ${imminent}`
      );
      afterCron = await cronClock(env);
    }
    await env.KV.put('from-cron', 'v2', { expirationTtl: 60 });
    const target = afterCron.at.app;
    await cronClock(env, target - afterCron.now + 1000);
    await waitUntil(
      () => scheduledTimes.some((t) => t >= target),
      `cron ${target}`
    );
    assert.strictEqual(await env.KV.get('from-cron'), null);

    // Cron pull-forward regression: advancing via another built-in Worker by
    // more than a full schedule interval (so `alarm + offset > nextArmAt`) must
    // keep the due occurrence and pull its real-time alarm forward when cron
    // re-arms.
    const armed = await cronClock(env);
    const dueHour = armed.at.app;
    const jumpPast = dueHour + 1_800_000 - armed.now;
    assert.ok(jumpPast > 3_600_000);
    assert.strictEqual((await postClock(env.KV_WORKER, jumpPast)).status, 200);
    assert.strictEqual((await cronClock(env)).at.app, dueHour);
    await waitUntil(
      () => scheduledTimes.some((t) => t >= dueHour),
      `pulled cron ${dueHour}`
    );

    // Huge advance where `storedAt - offset <= 0` must clamp the pulled alarm
    // to wall time instead of throwing from setAlarm.
    const armedHuge = await cronClock(env);
    const hugeTarget = armedHuge.at.app;
    assert.strictEqual(
      (await postClock(env.KV_WORKER, hugeTarget + 60_000)).status,
      200
    );
    assert.strictEqual((await cronClock(env)).at.app, hugeTarget);
    await waitUntil(
      () => scheduledTimes.some((t) => t >= hugeTarget),
      `huge pulled cron ${hugeTarget}`
    );
  },
};
