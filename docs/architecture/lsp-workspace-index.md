# Incremental LSP workspace indexing

> Status — implemented. Reviewed at `bb21f71fe`.

The analysis worker builds a synthetic program for each package source root
and standalone module root. Each completed program produces an independent
record of declarations, references and file identities. The worker merges
records in scan order and remaps file numbers into the current workspace.
A full index can serve workspace symbols, references, call hierarchy and
rename. Two narrower queries can finish before full semantic indexing.

## Cold queries

For workspaces with at least 32 discovered sources, background indexing
and `workspace/symbol` build a declaration catalog. The worker resolves
the package roots and language modes, lexes each local source and uses
the compiler's declaration parser and target selection. Eligible function
bodies remain spans. The catalog uses the same declaration collector,
ranking and result limit as a full index. Body errors may coexist with
searchable declarations. Smaller trees keep the complete index.

The server keeps this catalog in memory for one workspace generation.
It cannot answer semantic queries or write semantic cache records.
An existing full index can satisfy a symbol request. Both forms check
the generation and open document versions before returning a result.

For a direct module-qualified call or a public function declaration,
prepare-rename and rename can resolve a smaller set of programs. The
worker scans workspace sources with open buffers taking precedence.
It parses candidate modules and follows the relevant import and public
re-export bindings. A qualified use must be a direct call in the syntax
tree. Definitions and re-exports must match the compiler's declaration
links. Files are grouped by canonical defining path and declaration span.
The declaration must be present and every edited file must be editable.
A reference query may reuse these sites after checking the same identity.

Ambiguous uses, alternate spellings, interpolation containing the name,
failed parses or a possible collision defer to checked analysis. The same
applies if more than 16 files or 8 MiB of candidate source mention the
spelling. These bounds limit speculative work only. A scoped result
cannot satisfy general workspace requests.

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

## Parallel discovery

The analysis worker scans each level of the directory tree, resolves
manifests and assigns source files to roots using the compiler's frontend
thread pool with up to eight workers. It sorts and deduplicates paths before assigning ownership.
For a file inside nested packages the deepest matching source root wins.

On a workspace cache miss, up to four independent programs can be checked
at once. Each task owns its synthetic entry, resolution index and encoded
output. The coordinator handles cache lookup, publication and merging in
root order. A slow root holds back the next batch to bound the number of
live programs. All tasks observe the same cancellation token. Setting
`AGNI_FRONTEND_THREADS=1` runs discovery and checking serially. If the
pool cannot start a worker, the calling thread drains the queue.

## Checked imports

After import discovery, both document checks and synthetic workspace
checks can restore checked compiler state. A successful full document
check supplies the records. Completion probes and workspace-only checks
cannot populate them because they skip borrow checking.

The active module is always live. Other units are grouped by package,
with separate groups for shipped modules and standalone imports. Each
group key covers build and language settings, target, resource limits,
plan, resolved bindings, source paths and contents, embedded inputs and
the keys of upstream groups. This permits a different caller to reuse
the same imports. A change to an upstream group invalidates its consumers
even when file sizes and timestamps stay unchanged.

Restoration proceeds in dependency order. The compiler snapshot codec
rebinds references to the current program. The editor also restores
semantic links for navigation and rename. A missing prerequisite, cycle
or group the compiler cannot serialize stays on the source path. If
rebinding fails after any program state has changed, the worker discards
the program and retries from source.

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

Checked dependencies use a separate `checked` subdirectory and
authentication domain, with the same per-record and disk budgets.
**These snapshots contain source text** along with checked syntax trees,
compiler tables and semantic links. Treat the directory as private
source data. Before writing a group, the server verifies that its
source and embedded bytes match disk and its prerequisites have also
been persisted. Setting `AGNI_LSP_INDEX_DIR=off` disables these snapshots
as well as the persistent workspace records.

## Verification

With `initializationOptions.agni.testing` enabled, `agni/stats` reports
`workspace_rebuilt`, `workspace_memory_hits`, `workspace_disk_hits` and
`workspace_writes` for the latest completed build. `catalog_fresh` reports a current declaration catalog.
`qualified_rename` reports a current direct function result.
`workspace_programs` counts indexed programs or, for the declaration
catalog, nonempty source roots. The subset of hits updated from a current document
check is reported as `workspace_patched`. A second request in the same unchanged
session can use the merged index without triggering another build.

The same response reports peak worker counts for the latest workspace
build in `workspace_discovery_workers` and `workspace_root_workers`.
`workspace_dependencies_reused` counts restored units during that build.
`dependencies_stored` and `dependencies_reused` accumulate across
document analyses within one server process.

To measure persistence, start two fresh `agni lsp --stdio` processes in
sequence with the same workspace and an initially empty, isolated cache
directory. On a small workspace, send the same `workspace/symbol` query in
both processes. For a large workspace use a full semantic request such as
call hierarchy incoming calls to exercise persistent records. Compare the complete responses and check the counters.
Then edit a single open document, repeat the query, close it without saving
and query again. The tests named `test_index_*` in `tests/test_lsp.py`
exercise these transitions through real protocol messages.
