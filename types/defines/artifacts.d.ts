// Copyright (c) 2022-2025 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

/**
 * Artifacts — Git-compatible file storage on Cloudflare Workers.
 *
 * Provides programmatic access to create, manage, and fork repositories,
 * and to issue and revoke scoped access tokens.
 */

/** Information about a repository. */
interface ArtifactsRepoInfo {
  /** Unique repository ID. */
  id: string;
  /** Repository name. */
  name: string;
  /** Repository description, or null if not set. */
  description: string | null;
  /** Default branch name (e.g. "main"). */
  defaultBranch: string;
  /** ISO 8601 creation timestamp. */
  createdAt: string;
  /** ISO 8601 last-updated timestamp. */
  updatedAt: string;
  /** ISO 8601 timestamp of the last push, or null if never pushed. */
  lastPushAt: string | null;
  /** Fork source (e.g. "github:owner/repo", "artifacts:namespace/repo"), or null if not a fork. */
  source: string | null;
  /** Whether the repository is read-only. */
  readOnly: boolean;
  /** HTTPS git remote URL. */
  remote: string;
}

/** Result of creating a repository — includes the initial access token. */
interface ArtifactsCreateRepoResult {
  /** Unique repository ID. */
  id: string;
  /** Repository name. */
  name: string;
  /** Repository description, or null if not set. */
  description: string | null;
  /** Default branch name. */
  defaultBranch: string;
  /** HTTPS git remote URL. */
  remote: string;
  /** Plaintext access token (only returned at creation time). */
  token: string;
}

/** Paginated list of repositories. */
interface ArtifactsRepoListResult {
  /** Repositories in this page (without the `remote` field). */
  repos: Omit<ArtifactsRepoInfo, 'remote'>[];
  /** Total number of repositories in the namespace. */
  total: number;
  /** Cursor for the next page, if there are more results. */
  cursor?: string;
}

/** Result of creating an access token. */
interface ArtifactsCreateTokenResult {
  /** Unique token ID. */
  id: string;
  /** Plaintext token (only returned at creation time). */
  plaintext: string;
  /** Token scope: "read" or "write". */
  scope: 'read' | 'write';
  /** ISO 8601 token expiry timestamp. */
  expiresAt: string;
}

/** Token metadata (no plaintext). */
interface ArtifactsTokenInfo {
  /** Unique token ID. */
  id: string;
  /** Token scope: "read" or "write". */
  scope: 'read' | 'write';
  /** Token state: "active", "expired", or "revoked". */
  state: 'active' | 'expired' | 'revoked';
  /** ISO 8601 creation timestamp. */
  createdAt: string;
  /** ISO 8601 expiry timestamp. */
  expiresAt: string;
}

/** Paginated list of tokens for a repository. */
interface ArtifactsTokenListResult {
  /** Tokens in this page. */
  tokens: ArtifactsTokenInfo[];
  /** Total number of tokens for the repository. */
  total: number;
}

/**
 * Classification of a Git tree entry derived from its mode.
 *
 * `tree` is a directory, `blob` is a regular file, `symlink` is a symbolic link,
 * `gitlink` is a submodule reference, and `exec` is an executable file.
 */
type ArtifactsTreeEntryType =
  | 'tree'
  | 'blob'
  | 'symlink'
  | 'gitlink'
  | 'exec';

/** An immediate child of a Git tree returned by {@link ArtifactsRepo.readTree}. */
interface ArtifactsTreeEntry {
  /** Name relative to the tree being read. */
  name: string;
  /** Canonical Git mode, such as `100644` for a file or `40000` for a tree. */
  mode: string;
  /** Lowercase, 40-character SHA-1 object ID. */
  hash: string;
  /** Classification derived from `mode`. */
  type: ArtifactsTreeEntryType;
  /** Uncompressed blob byte size when available (omitted for trees and gitlinks). */
  size?: number;
}

/** A decoded Git tree entry with its path relative to the requested tree root. */
interface ArtifactsTreePathEntry extends ArtifactsTreeEntry {
  /** Path relative to the resolved directory (equals `name` at the top level). */
  path: string;
}

