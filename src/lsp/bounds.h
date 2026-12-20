#ifndef AGNI_SRC_LSP_BOUNDS_H_
#define AGNI_SRC_LSP_BOUNDS_H_

// Every input bound of the language server in one table (docs/history.md#lsp
// "Bounds").
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace Agni::lsp {
constexpr size_t kMaxMessageBytes = size_t{16} * 1024 * 1024;
constexpr size_t kMaxHeaderBytes = 8192;
constexpr size_t kMaxDocumentBytes = size_t{4} * 1024 * 1024;
constexpr size_t kMaxOpenDocuments = 256;
constexpr size_t kMaxOpenBytes = size_t{64} * 1024 * 1024;
constexpr size_t kMaxContentChanges = 1024;
constexpr size_t kMaxQueuedBytes = size_t{64} * 1024 * 1024;
constexpr size_t kMaxRememberedCancellations = 4096;
constexpr size_t kMaxCancelIdBytes = 256;
// Diagnostics per document before the E0002 cutoff note (D204; the CLI
// keeps --error-limit, default 32).
constexpr size_t kMaxDocumentErrors = 1000;
constexpr int kExitProtocolError = 2;
// Request params (server.cpp request table): LSP positions are uinteger, 0 ..
// 2^31 - 1; any other value, or a missing / mistyped field, is InvalidParams
// before a handler runs.
constexpr int64_t kMaxPositionValue = 2147483647;
// An unknown method name is echoed in its error at most this long.
constexpr size_t kMaxEchoedMethodBytes = 128;
// Response caps (history.md#editor-tooling-r3 "Security"): longer results are
// cut and the client is told (window/showMessage for lists, a note inside the
// hover).
constexpr size_t kMaxDocumentSymbols =
    1000;  // nodes of the outline tree, module root included
constexpr size_t kMaxHoverBytes = size_t{64} * 1024;
// Completion (D232): items per list (more -> prefix matches first, cut,
// isIncomplete), and the
// `///` documentation per item (cut on a UTF-8 boundary + `...`). Hover and
// signatureHelp cut their `///` documentation at the same size (D234).
constexpr size_t kMaxCompletionItems = 1000;
constexpr size_t kMaxAutoImportItems =
    50;  // auto-import completion items per request (D254)
constexpr size_t kMaxCallHierarchyCalls =
    1000;  // incoming / outgoing call entries (D254)
constexpr size_t kMaxCompletionDocBytes = 4096;
// signatureHelp (D234): the label is cut on a UTF-8 boundary (+ `...`);
// parameters past the cut are dropped.
constexpr size_t kMaxSignatureLabelBytes = size_t{64} * 1024;
// foldingRange / selectionRange (D236): folding ranges per response (the first
// by start line), positions per selectionRange request (one result each, so
// more is InvalidParams), levels per selection chain (the innermost, then the
// whole document), and the work bound of the tolerant text scan (frames +
// segment cuts + tokens; the rest of the text stays unseen).
constexpr size_t kMaxFoldingRanges = 5000;
constexpr size_t kMaxSelectionPositions = 256;
constexpr size_t kMaxSelectionLevels = 64;
constexpr size_t kMaxScanItems = size_t{2} * 1024 * 1024;
// workspace/didChangeWatchedFiles (history.md#editor-tooling-r3 "Security"):
// more changes in one notification mark every document stale instead of being
// matched one by one.
constexpr size_t kMaxWatchedChanges = 10000;
// Workspace index (history.md#editor-tooling-r3 R3c.3, "Security"): references
// per response and workspace/symbol results per response (more -> cut +
// window/showMessage), the workspace/symbol query (longer -> InvalidParams),
// and workspace folders the server indexes (more -> the first ones +
// window/showMessage). D246: the background refresh starts this long after the
// last change it would read.
constexpr size_t kMaxReferences = 100000;
constexpr size_t kMaxWorkspaceSymbols = 1000;
constexpr size_t kMaxWorkspaceQueryBytes = 256;
constexpr size_t kMaxWorkspaceFolders = 64;
// Rename (R3c.4, D250): newName longer than this is InvalidParams; a rename
// that would edit more sites than max_rename_edits is refused whole (a cut
// rename would leave the code broken).
constexpr size_t kMaxRenameNameBytes = 256;
constexpr size_t kMaxRenameEdits = 100000;
// Semantic tokens (R3c.5): tokens per full / delta / range answer (more -> cut
// + showMessage); a range request reads only the tokens inside its range
// (positions bounded by ParamShape::Range).
constexpr size_t kMaxSemanticTokens = 200000;
// Inlay hints (R3c.5 slice 2): hints per answer (more -> cut + showMessage); a
// request reads only its range (positions bounded by ParamShape::Range).
constexpr size_t kMaxInlayHints = 5000;
constexpr auto kWorkspaceDebounce = std::chrono::milliseconds(200);
// D212: a document made stale by another document's change waits this long
// after the last such change before its background analysis starts; its own
// edits and requests never wait.
constexpr auto kDependentDebounce = std::chrono::milliseconds(200);
}  // namespace Agni::lsp

#endif  // AGNI_SRC_LSP_BOUNDS_H_
