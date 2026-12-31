#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "base/Digest.hpp"

namespace Agni::Lsp
{
// Persistence is optional. Authentication and file I/O are isolated from
// the editor, which can always rebuild a missing or unusable record.
class IndexStorage
{
public:
    static constexpr size_t k_MaxRecord = size_t{64} << 20U;
    auto Read(const std::string& slot) -> std::optional<std::string>;
    auto Write(const std::string& slot, std::string_view bytes) -> bool;

    void Trim();

private:
    friend class CheckedDependencies;
    bool m_Checked = false;
    bool m_Wrote = false;
    bool m_Initialized = false;
    std::filesystem::path m_Directory;
    Digest m_Secret{};
    bool m_Enabled = false;
    auto Ready() -> bool;
    [[nodiscard]]
    auto Tag(std::string_view slot, std::string_view bytes) const -> std::string;
};
} // namespace Agni::Lsp
