// NOTE: this file is duplicated between miniflare and d1-workers, and should be kept in sync by hand.
// Please tag someone from the D1 team as a reviewer and they will do this for you.
//
// TypeScript port of src/tokenize.c from SQLite 3.53.4. See ../README.md for the provenance, the
// SHORTCUT and DEVIATION items, and how to update the port.

import { charAt, err, ok, type ParseResult } from '../port';
import { ctype } from './global';
import {
  SQLITE_DIGIT_SEPARATOR,
  sqlite3Isdigit,
  sqlite3Isspace,
  sqlite3Isxdigit,
} from './sqliteInt';

/**
 * The token types that sqlite3GetToken() returns (the TK_* codes of parse.h, without "TK_").
 * SHORTCUT (1): keywords are not recognized, so every keyword is "ID".
 */
export type TokenType =
  | 'SPACE'
  | 'COMMENT'
  | 'PTR'
  | 'MINUS'
  | 'LP'
  | 'RP'
  | 'SEMI'
  | 'PLUS'
  | 'STAR'
  | 'SLASH'
  | 'REM'
  | 'EQ'
  | 'LE'
  | 'NE'
  | 'LSHIFT'
  | 'LT'
  | 'GE'
  | 'RSHIFT'
  | 'GT'
  | 'ILLEGAL'
  | 'BITOR'
  | 'CONCAT'
  | 'COMMA'
  | 'BITAND'
  | 'BITNOT'
  | 'STRING'
  | 'ID'
  | 'DOT'
  | 'INTEGER'
  | 'QNUMBER'
  | 'FLOAT'
  | 'VARIABLE'
  | 'BLOB';

/** A token: its type, and the range [z, z + n) of the SQL text (`Token` in sqliteInt.h). */
export type Token = {
  readonly tokenType: TokenType;
  readonly z: number;
  readonly n: number;
};

// "Character classes for tokenizing"
// https://github.com/sqlite/sqlite/blob/b09c88c14082339b66c7b7158d609a771e64ca69/src/tokenize.c#L29-L59
const CC_X = 0; /* The letter 'x', or start of BLOB literal */
const CC_KYWD0 = 1; /* First letter of a keyword */
const CC_KYWD = 2; /* Alphabetics or '_'.  Usable in a keyword */
const CC_DIGIT = 3; /* Digits */
const CC_DOLLAR = 4; /* '$' */
const CC_VARALPHA = 5; /* '@', '#', ':'.  Alphabetic SQL variables */
const CC_VARNUM = 6; /* '?'.  Numeric SQL variables */
const CC_SPACE = 7; /* Space characters */
const CC_QUOTE = 8; /* '"', '\'', or '`'.  String literals, quoted ids */
const CC_QUOTE2 = 9; /* '['.   [...] style quoted ids */
const CC_PIPE = 10; /* '|'.   Bitwise OR or concatenate */
const CC_MINUS = 11; /* '-'.  Minus or SQL-style comment */
const CC_LT = 12; /* '<'.  Part of < or <= or <> */
const CC_GT = 13; /* '>'.  Part of > or >= */
const CC_EQ = 14; /* '='.  Part of = or == */
const CC_BANG = 15; /* '!'.  Part of != */
const CC_SLASH = 16; /* '/'.  / or c-style comment */
const CC_LP = 17; /* '(' */
const CC_RP = 18; /* ')' */
const CC_SEMI = 19; /* ';' */
const CC_PLUS = 20; /* '+' */
const CC_STAR = 21; /* '*' */
const CC_PERCENT = 22; /* '%' */
const CC_COMMA = 23; /* ',' */
const CC_AND = 24; /* '&' */
const CC_TILDA = 25; /* '~' */
const CC_DOT = 26; /* '.' */
const CC_ID = 27; /* unicode characters usable in IDs */
const CC_ILLEGAL = 28; /* Illegal character */
const CC_NUL = 29; /* 0x00 */
const CC_BOM = 30; /* First byte of UTF8 BOM:  0xEF 0xBB 0xBF */

