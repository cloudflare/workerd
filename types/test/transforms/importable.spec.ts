// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import assert from "assert";
import { test } from "node:test";
import path from "path";
import ts from "typescript";
import { printer } from "../../src/print";
import { createMemoryProgram } from "../../src/program";
import { createImportableTransformer } from "../../src/transforms";

test("createImportableTransformer: exports top-level declarations", () => {
  const source = `declare class A {
}
interface B {
    b: string;
}
declare module "thing" {
    class C {
    }
}
`;

  const sourcePath = path.resolve(__dirname, "source.ts");
  const sources = new Map([[sourcePath, source]]);
  const program = createMemoryProgram(sources);
  const sourceFile = program.getSourceFile(sourcePath);
  assert(sourceFile !== undefined);

  const result = ts.transform(sourceFile, [createImportableTransformer()]);
  assert.strictEqual(result.transformed.length, 1);

  const output = printer.printFile(result.transformed[0]);
  assert.strictEqual(
    output,
    `export declare class A {
}
export interface B {
    b: string;
}
`
  );
});

test("createImportableTransformer: keeps the empty Disposable global", () => {
  // An exported empty `Disposable` would shadow the standard lib's in the
  // module, so interfaces extending it would lose `[Symbol.dispose]`
  const source = `// Empty for TypeScript versions before 5.2
interface Disposable {
}
interface SqlStorageCursor extends Disposable {
}
`;

  const sourcePath = path.resolve(__dirname, "source.ts");
  const sources = new Map([[sourcePath, source]]);
  const program = createMemoryProgram(sources);
  const sourceFile = program.getSourceFile(sourcePath);
  assert(sourceFile !== undefined);

  const result = ts.transform(sourceFile, [createImportableTransformer()]);
  assert.strictEqual(result.transformed.length, 1);

  const output = printer.printFile(result.transformed[0]);
  assert.strictEqual(
    output,
    `// Empty for TypeScript versions before 5.2
declare global {
    interface Disposable {
    }
}
export interface SqlStorageCursor extends Disposable {
}
`
  );
});
