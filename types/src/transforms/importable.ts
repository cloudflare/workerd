// Copyright (c) 2022-2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

import ts from "typescript";
import { ensureStatementModifiers } from "./helpers";

// This ensures that all top-level nodes are `export`ed, and removes
// `declare module` blocks.
//
// ```ts
// declare class A { ... }
// declare module "thing" {
//   class B { ... }
// }
// ```
//
// --- transforms to --->
//
// ```ts
// export declare class A { ... }
// ```
export function createImportableTransformer(): ts.TransformerFactory<ts.SourceFile> {
  return (ctx) => {
    return (node) => {
      const visitor = createVisitor(ctx);
      return ts.visitEachChild(node, visitor, ctx);
    };
  };
}

function createVisitor(ctx: ts.TransformationContext): ts.Visitor {
  return (node: ts.Node) => {
    // Remove `module` declarations (e.g. `declare module "assets:*" {...}`) as
    // these can't be `export`ed, and don't really make sense in non-ambient
    // declarations
    if (
      ts.isModuleDeclaration(node) &&
      (node.flags & ts.NodeFlags.Namespace) === 0
    ) {
      return;
    }
    // `defines/disposable.d.ts` declares an empty `Disposable` for TypeScript
    // versions before 5.2 and relies on it merging with the standard lib's.
    // Exported from a module it would be a separate type that shadows the
    // lib's, and types that extend it would lose `[Symbol.dispose]`, so keep
    // it global instead.
    if (
      ts.isInterfaceDeclaration(node) &&
      node.name.text === "Disposable" &&
      node.members.length === 0
    ) {
      return createGlobalAugmentation(node);
    }
    return ensureStatementModifiers(ctx, node, { export: true });
  };
}

function createGlobalAugmentation(
  node: ts.InterfaceDeclaration
): ts.ModuleDeclaration {
  const declaration = ts.factory.createModuleDeclaration(
    [ts.factory.createToken(ts.SyntaxKind.DeclareKeyword)],
    ts.factory.createIdentifier("global"),
    ts.factory.createModuleBlock([node]),
    ts.NodeFlags.GlobalAugmentation
  );
  // Keep the comment explaining the interface
  return ts.setTextRange(declaration, node);
}
