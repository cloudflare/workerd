// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// What SQL that comes from the application may use, which the authorizer in sqlite.c++ applies, and
// SQLite's limits. This is plain C, so that a build of SQLite that has an authorizer of its own can
// have the same policy.

// A file that includes SQLite's amalgamation has this already.
#ifndef SQLITE3_H
#include <sqlite3.h>
#endif

// We allowlist these SQLite functions.
static const char* const SQLITE_POLICY_FUNCTIONS[] = {
  // https://www.sqlite.org/lang_corefunc.html
  "abs",
  "changes",
  "char",
  "coalesce",
  "concat",
  "concat_ws",
  "format",
  "glob",
  "hex",
  "ifnull",
  "iif",
  "instr",
  "last_insert_rowid",
  "length",
  "like",
  "likelihood",
  "likely",
  "load_extension",
  "lower",
  "ltrim",
  "max_scalar",
  "min_scalar",
  "nullif",
  "octet_length",
  "printf",
  "quote",
  "random",
  "randomblob",
  "replace",
  "round",
  "rtrim",
  "sign",
  "soundex",
  // These functions query SQLite internals and build details in a way we'd prefer not to reveal.
  // "sqlite_compileoption_get",
  // "sqlite_compileoption_used",
  // "sqlite_offset",
  // "sqlite_source_id",
  // "sqlite_version",
  "substr",
  "substring",
  "total_changes",
  "trim",
  "typeof",
  "unhex",
  "unicode",
  "unlikely",
  "upper",
  "zeroblob",

  // https://www.sqlite.org/lang_datefunc.html
  "date",
  "time",
  "datetime",
  "julianday",
  "unixepoch",
  "strftime",
  "timediff",
  "current_date",
  "current_time",
  "current_timestamp",

  // https://www.sqlite.org/lang_aggfunc.html
  "avg",
  "count",
  "group_concat",
  "max",
  "min",
  "string_agg",
  "sum",
  "total",

  // https://www.sqlite.org/windowfunctions.html#biwinfunc
  "row_number",
  "rank",
  "dense_rank",
  "percent_rank",
  "cume_dist",
  "ntile",
  "lag",
  "lead",
  "first_value",
  "last_value",
  "nth_value",

  // https://www.sqlite.org/lang_mathfunc.html
  "acos",
  "acosh",
  "asin",
  "asinh",
  "atan",
  "atan2",
  "atanh",
  "ceil",
  "cos",
  "cosh",
  "degrees",
  "exp",
  "floor",
  "ln",
  "log",
  "log2",
  "mod",
  "pi",
  "pow",
  "radians",
  "sin",
  "sinh",
  "sqrt",
  "tan",
  "tanh",
  "trunc",

  // https://www.sqlite.org/json1.html
  "json",
  "jsonb",
  "json_array",
  "jsonb_array",
  "json_array_length",
  "json_extract",
  "jsonb_extract",
  "->",
  "->>",
  "json_insert",
  "jsonb_insert",
  "json_object",
  "jsonb_object",
  "json_patch",
  "jsonb_patch",
  "json_remove",
  "jsonb_remove",
  "json_replace",
  "jsonb_replace",
  "json_set",
  "jsonb_set",
  "json_type",
  "json_valid",
  "json_quote",
  "json_group_array",
  "jsonb_group_array",
  "json_group_object",
  "jsonb_group_object",
  "json_each",
  "json_tree",

  // https://www.sqlite.org/fts5.html
  "match",
  "highlight",
  "bm25",
  "snippet",

  // https://www.sqlite.org/rtree.html
  "rtreecheck",

  // https://www.sqlite.org/lang_altertable.html
  // Functions declared in https://sqlite.org/src/file?name=src/alter.c&ci=trunk
  "sqlite_rename_column",
  "sqlite_rename_table",
  "sqlite_rename_test",
  "sqlite_drop_column",
  "sqlite_rename_quotefix",
  // ADD COLUMN uses these to validate existing rows against the new column's constraints.
  "sqlite_check_type",
  "sqlite_fail",
};

enum SqlitePolicyPragmaSignature {
  SQLITE_POLICY_PRAGMA_NO_ARG,
  SQLITE_POLICY_PRAGMA_BOOLEAN,
  SQLITE_POLICY_PRAGMA_OBJECT_NAME,
  SQLITE_POLICY_PRAGMA_OPTIONAL_OBJECT_NAME,
  SQLITE_POLICY_PRAGMA_NULL_OR_NUMBER,
  SQLITE_POLICY_PRAGMA_NULL_NUMBER_OR_OBJECT_NAME,
};

