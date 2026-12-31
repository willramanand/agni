#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "lsp/ProjectNavigation.hpp"
#include "model/LanguageMode.hpp"
#include "source/PackagePlan.hpp"

namespace Agni::Lsp
{
struct ProjectContext
{
    std::optional<ProjectNavigation> m_Navigation;
    std::unique_ptr<SourcePlan> m_Plan;
    std::filesystem::path m_Root;
    std::string m_Note;
    LanguageMode m_LanguageMode = k_DefaultLanguageMode;
    // A manifest above the file, but no package source root of it holds the file
    // (or the graph failed to resolve): the workspace index leaves such a file
    // out (D365).
    bool m_OutsideRoots = false;
};
auto NormalizeProjectPath(const std::filesystem::path& path) -> std::filesystem::path;
// Mirrors `agni check`: offline local resolution without writing a lock. A
// project that needs preparation degrades to single-file analysis with an
// explicit note. Resolved package graphs are cached per manifest root (D239)
// and reused until a manifest or lock the resolution read changes on disk
// (re-checked on every use) or forget_project_contexts() runs
// (workspace/didChangeWatchedFiles, textDocument/didSave). Thread-safe: the
// worker resolves, the main thread forgets.
auto ResolveProjectContext(const std::filesystem::path& file) -> ProjectContext;
void ForgetProjectContexts();
// Workspace index (R3c.3, D245): every package of the graph resolved at
// `manifest_root`, each with a plan whose entry package is that package,
// entered at `source_root / entry_name` (the synthetic all-modules entry).
// An empty entryName requests roots and language modes only (no plans).
// Empty with `note` set when the project cannot be resolved.
struct WorkspacePackage
{
    std::string m_Id;
    std::filesystem::path m_SourceRoot;
    std::unique_ptr<SourcePlan> m_Plan;
    std::filesystem::path m_Entry; // the package's own entry file (the plan enters
                                   // at the synthetic one)
    LanguageMode m_LanguageMode = k_DefaultLanguageMode;
};
auto WorkspacePackages(const std::filesystem::path& manifestRoot, const std::string& entryName, std::string& note)
    -> std::vector<WorkspacePackage>;

// Number of resolution attempts, exposed by agni/stats.
auto ProjectResolutions() -> int64_t;
} // namespace Agni::Lsp