// Port of aiClass[] (SQLITE_ASCII), for the characters 0x00 to 0x7f. See aiClassOf() for the
// others.
// https://github.com/sqlite/sqlite/blob/b09c88c14082339b66c7b7158d609a771e64ca69/src/tokenize.c#L61-L80
// prettier-ignore
const aiClass: readonly number[] = [
/*         x0  x1  x2  x3  x4  x5  x6  x7  x8  x9  xa  xb  xc  xd  xe  xf */
/* 0x */   29, 28, 28, 28, 28, 28, 28, 28, 28,  7,  7, 28,  7,  7, 28, 28,
/* 1x */   28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28,
/* 2x */    7, 15,  8,  5,  4, 22, 24,  8, 17, 18, 21, 20, 23, 11, 26, 16,
/* 3x */    3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  5, 19, 12, 14, 13,  6,
/* 4x */    5,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,
/* 5x */    1,  1,  1,  1,  1,  1,  1,  1,  0,  2,  2,  9, 28, 28, 28,  2,
/* 6x */    8,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1,
/* 7x */    1,  1,  1,  1,  1,  1,  1,  1,  0,  2,  2, 28, 10, 28, 25, 28,
];

// DEVIATION (2): the C table gives CC_ID to every byte of 0x80 or more, except the first byte of
// the UTF-8 byte order mark (0xEF), which is CC_BOM. In UTF-16, the byte order mark is the single
// code unit U+FEFF. Every other code unit of 0x80 or more is CC_ID.
function aiClassOf(c: number): number {
  if (c < 0x80) return aiClass[c] ?? CC_ILLEGAL;
  return c === 0xfeff ? CC_BOM : CC_ID;
}

// "If X is a character that can be used in an identifier then IdChar(X) will be true."
// https://github.com/sqlite/sqlite/blob/b09c88c14082339b66c7b7158d609a771e64ca69/src/tokenize.c#L168
function IdChar(c: number): boolean {
  return (ctype(c) & 0x46) !== 0;
}

/**
 * Port of sqlite3GetToken(): "Return the length (in bytes) of the token that begins at z[0].
 * Store the token type in *tokenType before returning."
 *
 * DEVIATION (3): the token begins at `z[p]`, and the length and the type are returned together.
 * https://github.com/sqlite/sqlite/blob/b09c88c14082339b66c7b7158d609a771e64ca69/src/tokenize.c#L273-L592
 */
