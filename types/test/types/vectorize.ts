function expectType<Value>(_value: Value) {}

declare const index: Vectorize;
declare const legacyIndex: VectorizeIndex;

async function describeIndexes() {
  const info = await index.describe();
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

  const mutation = await index.upsert([]);
  expectType<boolean>(info.processedUpToMutation === mutation.mutationId);

  expectType<VectorizeIndexDetails>(await legacyIndex.describe());
  expectType<VectorizeVectorMutation>(await legacyIndex.upsert([]));
}

void describeIndexes;