// We allowlist these SQLite pragmas (for read only, never with arguments).
// https://www.sqlite.org/pragma.html
//
// `PRAGMA table_list` takes no argument that matters, and is allowed too. Annoyingly, it will list
// internal tables. However, the existence of these tables isn't really a secret, we just don't want
// people to access them.
static const struct {
  const char* name;
  enum SqlitePolicyPragmaSignature signature;
} SQLITE_POLICY_PRAGMAS[] = {
  {"data_version", SQLITE_POLICY_PRAGMA_NO_ARG},

  // The R*Tree module issues `PRAGMA page_size` (with no argument) internally to read the current
  // page size. `PRAGMA page_size=N`, which would attempt to change the page size, is still
  // rejected.
  {"page_size", SQLITE_POLICY_PRAGMA_NO_ARG},

  // The fts5vocab module issues `PRAGMA encoding` (with no argument) internally to confirm UTF-8
  // encoding before enabling index range scans and ORDER BY pass-through on the term column.
  // `PRAGMA encoding=...`, which would attempt to change the encoding, is still rejected.
  {"encoding", SQLITE_POLICY_PRAGMA_NO_ARG},

  // We allowlist some SQLite pragmas for changing internal state

  // Toggle constraints on/off
  {"case_sensitive_like", SQLITE_POLICY_PRAGMA_BOOLEAN},
  {"foreign_keys", SQLITE_POLICY_PRAGMA_BOOLEAN},
  {"defer_foreign_keys", SQLITE_POLICY_PRAGMA_BOOLEAN},
  {"ignore_check_constraints", SQLITE_POLICY_PRAGMA_BOOLEAN},
  {"legacy_alter_table", SQLITE_POLICY_PRAGMA_BOOLEAN},
  {"recursive_triggers", SQLITE_POLICY_PRAGMA_BOOLEAN},
  {"reverse_unordered_selects", SQLITE_POLICY_PRAGMA_BOOLEAN},

  // Takes an argument of table name or index name, returns info about it.
  {"table_info", SQLITE_POLICY_PRAGMA_OBJECT_NAME},
  {"table_xinfo", SQLITE_POLICY_PRAGMA_OBJECT_NAME},
  {"foreign_key_check", SQLITE_POLICY_PRAGMA_OPTIONAL_OBJECT_NAME},
  {"foreign_key_list", SQLITE_POLICY_PRAGMA_OBJECT_NAME},
  {"index_info", SQLITE_POLICY_PRAGMA_OBJECT_NAME},
  {"index_list", SQLITE_POLICY_PRAGMA_OBJECT_NAME},
  {"index_xinfo", SQLITE_POLICY_PRAGMA_OBJECT_NAME},

  // Takes an argument of table name/index name OR a max number of results, or nothing
  {"quick_check", SQLITE_POLICY_PRAGMA_NULL_NUMBER_OR_OBJECT_NAME},

  // Takes a number representing a bit mask or nothing to use the default mask.
  {"optimize", SQLITE_POLICY_PRAGMA_NULL_OR_NUMBER},
};

// SQLite offers many different ways to express booleans, which can also be in quotes. A value is one
// if it starts with any of these, in any case.
static const char* const SQLITE_POLICY_BOOLEANS[] = {
  "true",
  "false",
  "yes",
  "no",
  "on",
  "off",
  "1",
  "0",
};

// Virtual tables are tables backed by some native-code callbacks. We don't support these except for:
// - FTS5 (Full Text Search) https://www.sqlite.org/fts5.html
//   (Which also includes fts5vocab: "[fts5vocab] is available whenever FTS5 is")
// - RTREE (spatial index) https://www.sqlite.org/rtree.html
//   (Which also includes rtree_i32, the 32-bit-integer-coordinate variant)
static const char* const SQLITE_POLICY_MODULES[] = {"fts5", "fts5vocab", "rtree", "rtree_i32"};

// The most bytes that a value or a row can have.
enum { SQLITE_POLICY_MAX_LENGTH = 8 * 1024 * 1024 + 34 };
// The most parameters that a statement can have.
enum { SQLITE_POLICY_MAX_PARAMETERS = 100 };

// We use most of the suggested limits from sqlite.org/security.html.
static const struct {
  int id;
  int limit;
} SQLITE_POLICY_LIMITS[] = {
  {SQLITE_LIMIT_LENGTH, SQLITE_POLICY_MAX_LENGTH},
  {SQLITE_LIMIT_SQL_LENGTH, 100000},
  {SQLITE_LIMIT_COLUMN, 100},
  {SQLITE_LIMIT_EXPR_DEPTH, 100},
  // Enforces limits on UNION/UNION ALL/INTERSECT/etc
  // https://www.sqlite.org/limits.html#max_compound_select
  {SQLITE_LIMIT_COMPOUND_SELECT, 5},
  {SQLITE_LIMIT_VDBE_OP, 250000},
  // For SQLITE_LIMIT_FUNCTION_ARG we use the default instead of the "security" recommendation
  // because there are too many valid use cases for large argument lists, especially json_object.
  {SQLITE_LIMIT_FUNCTION_ARG, 127},
  {SQLITE_LIMIT_ATTACHED, 0},
  {SQLITE_LIMIT_LIKE_PATTERN_LENGTH, 50},
  {SQLITE_LIMIT_VARIABLE_NUMBER, SQLITE_POLICY_MAX_PARAMETERS},
  {SQLITE_LIMIT_TRIGGER_DEPTH, 10},
  {SQLITE_LIMIT_WORKER_THREADS, 0},
};
