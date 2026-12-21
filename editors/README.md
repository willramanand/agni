# Agni editor support

The [first editor milestones](../docs/history.md#crux_editor_tooling_requirements) introduced highlighting,
bracket matching and indentation for Agni (`.agni`). The grammars never decide whether code is
valid and contain no formatting or analysis logic. Language intelligence comes from the language
server `agni lsp`. Both extensions use `agni` on PATH by default.

| Directory | What |
| --- | --- |
| `tree-sitter-agni/` | Tree-sitter grammar (error-tolerant), corpus tests, standard queries. Used by Zed; reusable by Neovim, Helix and others. |
| `zed/` | Zed extension: language config, Zed queries, Rust extension that starts `agni lsp`. |
| `vscode/` | VS Code extension: TextMate grammar, language configuration, `vscode-languageclient` integration that starts `agni lsp`. |

## Install

### Zed

1. Put the `agni` toolchain on PATH (`agni lsp` must start from a shell in the project).
2. Use the pinned grammar in `zed/extension.toml`. For unpublished work, set
   `[grammars.agni] repository` to a `file://` URL for your local clone.
3. Confirm the pin contains the grammar with
   `git cat-file -t <rev>:editors/tree-sitter-agni/src/parser.c`. It should print `blob`.
4. Command palette -> `zed: install dev extension` -> select `editors/zed`. Zed clones the
   grammar at `rev`, compiles it to wasm and builds the Rust extension.
5. Open a `.agni` file; the status bar language says `Agni`. Errors: `zed: open log`.

Grammar `rev` rule: `rev` is a commit on `main` that contains the current
`editors/tree-sitter-agni`. After any grammar change, commit the grammar, then bump `rev` to
that commit in a follow-up commit (a commit cannot name itself), and re-pin whenever a merge,
squash or rebase rewrites the grammar commit (unreachable `rev` = Zed cannot load the grammar).
Zed loads the queries from the working tree but the grammar from `rev`, so a query using a
node or token newer than `rev` makes Zed drop the whole language ("Invalid node type"). The
`editor-manifests` ctest guards the grammar and server names and, via
`scripts/check_zed_grammar_pin.py`, fails when `rev`'s `src/node-types.json` lacks any node,
token or field the Zed queries use: grammar edits that the queries pick up require the `rev`
bump. Details:
[zed/README.md](zed/README.md).

### VS Code

```sh
cd editors/vscode
npm ci
npm run package                      # builds agni.vsix
code --install-extension agni.vsix
```

Details, including a development host and Restricted Mode behaviour:
[vscode/README.md](vscode/README.md).

## What works now

Language server (both editors, `agni lsp`): diagnostics while typing (several per file,
syntax errors included), hover with `///` docs, go to definition, completion (scope,
members, `module::`, variants, every type slot, call snippets), signature help, document
symbols, folding, smart select (selection ranges), formatting (`agni fmt` rules). Since R3c:
find references, document highlight, workspace symbols, rename (refused outside the
workspace folders), semantic tokens, inlay hints (types, parameter names, borrow sources;
settings `agni.inlayHints.*`), quick fixes (fill match arms, import, `let` -> `var`, make
`pub`, `from NAME`), auto-import completion and call hierarchy. Package names appear by name,
never as internal ids. See the [language server bounds](../src/lsp/Bounds.hpp).

Grammars:

- `.agni` file association, syntax highlighting for current and planned syntax (modules,
  imports, `fn ... fails E`, `from` borrow clauses, structs, enums and `.variant` patterns,
  `match`, `if let`, ownership and reference types, optionals, `T*`, `T[N]` (constant length
  expressions), `[value; count]`, `type` aliases, `Slice<T>` / `SliceMut<T>`, generics,
  `@target::...` annotations, numeric literals with separators, hex/binary bodies, exponents
  and type suffixes, string escapes, `//`, `///` and `/* */` comments).
- Bracket matching, auto-closing pairs, comment toggling, indentation (4 spaces, attached
  braces following the [original formatting rules](../docs/history.md#formatting)).
- Zed only: outline / symbol list from tree-sitter (`outline.scm`).

## Pending

- Manual verification in Zed and VS Code beyond automated protocol tests.
- Marketplace and extension-registry publishing.

Neither extension downloads the language server. Install the Agni toolchain before starting the
editor. VS Code also accepts the executable path in `agni.server.path`.

## Checks

```sh
(cd editors/tree-sitter-agni && npm ci && npx tree-sitter test)
(cd editors/vscode && npm ci && npm test && npm run compile && npm run test:host)
(cd editors/zed && cargo build --target wasm32-wasip2 --release)
python scripts/check-editor-grammars.py --vscode   # repository root
```

`check-editor-grammars.py` parses every example, formatter fixture and accepted-program fixture
extracted from `tests/test_compiler.py` / `docs/*_cases.json` with tree-sitter (any `ERROR` or
`MISSING` node fails), compiles every tree-sitter and Zed query, and with `--vscode` tokenizes
the same fixtures with the TextMate grammar. In-editor rendering is checked by hand.