/** Options for path-resolved, recursive, and cursor-paginated tree listing. */
interface ArtifactsTreeLookup {
  /** Branch, tag, commit hash, or omitted for `HEAD`. */
  ref?: string;
  /** Optional directory path relative to the repository root (omitted or empty for root). */
  path?: string;
  /** When `true`, expand subtrees recursively up to `maxDepth`. */
  recursive?: boolean;
  /** Maximum entries returned in this page (1–1000, default 1000). */
  limit?: number;
  /** Optional depth cap for recursive traversal (1–64, default 64). */
  maxDepth?: number;
  /**
   * Opaque pagination cursor returned in the previous page's `cursor`.
   * Repeat the original `ref`, `path`, `recursive`, and `maxDepth` when resuming;
   * the tree stays pinned to the original snapshot even if the ref moves.
   */
  cursor?: string;
}

/** Result of a path-resolved tree listing returned by {@link ArtifactsRepo.readTree}. */
interface ArtifactsTreeListing {
  /** Lowercase, 40-character SHA-1 hash of the resolved tree object. */
  treeHash: string;
  /** Normalized directory path relative to the repository root (empty string for root). */
  path: string;
  /** True when more entries remain (see `cursor`) or traversal stopped at `maxDepth`. */
  truncated: boolean;
  /** Entries under the resolved tree for this page. */
  entries: ArtifactsTreePathEntry[];
  /** Opaque pagination cursor when additional entries follow this page. */
  cursor?: string;
  /**
   * True when this page stopped early on backfill budgets, skipped a missing
   * subtree, or omitted blob sizes. Callers should not emit strong ETags or
   * long-lived immutable cache headers for incomplete listings.
   */
  incomplete?: boolean;
}

/** Coarse Git ref classification derived from the full ref namespace. */
type ArtifactsGitRefKind = 'branch' | 'tag' | 'other';

/** One ref returned by {@link ArtifactsRepo.listRefs}. */
interface ArtifactsGitRefEntry {
  /** Full Git ref name, e.g. `refs/heads/main` or `refs/tags/v1.0.0`. */
  name: string;
  /** Short display name with `refs/heads/` or `refs/tags/` stripped; equals `name` for other refs. */
  shortName: string;
  /** Coarse classification derived from `name`. */
  kind: ArtifactsGitRefKind;
  /** Lowercase, 40-character SHA-1 object hash stored by the ref (commit or tag object). */
  hash: string;
  /**
   * Lowercase, 40-character SHA-1 of the target commit when an annotated tag peels
   * to a commit within peel limits; omitted for lightweight tags, non-commit tag
   * targets (trees/blobs), or unpeelable tags.
   */
  peeledHash?: string;
}

/** Symbolic `HEAD` target and its stored object hash. */
interface ArtifactsGitHeadRef {
  /** Full symbolic target ref name, e.g. `refs/heads/main`. */
  target: string;
  /** Stored SHA-1 without tag peeling, or `null` when the target ref does not exist. */
  hash: string | null;
}

/** Options for paginated repository ref listing. */
interface ArtifactsListRefsOptions {
  /** Optional ref prefix filter starting with `refs/`, e.g. `refs/heads/` or `refs/tags/`. */
  prefix?: string;
  /** Maximum number of refs to return (1–100, default 100). */
  limit?: number;
  /** Opaque cursor returned by a previous {@link ArtifactsRepo.listRefs} call. */
  cursor?: string;
}

/** One page of repository refs alongside the repository `HEAD` target. */
interface ArtifactsListRefsResult {
  /** Symbolic `HEAD` target and stored object hash. */
  head: ArtifactsGitHeadRef;
  /** Matching ref entries in ascending UTF-8 code-point order. */
  refs: ArtifactsGitRefEntry[];
  /** Opaque cursor for the next page; omitted when no more refs remain. */
  cursor?: string;
}

/** Decoded metadata returned by {@link ArtifactsRepo.readCommit} and {@link ArtifactsRepo.log}. */
interface ArtifactsCommitMetadata {
  /** Lowercase, 40-character SHA-1 commit ID. */
  hash: string;
  /** Lowercase, 40-character SHA-1 ID of the commit's root tree. */
  treeHash: string;
  /** Commit message with one trailing newline removed, if present. */
  message: string;
  /** Author identity from the commit. */
  author: {
    /** Author name. */
    name: string;
    /** Author email address. */
    email: string;
  };
  /** Committer identity from the commit. */
  committer: {
    /** Committer name. */
    name: string;
    /** Committer email address. */
    email: string;
  };
  /** Parent commit IDs in Git order; empty for a root commit. */
  parents: string[];
  /** Author timestamp in Unix seconds. */
  authoredAt: number;
  /** Committer timestamp in Unix seconds. */
  committedAt: number;
}

