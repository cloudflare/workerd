// NOTE: this file is duplicated between miniflare and d1-workers, and should be kept in sync by hand.
// Please tag someone from the D1 team as a reviewer and they will do this for you.
//
// This file is not a SQLite file. It has the helpers that the TypeScript port of SQLite uses in
// place of C strings, pointers and error codes. See README.md.

/**
 * The result of a port function that can fail. A failure is an expected result, not an exception:
 * SQLite accepted every statement in `sqlite_schema`, so a failure means that this port and SQLite
 * do not agree, and the caller must decide what to do.
 */
export type ParseResult<T> =
  | { readonly _tag: 'ok'; readonly value: T }
  | { readonly _tag: 'err'; readonly error: string };

export function ok<T>(value: T): ParseResult<T> {
  return { _tag: 'ok', value };
}

export function err<T>(error: string): ParseResult<T> {
  return { _tag: 'err', error };
}

/**
 * Read one character of a C string. Returns 0 (the C string terminator) after the end of the
 * string. An embedded NUL character also stops every C loop in the port, as it does in SQLite.
 */
export function charAt(z: string, i: number): number {
  return i < z.length ? z.charCodeAt(i) : 0;
}
