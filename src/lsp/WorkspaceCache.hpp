#pragma once

#include <unordered_set>

#include "lsp/Workspace.hpp"
#include "lsp/storage/IndexStorage.hpp"

namespace Agni::Lsp
{
// One indexed root: a package source root (with its plan) or a standalone
// module root, and the logical module names of its files.
struct WorkspaceRoot
{
    Fs::path m_Path;
    std::unique_ptr<SourcePlan> m_Plan; // null: standalone
    std::vector<std::string> m_Modules; // '.'-joined, as Import::path holds them
    Fs::path m_Entry{};                 // the package's own entry file (empty: standalone)
    std::vector<Fs::path> m_Files{};    // the file of each `modules` entry
    LanguageMode m_LanguageMode = k_DefaultLanguageMode;
};

// Discovery and probe replay must see the same synthetic file.
struct WorkspaceEntry final : SourceProvider
{
    const Overlays& m_Base;
    std::string m_Key;
    const std::string& m_EntryText;
    WorkspaceEntry(const Overlays& overlays, std::string entryKey, const std::string& body)
        : m_Base(overlays), m_Key(std::move(entryKey)), m_EntryText(body)
    {
    }
    [[nodiscard]]
    auto Text(const Fs::path& path) const -> const std::string* override
    {
        // The only virtual file without open buffers is the reserved entry.
        if (path.filename() != k_WorkspaceEntryName)
        {
            return m_Base.Text(path);
        }
        const auto k_Key = PathKey(path);
        return k_Key == m_Key ? &m_EntryText : m_Base.TextByKey(k_Key);
    }
};

// Owned by one analysis worker. Only the bounded encoded records survive a
// generation. Probe answers and source snapshots last for one build.
class WorkspaceCache
{
public:
    void EndBuild();
    auto Restore(const WorkspaceRoot& root, const WorkspaceJob& job, WorkspaceIndex& index) -> bool;
    struct Record
    {
        std::string m_Bytes;
        std::vector<std::string> m_Unsaved;
    };
    // Encoding reads only the private checked program. Publication and
    // all access to the shared cache stay on the coordinator.
    static auto Encode(const WorkspaceRoot& root, const WorkspaceJob& job, const Program& program,
                       const WorkspaceIndex& index) -> std::optional<Record>;
    void Publish(const WorkspaceRoot& root, Record record, WorkspaceIndex& index);

private:
    IndexStorage m_Storage;
    std::unordered_map<std::string, Record> m_Records;
    size_t m_Bytes = 0;
    std::unordered_set<std::string> m_Validated;
    struct Input
    {
        std::shared_ptr<const std::string> m_Text;
        std::string m_Key, m_Digest;
    };
    std::unordered_map<std::string, Input> m_Inputs;
    void Remember(const std::string& slot, Record record);
    auto Decode(std::string_view bytes, const WorkspaceRoot& root, const WorkspaceJob& job,
                const WorkspaceEntry& sources, WorkspaceIndex& index, Record& refreshed) -> bool;
};
} // namespace Agni::Lsp
