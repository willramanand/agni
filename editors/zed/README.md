# Agni for Zed

Syntax highlighting, bracket matching, auto-indent and outline for `.agni` files, from the
tree-sitter grammar in `editors/tree-sitter-agni`. When `agni` is on PATH the extension also
starts `agni lsp` (stdio) for [language intelligence](../../docs/manual/02-toolchain.md#agni-lsp). Without `agni` on PATH Zed
logs one "Agni language server unavailable" error and syntax features keep working.

## Install as a dev extension

Requirements: Rust installed through `rustup` (Zed builds the extension for `wasm32-wasip2`
and adds the target itself) and a local clone of this repository.

1. Keep `[grammars.agni]` in `extension.toml` pointed at the Agni repository for a published
   grammar. To test a local commit, use a local URL such as `file:///home/me/src/agni` or
   `file:///C:/repos/agni` for `repository` and set `rev` to that commit.
2. From the clone, check that `git cat-file -t <rev>:editors/tree-sitter-agni/src/parser.c`
   prints `blob` and that `python scripts/check_zed_grammar_pin.py` succeeds.
3. In Zed: command palette -> `zed: install dev extension` -> select this `editors/zed`
   directory. Zed fetches the grammar at `rev`, compiles it to wasm, and builds the Rust
   extension.
4. Open any `.agni` file. Check the language selector in the status bar says `Agni`.

After editing the extension, use `zed: rebuild dev extension` (or reinstall). Errors appear
in `zed: open log`.

## How the grammar is referenced

Zed only loads grammars from git: it clones `repository`, checks out `rev`, and compiles
`<path>/src/parser.c`. The grammar is in this repository, so:

- `rev` pins an exact commit that contains `editors/tree-sitter-agni`. After changing the
  grammar, commit it, then update `rev` to that commit in a follow-up commit (a commit cannot
  name itself). `python scripts/check_zed_grammar_pin.py` (ctest `editor-manifests`) fails
  when a query here uses a node, token or field the pinned grammar lacks.
- `rev` must stay reachable: squashing or rebasing the grammar commit away breaks the
  reference until `rev` is updated.
- Keep machine-specific `file://` URLs out of the distributed extension.

## Language server

The extension runs `agni lsp` found through `worktree.which("agni")` (the worktree's shell
PATH), with the shell environment. There is no download or auto-update; install the Agni
toolchain and put `agni` on PATH.

Inlay hints show when Zed's `inlay_hints.enabled` is on. Each kind has its own switch (all
`true` by default), applied live:

```json
{
  "lsp": {
    "agni": {
      "settings": {
        "inlayHints": {
          "bindingTypes": true,
          "parameterNames": false,
          "borrowSources": true,
          "moves": true
        }
      }
    }
  }
}
```

`moves` shows `moved` after the value of each `move`. With the cursor on the `&` / `&mut` of a
borrow, Zed's symbol highlight marks the loan's region (the borrow and the later reads of a
variable holding it).

## Run / test

`languages/agni/runnables.scm` marks a free `fn main` with `agni-main`. The matching tasks in
`languages/agni/tasks.json` run `agni run` or `agni test` in the file's directory. Agni searches
upward for `agni.toml`. A named test has its own `agni-test` action that passes the test name
as a separate argument.

## Build check (no Zed needed)

```sh
cargo build --target wasm32-wasip2 --release
python ../../scripts/check-editor-grammars.py   # also compiles the queries in languages/agni
```