/**
 * Repository capability returned by {@link Artifacts.get}.
 *
 * Metadata is available through {@link info}, not as properties on the capability.
 * Methods may throw `ArtifactsError` with code `INTERNAL_ERROR` if an unexpected service error occurs.
 *
 * The capability is an RPC stub. Dispose of it when finished, for example with
 * `using repo = await env.ARTIFACTS.get(name);`, to release it before the request ends.
 */
interface ArtifactsRepo extends Disposable {
  /**
   * Create an access token for this repo.
   * @param scope Token scope: "write" (default) or "read".
   * @param ttl Time-to-live in seconds (default 86400, min 60, max 31536000).
   * @throws {ArtifactsError} with code `INVALID_TTL` if ttl is out of range.
   */
  createToken(
    scope?: 'write' | 'read',
    ttl?: number
  ): Promise<ArtifactsCreateTokenResult>;

  /** List tokens for this repo (metadata only, no plaintext). */
  listTokens(): Promise<ArtifactsTokenListResult>;

  /**
   * Revoke a token by plaintext or ID.
   * @param tokenOrId Plaintext token or token ID.
   * @returns true if revoked, false if not found.
   * @throws {ArtifactsError} with code `INVALID_INPUT` if tokenOrId is empty.
   */
  revokeToken(tokenOrId: string): Promise<boolean>;

  /**
   * Retrieve current repository metadata. Each call performs a fresh lookup.
   * @returns Current public repository metadata.
   * @throws {ArtifactsError} `NOT_FOUND` if the repository was deleted, or `INTERNAL_ERROR` on
   * an unexpected lookup failure.
   */
  info(): Promise<ArtifactsRepoInfo>;

  /**
   * Read the raw bytes of a Git blob by object ID.
   * @param hash Lowercase, 40-character SHA-1 object ID.
   * @returns An untyped {@link Blob}, or `null` if the object is missing or is not a Git blob.
   * @throws {ArtifactsError} `INVALID_INPUT` for a malformed hash, `MEMORY_LIMIT` if the object
   * cannot be buffered safely, or `INTERNAL_ERROR` on an unexpected read failure.
   * @see {@link ArtifactsRepo.readFile} to resolve a file by ref and path.
   */
  readBlob(hash: string): Promise<Blob | null>;

  /**
   * Read a tree resolved by optional ref, directory path, recursion flag, and cursor pagination.
   * Passing no argument or `undefined` lists the `HEAD` root tree.
   * @param opts Optional ref (defaults to `HEAD`), path, recursive flag, limit (1–1000),
   * maxDepth (1–64), and opaque cursor from a previous page.
   * @returns Tree listing with entries and optional next cursor, or `null` if absent.
   * @throws {ArtifactsError} `INVALID_INPUT` for invalid options, `OPS_LIMIT_EXCEEDED` when
   * free-tier limits are reached, `UPSTREAM_UNAVAILABLE` during mixed-version rolling deployments,
   * or `INTERNAL_ERROR` on an unexpected read failure.
   * @see {@link ArtifactsTreeListing}
   */
  readTree(opts?: ArtifactsTreeLookup): Promise<ArtifactsTreeListing | null>;

  /**
   * Read the immediate children of a Git tree by object ID. A commit hash reads that commit's
   * root tree.
   * @param hash Lowercase, 40-character SHA-1 tree or commit ID.
   * @returns Tree entries, or `null` if the object is missing.
   * @throws {ArtifactsError} `INVALID_INPUT` for a malformed hash or if the object is a blob or
   * tag, or `INTERNAL_ERROR` if the read fails unexpectedly.
   * @see {@link ArtifactsTreeEntry}
   */
  readTree(hash: string): Promise<ArtifactsTreeEntry[] | null>;

