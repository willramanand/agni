#pragma once

#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <string_view>

namespace Agni
{
struct Source;
struct BuildConfig;
struct Module;
struct Program;

// One validated selection per compiler attempt. The driver owns publication,
// dependency tracking and protection of inputs and other requested outputs.
// Load and Render are non-throwing: on failure they record a diagnostic on the
// entry Source and return a partial Program or empty map.
struct ModelSelection
{
    virtual ~ModelSelection() = default;
    virtual auto Load(Source& entry, Module module, const std::filesystem::path& root, const BuildConfig& build) const
        -> Program = 0;
    [[nodiscard]]
    virtual auto Render(const Program& program) const -> std::map<std::string, std::string> = 0;
};

// Bound once by the executable. Strings have static storage. Opening a
// selection runs only for explicit export requests after reading the entry.
// `open` is non-throwing: on failure it records a diagnostic on Source and
// returns nullptr.
struct FileExporter
{
    // Slash-delimited relative tree, including the trailing slash.
    std::string_view m_GeneratedTree;
    std::string_view m_SelectorFlag;
    std::string_view m_OutputFlag;
    const char* m_Usage;
    const char* m_Conflict;
    std::unique_ptr<ModelSelection> (*m_Open)(Source&, const std::filesystem::path&);
};

struct FileExport
{
    const FileExporter& m_Exporter;
    std::filesystem::path m_Selector, m_Output;
    auto Destination(std::string_view option) -> std::filesystem::path*
    {
        if (option == m_Exporter.m_SelectorFlag)
        {
            return &m_Selector;
        }
        if (option == m_Exporter.m_OutputFlag)
        {
            return &m_Output;
        }
        return nullptr;
    }
    [[nodiscard]]
    auto Validate(bool standaloneCheck) const -> std::expected<bool, const char*>;
};
} // namespace Agni
