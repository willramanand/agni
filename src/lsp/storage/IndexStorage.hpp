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

private:
    bool m_Initialized = false;
    std::filesystem::path m_Directory;
    std::optional<Digest> m_Secret;
    auto Ready() -> bool;
    auto Tag(std::string_view slot, std::string_view bytes) const -> std::string;
};
} // namespace Agni::Lsp
