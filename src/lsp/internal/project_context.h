#ifndef AGNI_SRC_LSP_INTERNAL_PROJECT_CONTEXT_H_
#define AGNI_SRC_LSP_INTERNAL_PROJECT_CONTEXT_H_

#include "lsp/project_navigation.h"
#include "modules/source_plan.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace crux::lsp {
struct ProjectContext {
    std::optional<ProjectNavigation> navigation;
    std::unique_ptr<SourcePlan> plan;
    std::filesystem::path root;
    std::string note;
    // A manifest above the file, but no package source root of it holds the file (or the
    // graph failed to resolve): the workspace index leaves such a file out (D365).
    bool outside_roots = false;
};
std::filesystem::path NormalizeProjectPath(const std::filesystem::path& path);
// Mirrors `agni check`: offline local resolution without writing a lock. A project that
// needs preparation degrades to single-file analysis with an explicit note. Resolved package
// graphs are cached per manifest root (D239) and reused until a manifest or lock the
// resolution read changes on disk (re-checked on every use) or forget_project_contexts() runs
// (workspace/didChangeWatchedFiles, textDocument/didSave). Thread-safe: the worker resolves, the
// main thread forgets.
ProjectContext ResolveProjectContext(const std::filesystem::path& file);
void ForgetProjectContexts();
// Workspace index (R3c.3, D245): every package of the graph resolved at `manifest_root`, each
// with a plan whose entry package is that package, entered at `source_root / entry_name` (the
// synthetic all-modules entry). Empty with `note` set when the project cannot be resolved.
struct WorkspacePackage {
    std::string id;
    std::filesystem::path source_root;
    std::unique_ptr<SourcePlan> plan;
    std::filesystem::path
        entry; // the package's own entry file (the plan enters at the synthetic one)
};
std::vector<WorkspacePackage> WorkspacePackages(const std::filesystem::path& manifest_root,
                                                 const std::string& entry_name, std::string& note);

// Number of resolution attempts, exposed by agni/stats.
int64_t ProjectResolutions();
} // namespace crux::lsp

#endif // AGNI_SRC_LSP_INTERNAL_PROJECT_CONTEXT_H_
