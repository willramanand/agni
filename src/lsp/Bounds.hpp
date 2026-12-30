#pragma once

// Every input bound of the language server in one table (docs/history.md#lsp
// "Bounds").
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace Agni::Lsp
{
constexpr size_t k_MaxMessageBytes = size_t{16} * 1024 * 1024;
constexpr size_t k_MaxHeaderBytes = 8192;
constexpr size_t k_MaxDocumentBytes = size_t{4} * 1024 * 1024;
constexpr size_t k_MaxOpenDocuments = 256;
constexpr size_t k_MaxOpenBytes = size_t{64} * 1024 * 1024;
constexpr size_t k_MaxContentChanges = 1024;
constexpr size_t k_MaxQueuedBytes = size_t{64} * 1024 * 1024;
constexpr size_t k_MaxRememberedCancellations = 4096;
constexpr size_t k_MaxCancelIdBytes = 256;
// Diagnostics per document before the E0002 cutoff note (D204; the CLI
// keeps --error-limit, default 32).
constexpr size_t k_MaxDocumentErrors = 1000;
constexpr int k_ExitProtocolError = 2;
// Request params (server.cpp request table): LSP positions are uinteger, 0 ..
// 2^31 - 1; any other value, or a missing / mistyped field, is InvalidParams
// before a handler runs.
constexpr int64_t k_MaxPositionValue = 2147483647;
// An unknown method name is echoed in its error at most this long.
constexpr size_t k_MaxEchoedMethodBytes = 128;
// Response caps (history.md#editor-tooling-r3 "Security"): longer results are
// cut and the client is told (window/showMessage for lists, a note inside the
// hover).
constexpr size_t k_MaxDocumentSymbols = 1000; // nodes of the outline tree, module root included
constexpr size_t k_MaxHoverBytes = size_t{64} * 1024;
// Completion (D232): items per list (more -> prefix matches first, cut,
// isIncomplete), and the
// `///` documentation per item (cut on a UTF-8 boundary + `...`). Hover and
// signatureHelp cut their `///` documentation at the same size (D234).
constexpr size_t k_MaxCompletionItems = 1000;
constexpr size_t k_MaxAutoImportItems = 50;      // auto-import completion items per request (D254)
constexpr size_t k_MaxCallHierarchyCalls = 1000; // incoming / outgoing call entries (D254)
constexpr size_t k_MaxCompletionDocBytes = 4096;
// signatureHelp (D234): the label is cut on a UTF-8 boundary (+ `...`);
// parameters past the cut are dropped.
constexpr size_t k_MaxSignatureLabelBytes = size_t{64} * 1024;
// foldingRange / selectionRange (D236): folding ranges per response (the first
// by start line), positions per selectionRange request (one result each, so
// more is InvalidParams), levels per selection chain (the innermost, then the
// whole document), and the work bound of the tolerant text scan (frames +
// segment cuts + tokens; the rest of the text stays unseen).
constexpr size_t k_MaxFoldingRanges = 5000;
constexpr size_t k_MaxSelectionPositions = 256;
constexpr size_t k_MaxSelectionLevels = 64;
constexpr size_t k_MaxScanItems = size_t{2} * 1024 * 1024;
// workspace/didChangeWatchedFiles (history.md#editor-tooling-r3 "Security"):
// more changes in one notification mark every document stale instead of being
// matched one by one.
constexpr size_t k_MaxWatchedChanges = 10000;
// Workspace index (history.md#editor-tooling-r3 R3c.3, "Security"): references
// per response and workspace/symbol results per response (more -> cut +
// window/showMessage), the workspace/symbol query (longer -> InvalidParams),
// and workspace folders the server indexes (more -> the first ones +
// window/showMessage). D246: the background refresh starts this long after the
// last change it would read.
constexpr size_t k_MaxReferences = 100000;
constexpr size_t k_MaxWorkspaceSymbols = 1000;
constexpr size_t k_MaxWorkspaceQueryBytes = 256;
constexpr size_t k_MaxWorkspaceFolders = 64;
// Rename (R3c.4, D250): newName longer than this is InvalidParams; a rename
// that would edit more sites than max_rename_edits is refused whole (a cut
// rename would leave the code broken).
constexpr size_t k_MaxRenameNameBytes = 256;
constexpr size_t k_MaxRenameEdits = 100000;
// Semantic tokens (R3c.5): tokens per full / delta / range answer (more -> cut
// + showMessage); a range request reads only the tokens inside its range
// (positions bounded by ParamShape::Range).
constexpr size_t k_MaxSemanticTokens = 200000;
// Inlay hints (R3c.5 slice 2): hints per answer (more -> cut + showMessage); a
// request reads only its range (positions bounded by ParamShape::Range).
constexpr size_t k_MaxInlayHints = 5000;
constexpr auto k_WorkspaceDebounce = std::chrono::milliseconds(200);
// D212: a document made stale by another document's change waits this long
// after the last such change before its background analysis starts; its own
// edits and requests never wait.
constexpr auto k_DependentDebounce = std::chrono::milliseconds(200);
} // namespace Agni::Lsp