  /**
   * Decode a Git commit by object ID.
   * @param hash Lowercase, 40-character SHA-1 commit ID.
   * @returns Commit metadata, or `null` if the object is missing or is not a Git commit.
   * @throws {ArtifactsError} `INVALID_INPUT` for a malformed hash, or `INTERNAL_ERROR` if the
   * read fails unexpectedly.
   * @see {@link ArtifactsCommitMetadata}
   */
  readCommit(hash: string): Promise<ArtifactsCommitMetadata | null>;

  /**
   * Resolve a file from a branch, tag, or commit ID and return its bytes with a browser-safe
   * content type in {@link Blob.type}.
   * @param args File lookup options.
   * @param args.ref Branch, tag, or commit ID to resolve.
   * @param args.path Non-empty repository-relative path.
   * @returns A MIME-typed {@link Blob}, or `null` if the ref or path cannot resolve to a file.
   * @throws {ArtifactsError} `INVALID_INPUT` if either argument is empty, `MEMORY_LIMIT` if the
   * file cannot be buffered safely, or `INTERNAL_ERROR` on an unexpected read failure.
   */
  readFile(args: { ref: string; path: string }): Promise<Blob | null>;

  /**
   * List commits along the first-parent chain, newest first.
   * @param opts History options. All fields are optional.
   * @param opts.ref Branch, tag, or commit ID; defaults to `HEAD`.
   * @param opts.limit Maximum results; defaults to `50` and is capped at `1000`.
   * @param opts.offset Number of matching commits to skip; defaults to `0`.
   * @returns Commit metadata, or an empty array if the ref cannot be resolved.
   * @throws {ArtifactsError} `INTERNAL_ERROR` on an unexpected traversal failure.
   * @see {@link ArtifactsCommitMetadata}
   */
  log(opts?: {
    ref?: string;
    limit?: number;
    offset?: number;
  }): Promise<ArtifactsCommitMetadata[]>;

  /**
   * List repository refs (branches, tags, and `HEAD` target) with optional prefix filtering
   * and cursor pagination.
   *
   * `peeledHash` is populated only when an annotated tag peels to a commit within peel limits
   * (omitted for lightweight tags, tags targeting trees/blobs, or tags that cannot be peeled).
   * @param opts Optional ref prefix filter (starting with `refs/`), page limit (1–100, default 100),
   * and opaque pagination cursor.
   * @returns `HEAD` target, matching ref entries, and an optional cursor for the next page.
   * @throws {ArtifactsError} `INVALID_INPUT` for invalid options, `OPS_LIMIT_EXCEEDED` when
   * free-tier limits are reached, `UPSTREAM_UNAVAILABLE` during mixed-version rolling deployments,
   * or `INTERNAL_ERROR` when listing fails unexpectedly.
   * @see {@link ArtifactsListRefsResult}
   */
  listRefs(opts?: ArtifactsListRefsOptions): Promise<ArtifactsListRefsResult>;

  // ── Fork ──

  /**
   * Fork this repo to a new repo.
   * @param name Target repository name.
   * @param opts Optional: description, readOnly flag, defaultBranchOnly (default true).
   * @throws {ArtifactsError} with code `INVALID_REPO_NAME` if name is invalid.
   * @throws {ArtifactsError} with code `ALREADY_EXISTS` if the target repo already exists.
   * @throws {ArtifactsError} with code `FORK_IN_PROGRESS` if a fork is already running.
   */
  fork(
    name: string,
    opts?: {
      description?: string;
      readOnly?: boolean;
      defaultBranchOnly?: boolean;
    }
  ): Promise<ArtifactsCreateRepoResult>;
}

// ── Error types ──────────────────────────────────────────────────────────────

/**
 * Error codes returned by Artifacts binding operations.
 *
 * Each code maps to a numeric code available on `ArtifactsError.numericCode`.
 */
