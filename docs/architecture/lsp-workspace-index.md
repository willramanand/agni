# Incremental LSP workspace indexing

> Status — implemented. Reviewed at `baf00957e`.

The analysis worker builds a synthetic program for each package source root
and standalone module root. Each completed program produces an independent
record of declarations, references and file identities. The worker merges
records in scan order and remaps file numbers into the current workspace.
Workspace symbols, references, call hierarchy and rename continue to use the
same merged index.

## Reuse and invalidation

The server still scans folder membership and resolves project plans. A record
can be reused when all of the following hold.

* The compiler build, target, test mode, language mode, resource limits,
  shipped library, workspace folders, resolved package plan, entry and ordered
  file membership match.
* Every loaded source still has the same content, including transitive imports
  outside the workspace. The live overlay takes precedence. Embedded inputs
  are checked against disk.
* The loader's filesystem observations still agree. These include missing
  candidates, path resolution and directory listings. The synthetic entry
  is visible during replay just as it was during discovery.

Input hashes and probe answers are shared only during a single build. A changed
dependency invalidates every program that consumed it. New, removed and moved
modules change the corresponding root's membership. A miss runs normal
discovery and checking for that root. Loader recovery, abandoned checks and
degraded roots cannot publish a reusable program.

A foreground rename or a reference query for a resolved function can use
the same subset of programs. The defining file and spelling determine the
scope. A scoped result cannot serve workspace symbols. Local bindings in a
completely checked document need no workspace build.
The server still checks workspace generation and document versions before
serving the merged result. A completed root may survive cancellation of a
later root without publishing a partial workspace.

## Editing a function

A record can also serve a single changed document in its own package when
a complete check of the current buffer is available. Both checks fingerprint
the module interface before borrow checking and the exact source slices
outside ordinary function bodies. Generic, async, const, single-return,
and closure-containing bodies stay in the fingerprint. The record stores
the old body ranges, with no source text.

The worker verifies the other inputs, including the bytes used by the live
analysis and any bypassed re-export modules. It replaces the changed file's
reference sites with that analysis's resolutions. It translates declaration
positions, function extents and the targets of incoming calls past each
changed body. A position inside a replaced body has no safe translation.
In that case, or if the context, interface or any dependency differs, the
worker discards the candidate and checks the program normally.

## Storage

The default directory is `lsp-index` beside the compiler's per-user cache
key. It is normally under `%LOCALAPPDATA%/agni` on Windows and
`$XDG_CACHE_HOME/agni` or `~/.cache/agni` elsewhere. Set
`AGNI_LSP_INDEX_DIR` to an absolute directory to relocate it, or to `off`
to use only in-memory reuse. A relative override disables disk storage.

Each root has a stable file slot. The record contains paths, hashes, probe
results, names, spans and reference sites. Source and embedded file bodies
are omitted. The compiler's keyed cache authentication binds the record to
its slot. Writes use the regular atomic cache publisher. Missing, mismatched,
unreadable and damaged records fall back to normal analysis.

A program that reads unsaved bytes stays in memory. On a subsequent cache
hit the worker compares those bytes with disk before saving the record.
A save notification alone cannot make the record eligible. Closing a dirty
buffer can restore its previous disk record.

The worker retains up to 128 MiB of encoded records and prefers dirty
programs. A single record over 64 MiB bypasses caching. Disk cleanup after
writes trims the oldest matching index files toward a 512 MiB budget.
These budgets do not limit the size of a workspace that can be analyzed.
Deleting the index files while the server is stopped is safe.

## Verification

With `initializationOptions.agni.testing` enabled, `agni/stats` reports
`workspace_rebuilt`, `workspace_memory_hits`, `workspace_disk_hits` and
`workspace_writes` for the latest completed build. The existing
`workspace_programs` counts successfully indexed programs regardless of
where they came from. The subset of hits updated from a current document
check is reported as `workspace_patched`. A second request in the same unchanged
session can use the merged index without triggering another build.

To measure persistence, start two fresh `agni lsp --stdio` processes in
sequence with the same workspace and an initially empty, isolated cache
directory. Send the same `workspace/symbol` query after initialization in
both processes. Compare the complete responses and check the counters.
Then edit a single open document, repeat the query, close it without saving
and query again. The tests named `test_index_*` in `tests/test_lsp.py`
exercise these transitions through real protocol messages.
