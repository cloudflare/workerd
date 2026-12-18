// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
// https://opensource.org/licenses/Apache-2.0

function expectType<T>(_value: T) {}

declare const artifacts: Artifacts;

async function testRepositoryReads(): Promise<void> {
  const repo = await artifacts.get('example');

  expectType<ArtifactsRepoInfo>(await repo.info());
  expectType<Blob | null>(await repo.readBlob('0'.repeat(40)));
  expectType<ArtifactsTreeEntry[] | null>(await repo.readTree('0'.repeat(40)));
  expectType<ArtifactsTreeListing | null>(await repo.readTree());
  expectType<ArtifactsTreeListing | null>(await repo.readTree(undefined));
  expectType<ArtifactsTreeListing | null>(
    await repo.readTree({
      ref: 'main',
      path: 'src',
      recursive: true,
      limit: 100,
      maxDepth: 8,
      cursor: 'opaque',
    })
  );
  const listing = await repo.readTree({ ref: 'main' });
  if (listing !== null) {
    expectType<string>(listing.treeHash);
    expectType<string>(listing.path);
    expectType<boolean>(listing.truncated);
    expectType<ArtifactsTreePathEntry[]>(listing.entries);
    expectType<string | undefined>(listing.cursor);
    expectType<boolean | undefined>(listing.incomplete);
    const first = listing.entries[0];
    if (first !== undefined) {
      expectType<string>(first.path);
      expectType<number | undefined>(first.size);
    }
  }
  expectType<ArtifactsCommitMetadata | null>(
    await repo.readCommit('0'.repeat(40))
  );
  expectType<Blob | null>(
    await repo.readFile({ ref: 'main', path: 'README.md' })
  );
  expectType<ArtifactsCommitMetadata[]>(
    await repo.log({ ref: 'main', limit: 10, offset: 0 })
  );
  expectType<ArtifactsListRefsResult>(await repo.listRefs());
  const refsPage = await repo.listRefs({
    prefix: 'refs/heads/',
    limit: 50,
    cursor: 'opaque',
  });
  expectType<ArtifactsGitHeadRef>(refsPage.head);
  expectType<string | null>(refsPage.head.hash);
  expectType<ArtifactsGitRefEntry[]>(refsPage.refs);
  expectType<string | undefined>(refsPage.cursor);
  const firstRef = refsPage.refs[0];
  if (firstRef !== undefined) {
    expectType<ArtifactsGitRefKind>(firstRef.kind);
    expectType<string | undefined>(firstRef.peeledHash);
  }

  // Repository metadata requires a fresh lookup through info().
  // @ts-expect-error ArtifactsRepo does not expose metadata properties.
  repo.name;
}

async function testRepositoryDisposal(): Promise<void> {
  // The repository capability is an RPC stub and supports explicit resource management.
  using repo = await artifacts.get('example');
  expectType<ArtifactsRepoInfo>(await repo.info());
}

async function testCreateResult(): Promise<void> {
  const created = await artifacts.create('example');
  expectType<string>(created.token);
}

function testErrorCodes(code: ArtifactsErrorCode): void {
  switch (code) {
    case 'CREATE_IN_PROGRESS':
    case 'IMPORT_IN_PROGRESS':
    case 'FORK_IN_PROGRESS':
    case 'OPS_LIMIT_EXCEEDED':
    case 'STORAGE_LIMIT_EXCEEDED':
    case 'REPO_COUNT_LIMIT_EXCEEDED':
    case 'RATE_LIMITED':
      return;
  }
}

void testRepositoryReads;
void testRepositoryDisposal;
void testCreateResult;
void testErrorCodes;
