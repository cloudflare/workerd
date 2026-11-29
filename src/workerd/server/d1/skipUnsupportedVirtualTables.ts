import { sqlite3RunParser } from './sqlite/src/tokenize';

/** An index, trigger or view, as stored in sqlite_schema. */
export type SchemaObject = {
  readonly type: 'index' | 'trigger' | 'view';
  readonly name: string;
  readonly tbl_name: string;
  readonly sql: string;
};

/**
 * Find the indexes, triggers and views that use a skipped table. The export must skip them too.
 *
 * Why: SQLite does not check the tables of a trigger or a view when it creates it. The import
 * succeeds, but the database is broken. Each ALTER TABLE fails, and the trigger or view fails
 * when it runs.
 *
 * How: a trigger or a view can use a table only if the table name is one of its tokens. For
 * example `docs`, `"docs"` or `'docs'`. This function skips a trigger or a view when one of its
 * tokens is a skipped name. It never skips too little. It can skip too much, for example when a
 * column has the name of a skipped table. The caller reports each skipped object.
 *
 * Other triggers and views can use a skipped view, so the function repeats until it skips no
 * new object. An index uses only its own table (`tbl_name`).
 *
 * @param skippedTables - The virtual tables and shadow tables that the export skips.
 * @param objects - The indexes, triggers and views of the database.
 * @returns For each object to skip, the skipped name that it uses.
 * @throws Error if a trigger or a view has an illegal token. SQLite accepted the SQL, so our
 *   port of the tokenizer has a bug. The export stops, because it must not guess what to skip.
 */
export function findSkippedDependents<T extends SchemaObject>(
  skippedTables: Iterable<string>,
  objects: readonly T[]
): Map<T, string> {
  // SQLite ignores the case of ASCII letters in names. The key is the name in lower case. The
  // value is the name as written, for the messages. Tables, views and indexes share these names.
  const skippedNames = new Map<string, string>();
  const skip = (name: string) => skippedNames.set(lowerCaseAscii(name), name);
  for (const table of skippedTables) skip(table);

  const candidates = objects.map((object) => ({
    object,
    names: namesUsedBy(object),
  }));
  const dependents = new Map<T, string>();

  // A skipped view can make more objects skipped. Repeat until no new object is skipped.
  let skippedMore = true;
  while (skippedMore) {
    skippedMore = false;
    for (const { object, names } of candidates) {
      if (dependents.has(object)) continue;
      const usedName = names
        .map((name) => skippedNames.get(name))
        .find((name): name is string => name !== undefined);
      if (usedName === undefined) continue;

      dependents.set(object, usedName);
      skippedMore = true;
      // Other SQL can use a skipped view or index by its name, so the name can make more objects
      // skipped. For example, when v1 is skipped, v2 must be skipped too:
      //   CREATE VIEW v1 AS SELECT title FROM documents_fts;
      //   CREATE VIEW v2 AS SELECT title FROM v1;
      // An index can be used in the same way, with `FROM t INDEXED BY i`. No SQL can use a
      // trigger, and a trigger can have the name of a table that the export keeps (triggers do
      // not share names with tables, views and indexes), so adding its name would skip too much.
      if (object.type !== 'trigger') skip(object.name);
    }
  }
  return dependents;
}

/** The names that an object can use, in lower case. An index uses only its own table. */
function namesUsedBy(object: SchemaObject): string[] {
  if (object.type === 'index') return [lowerCaseAscii(object.tbl_name)];
  return tokenNames(object).map((token) => lowerCaseAscii(dequote(token)));
}

/** The text of each token of a trigger or a view. */
function tokenNames(object: SchemaObject): string[] {
  const tokens = sqlite3RunParser(object.sql);
  if (tokens._tag === 'err') {
    throw new Error(
      `D1 Export error: cannot read the ${object.type} ${object.name}: ${tokens.error}`
    );
  }
  return tokens.value.map(({ z, n }) => object.sql.slice(z, z + n));
}

/**
 * The name in lower case, as SQLite compares names (sqlite3StrICmp() in src/util.c). Only the
 * ASCII letters A to Z change. For example, `Ä` and `ä` are different names in SQLite.
 */
export function lowerCaseAscii(name: string) {
  return name.replace(/[A-Z]/g, (letter) => letter.toLowerCase());
}

/**
 * Remove the quotes of a quoted name or string, as sqlite3Dequote() in src/util.c does: `"a""b"`,
 * `'a''b'`, `` `a``b` `` and `[a"b]`. Other text is returned unchanged.
 */
export function dequote(text: string) {
  const open = text[0];
  if (open !== '"' && open !== "'" && open !== '`' && open !== '[') return text;
  const close = open === '[' ? ']' : open;
  let result = '';
  for (let i = 1; i < text.length; i++) {
    const char = text[i];
    if (char === close) {
      // A doubled quote is one quote character. The tokenizer ends [...] at the first ], so
      // a name in [...] never has ]].
      if (text[i + 1] === close) {
        result += close;
        i++;
      } else {
        break;
      }
    } else {
      result += char;
    }
  }
  return result;
}
