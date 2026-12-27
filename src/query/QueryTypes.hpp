#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "model/LanguageMode.hpp"

namespace Agni::Query
{

inline constexpr std::string_view k_QuerySchemaVersion = "1.0";
inline constexpr size_t k_MaxQueryLength = 256;
inline constexpr size_t k_DefaultLimit = 8;
inline constexpr size_t k_MaxLimit = 50;
inline constexpr size_t k_MaxBundleFileBytes = size_t{8} * 1024 * 1024;

enum class OutputFormat : uint8_t
{
    Text = 0,
    Json = 1,
};

enum class QueryStatus : uint8_t
{
    Ok = 0,
    Partial = 1,
    Error = 2,
};

struct QueryWarning
{
    std::string m_Code;
    std::string m_Message;
};

struct QueryError
{
    std::string m_Code;
    std::string m_Message;
    std::optional<std::string> m_CauseCode;
    std::vector<std::string> m_Candidates;
    std::vector<std::string> m_NextArgv;
};

struct ToolchainInfo
{
    std::string m_Version;
    std::string m_BuildId;
};

struct SelectionInfo
{
    std::optional<std::string> m_Scope;
    std::optional<std::string> m_Language;
    std::optional<std::string> m_LanguageSource;
    std::optional<std::string> m_Target;
    std::optional<std::string> m_ManifestPath;
    std::optional<std::string> m_Member;
    std::optional<std::string> m_Profile;
};

struct PageInfo
{
    size_t m_Offset = 0;
    size_t m_Returned = 0;
    size_t m_Total = 0;
    std::optional<size_t> m_NextOffset;
};

struct CommandContext
{
    std::string_view m_BuildId;
};

// Shared AGENTS.md template printed by `agni guide --template agents` and written by `agni new --agents`.
auto AgentsTemplateText() -> std::string_view;

} // namespace Agni::Query