type ArtifactsErrorCode =
  | 'ALREADY_EXISTS'
  | 'NOT_FOUND'
  | 'CREATE_IN_PROGRESS'
  | 'IMPORT_IN_PROGRESS'
  | 'FORK_IN_PROGRESS'
  | 'OPS_LIMIT_EXCEEDED'
  | 'STORAGE_LIMIT_EXCEEDED'
  | 'REPO_COUNT_LIMIT_EXCEEDED'
  | 'INVALID_INPUT'
  | 'INVALID_REPO_NAME'
  | 'INVALID_TTL'
  | 'INVALID_URL'
  | 'REMOTE_AUTH_REQUIRED'
  | 'UPSTREAM_UNAVAILABLE'
  | 'MEMORY_LIMIT'
  | 'INTERNAL_ERROR'
  | 'RATE_LIMITED';

/**
 * Error thrown by Artifacts binding operations.
 *
 * Uses a string `.code` discriminator following the Cloudflare platform
 * convention (StreamError, ImagesError, etc.). The `.numericCode` matches
 * the REST API `errors[].code` values.
 */
interface ArtifactsError extends Error {
  readonly name: 'ArtifactsError';
  /** String error code for programmatic matching. */
  readonly code: ArtifactsErrorCode;
  /** Numeric error code matching the REST API. */
  readonly numericCode: number;
}

// ── Binding ──────────────────────────────────────────────────────────────────

/**
 * Artifacts binding — namespace-level operations.
 *
 * Methods may throw `ArtifactsError` with code `INTERNAL_ERROR` if an unexpected service error occurs.
 */
interface Artifacts {
  /**
   * Create a new repository with an initial access token.
   * @param name Repository name (alphanumeric, dots, hyphens, underscores).
   * @param opts Optional: readOnly flag, description, default branch name.
   * @returns Repo metadata with initial token.
   * @throws {ArtifactsError} with code `INVALID_REPO_NAME` if name is invalid.
   * @throws {ArtifactsError} with code `ALREADY_EXISTS` if the repo already exists.
   */
  create(
    name: string,
    opts?: { readOnly?: boolean; description?: string; setDefaultBranch?: string }
  ): Promise<ArtifactsCreateRepoResult>;

  /**
   * Get a handle to an existing repository.
   * @param name Repository name.
   * @returns Repo handle.
   * @throws {ArtifactsError} with code `NOT_FOUND` if the repo does not exist.
   * @throws {ArtifactsError} with code `CREATE_IN_PROGRESS` if the repo is still being created.
   * @throws {ArtifactsError} with code `IMPORT_IN_PROGRESS` if the repo is still importing.
   * @throws {ArtifactsError} with code `FORK_IN_PROGRESS` if the repo is still forking.
   */
  get(name: string): Promise<ArtifactsRepo>;

  /**
   * Import a repository from an external git remote.
   * @param params Source URL and optional branch/depth, plus target name and options.
   * @returns Repo metadata with initial token.
   * @throws {ArtifactsError} with code `INVALID_REPO_NAME` if the target name is invalid.
   * @throws {ArtifactsError} with code `INVALID_INPUT` if the source URL is not valid HTTPS.
   * @throws {ArtifactsError} with code `INVALID_URL` if the source URL does not point to a git repository.
   * @throws {ArtifactsError} with code `REMOTE_AUTH_REQUIRED` if the remote requires authentication.
   * @throws {ArtifactsError} with code `NOT_FOUND` if the remote repository does not exist.
   * @throws {ArtifactsError} with code `UPSTREAM_UNAVAILABLE` if the remote cannot be reached.
   * @throws {ArtifactsError} with code `MEMORY_LIMIT` if the import exceeds service memory limits.
   * @throws {ArtifactsError} with code `ALREADY_EXISTS` if the target repo already exists.
   */
  import(params: {
    source: {
      url: string;
      branch?: string;
      depth?: number;
    };
    target: {
      name: string;
      opts?: {
        description?: string;
        readOnly?: boolean;
      };
    };
  }): Promise<ArtifactsCreateRepoResult>;

  /**
   * List repositories with cursor-based pagination.
   * @param opts Optional: limit (1–200, default 50), cursor for next page.
   */
  list(opts?: {
    limit?: number;
    cursor?: string;
  }): Promise<ArtifactsRepoListResult>;

  /**
   * Delete a repository and all associated tokens.
   * @param name Repository name.
   * @returns true if deleted, false if not found.
   * @throws {ArtifactsError} with code `INVALID_REPO_NAME` if name is invalid.
   */
  delete(name: string): Promise<boolean>;
}
