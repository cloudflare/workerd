function expectType<Value>(_value: Value) {}

declare const index: Vectorize;
declare const indexWithInfo: VectorizeWithIndexInfo;

async function describeIndexes() {
  const legacy = await index.describe();
  expectType<number>(legacy.processedUpToDatetime);
  expectType<number>(legacy.processedUpToMutation);

  const info = await indexWithInfo.describe();
  expectType<number>(info.dimensions);
  expectType<number>(info.vectorCount);
  expectType<string | undefined>(info.processedUpToDatetime);
  expectType<string | undefined>(info.processedUpToMutation);
  expectType<typeof info>({ dimensions: 768, vectorCount: 0 });
  expectType<typeof info>({
    dimensions: 768,
    vectorCount: 1,
    processedUpToDatetime: '2024-07-22T18:25:44.442097Z',
    processedUpToMutation: '0000aaaa-11bb-22cc-33dd-444444eeeeee',
  });

  const mutation = await indexWithInfo.upsert([]);
  expectType<boolean>(info.processedUpToMutation === mutation.mutationId);
  expectType<Promise<VectorizeMatches>>(indexWithInfo.query([0.5]));
}

void describeIndexes;