export function sqlite3GetToken(
  zSql: string,
  p: number
): { readonly n: number; readonly tokenType: TokenType } {
  const z = (k: number) => charAt(zSql, p + k);
  let i: number;
  let c: number;
  let tokenType: TokenType;
  const result = (n: number, type: TokenType) => ({ n, tokenType: type });
  // "Switch on the character-class of the first byte of the token."
  switch (aiClassOf(z(0))) {
    case CC_SPACE: {
      for (i = 1; sqlite3Isspace(z(i)); i++) {}
      return result(i, 'SPACE');
    }
    case CC_MINUS: {
      if (z(1) === 0x2d /* '-' */) {
        for (i = 2; (c = z(i)) !== 0 && c !== 0x0a /* '\n' */; i++) {}
        return result(i, 'COMMENT');
      } else if (z(1) === 0x3e /* '>' */) {
        return result(2 + (z(2) === 0x3e /* '>' */ ? 1 : 0), 'PTR');
      }
      return result(1, 'MINUS');
    }
    case CC_LP: {
      return result(1, 'LP');
    }
    case CC_RP: {
      return result(1, 'RP');
    }
    case CC_SEMI: {
      return result(1, 'SEMI');
    }
    case CC_PLUS: {
      return result(1, 'PLUS');
    }
    case CC_STAR: {
      return result(1, 'STAR');
    }
    case CC_SLASH: {
      if (z(1) !== 0x2a /* '*' */ || z(2) === 0) {
        return result(1, 'SLASH');
      }
      for (
        i = 3, c = z(2);
        (c !== 0x2a /* '*' */ || z(i) !== 0x2f) /* '/' */ && (c = z(i)) !== 0;
        i++
      ) {}
      if (c) i++;
      return result(i, 'COMMENT');
    }
    case CC_PERCENT: {
      return result(1, 'REM');
    }
    case CC_EQ: {
      return result(1 + (z(1) === 0x3d /* '=' */ ? 1 : 0), 'EQ');
    }
    case CC_LT: {
      if ((c = z(1)) === 0x3d /* '=' */) {
        return result(2, 'LE');
      } else if (c === 0x3e /* '>' */) {
        return result(2, 'NE');
      } else if (c === 0x3c /* '<' */) {
        return result(2, 'LSHIFT');
      } else {
        return result(1, 'LT');
      }
    }
    case CC_GT: {
      if ((c = z(1)) === 0x3d /* '=' */) {
        return result(2, 'GE');
      } else if (c === 0x3e /* '>' */) {
        return result(2, 'RSHIFT');
      } else {
        return result(1, 'GT');
      }
    }
    case CC_BANG: {
      if (z(1) !== 0x3d /* '=' */) {
        return result(1, 'ILLEGAL');
      } else {
        return result(2, 'NE');
      }
    }
    case CC_PIPE: {
      if (z(1) !== 0x7c /* '|' */) {
        return result(1, 'BITOR');
      } else {
        return result(2, 'CONCAT');
      }
    }
    case CC_COMMA: {
      return result(1, 'COMMA');
    }
    case CC_AND: {
      return result(1, 'BITAND');
    }
    case CC_TILDA: {
      return result(1, 'BITNOT');
    }
    case CC_QUOTE: {
      const delim = z(0);
      for (i = 1; (c = z(i)) !== 0; i++) {
        if (c === delim) {
          if (z(i + 1) === delim) {
            i++;
          } else {
            break;
          }
        }
      }
      if (c === 0x27 /* '\'' */) {
        return result(i + 1, 'STRING');
      } else if (c !== 0) {
        return result(i + 1, 'ID');
      } else {
        return result(i, 'ILLEGAL');
      }
    }
    case CC_DOT:
    case CC_DIGIT: {
      if (aiClassOf(z(0)) === CC_DOT && !sqlite3Isdigit(z(1))) {
        return result(1, 'DOT');
      }
      // "If the next character is a digit, this is a floating point number that begins with
      // ".".  Fall thru into the next case"
      tokenType = 'INTEGER';
      if (
        z(0) === 0x30 /* '0' */ &&
        (z(1) === 0x78 /* 'x' */ || z(1) === 0x58) /* 'X' */ &&
        sqlite3Isxdigit(z(2))
      ) {
        for (i = 3; ; i++) {
          if (!sqlite3Isxdigit(z(i))) {
            if (z(i) === SQLITE_DIGIT_SEPARATOR) {
              tokenType = 'QNUMBER';
            } else {
              break;
            }
          }
        }
      } else {
        for (i = 0; ; i++) {
          if (!sqlite3Isdigit(z(i))) {
            if (z(i) === SQLITE_DIGIT_SEPARATOR) {
              tokenType = 'QNUMBER';
            } else {
              break;
            }
          }
        }
        if (z(i) === 0x2e /* '.' */) {
          if (tokenType === 'INTEGER') tokenType = 'FLOAT';
          for (i++; ; i++) {
            if (!sqlite3Isdigit(z(i))) {
              if (z(i) === SQLITE_DIGIT_SEPARATOR) {
                tokenType = 'QNUMBER';
              } else {
                break;
              }
            }
          }
        }
        if (
          (z(i) === 0x65 /* 'e' */ || z(i) === 0x45) /* 'E' */ &&
          (sqlite3Isdigit(z(i + 1)) ||
            ((z(i + 1) === 0x2b /* '+' */ || z(i + 1) === 0x2d) /* '-' */ &&
              sqlite3Isdigit(z(i + 2))))
        ) {
          if (tokenType === 'INTEGER') tokenType = 'FLOAT';
          for (i += 2; ; i++) {
            if (!sqlite3Isdigit(z(i))) {
              if (z(i) === SQLITE_DIGIT_SEPARATOR) {
                tokenType = 'QNUMBER';
              } else {
                break;
              }
            }
          }
        }
      }
      while (IdChar(z(i))) {
        tokenType = 'ILLEGAL';
        i++;
      }
      return result(i, tokenType);
    }
    case CC_QUOTE2: {
      for (i = 1, c = z(0); c !== 0x5d /* ']' */ && (c = z(i)) !== 0; i++) {}
      return result(i, c === 0x5d /* ']' */ ? 'ID' : 'ILLEGAL');
    }
    case CC_VARNUM: {
      for (i = 1; sqlite3Isdigit(z(i)); i++) {}
      return result(i, 'VARIABLE');
    }
    case CC_DOLLAR:
    case CC_VARALPHA: {
      let n = 0;
      tokenType = 'VARIABLE';
      for (i = 1; (c = z(i)) !== 0; i++) {
        if (IdChar(c)) {
          n++;
        } else if (c === 0x28 /* '(' */ && n > 0) {
          do {
            i++;
          } while (
            (c = z(i)) !== 0 &&
            !sqlite3Isspace(c) &&
            c !== 0x29 /* ')' */
          );
          if (c === 0x29 /* ')' */) {
            i++;
          } else {
            tokenType = 'ILLEGAL';
          }
          break;
        } else if (c === 0x3a /* ':' */ && z(i + 1) === 0x3a /* ':' */) {
          i++;
        } else {
          break;
        }
      }
      if (n === 0) tokenType = 'ILLEGAL';
      return result(i, tokenType);
    }
    case CC_KYWD0: {
      if (aiClassOf(z(1)) > CC_KYWD) {
        i = 1;
        break;
      }
      for (i = 2; aiClassOf(z(i)) <= CC_KYWD; i++) {}
      if (IdChar(z(i))) {
        // "This token started out using characters that can appear in keywords, but z[i] is a
        // character not allowed within keywords, so this must be an identifier instead"
        i++;
        break;
      }
      // SHORTCUT (1): keywordCode() is not ported. It gives the token type of a keyword, and
      // always returns i, so the token ends here for a keyword and for a name.
      return result(i, 'ID');
    }
    case CC_X: {
      if (z(1) === 0x27 /* '\'' */) {
        tokenType = 'BLOB';
        for (i = 2; sqlite3Isxdigit(z(i)); i++) {}
        if (z(i) !== 0x27 /* '\'' */ || i % 2) {
          tokenType = 'ILLEGAL';
          while (z(i) && z(i) !== 0x27 /* '\'' */) {
            i++;
          }
        }
        if (z(i)) i++;
        return result(i, tokenType);
      }
      // "If it is not a BLOB literal, then it must be an ID, since no SQL keywords start with
      // the letter 'x'.  Fall through"
      i = 1;
      break;
    }
    case CC_KYWD:
    case CC_ID: {
      i = 1;
      break;
    }
    case CC_BOM: {
      // DEVIATION (2): U+FEFF is the whole byte order mark (0xEF 0xBB 0xBF in UTF-8).
      return result(1, 'SPACE');
    }
    case CC_NUL: {
      return result(0, 'ILLEGAL');
    }
    default: {
      return result(1, 'ILLEGAL');
    }
  }
  while (IdChar(z(i))) {
    i++;
  }
  return result(i, 'ID');
}

