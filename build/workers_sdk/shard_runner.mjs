// Vitest runner for Bazel test sharding within a single test file. Splits top-level tests and
// suites round-robin across TEST_TOTAL_SHARDS, descending one level only while there are fewer
// units than shards so a describe block and its beforeAll stay in one shard.
import { TestRunner } from "vitest";

const shardIndex = Number(process.env.TEST_SHARD_INDEX);
const totalShards = Number(process.env.TEST_TOTAL_SHARDS);
const runs = (t) => t.mode === "run" || t.mode === "queued";
const skip = (t) => {
  t.mode = "skip";
  t.tasks?.forEach(skip);
};
const prune = (t) => {
  if (!t.tasks) return;
  t.tasks.forEach(prune);
  if (runs(t) && !t.tasks.some(runs)) t.mode = "skip";
};

export default class ShardRunner extends TestRunner {
  onCollected(files) {
    for (const file of files) {
      let units = file.tasks.filter(runs);
      while (units.length < totalShards && units.some((u) => u.tasks)) {
        units = units.flatMap((u) => (u.tasks ? u.tasks.filter(runs) : [u]));
      }
      units.forEach((u, k) => k % totalShards !== shardIndex && skip(u));
      prune(file);
    }
  }
}