/**
 * Port of the token loop of sqlite3RunParser(), for a statement of `sqlite_schema`: split the
 * statement into tokens, without spaces and comments.
 *
 * DEVIATION (3): the tokens are returned instead of given to the Lemon parser, and the loop does
 * not add the TK_SEMI and 0 tokens at the end of the input. The loop does not change the type of
 * WINDOW, OVER and FILTER, which SHORTCUT (1) does not recognize. Comments are skipped as when
 * SQLite reads the schema again (`db->init.busy`).
 *
 * @returns The tokens, or the error of SQLite for an illegal token, "unrecognized token: ...".
 *   SQLite accepted the statement when it was created, so an error means that this port and SQLite
 *   do not agree.
 * https://github.com/sqlite/sqlite/blob/b09c88c14082339b66c7b7158d609a771e64ca69/src/tokenize.c#L600-L720
 */
export function sqlite3RunParser(zSql: string): ParseResult<Token[]> {
  const tokens: Token[] = [];
  let p = 0;
  while (1) {
    const { n, tokenType } = sqlite3GetToken(zSql, p);
    if (tokenType === 'SPACE' || tokenType === 'COMMENT') {
      p += n;
      continue;
    }
    // "Upon reaching the end of input": at the end of the string, or at a NUL character.
    if (charAt(zSql, p) === 0) break;
    if (tokenType === 'ILLEGAL') {
      return err(`unrecognized token: "${zSql.slice(p, p + n)}"`);
    }
    tokens.push({ tokenType, z: p, n });
    p += n;
  }
  return ok(tokens);
}
