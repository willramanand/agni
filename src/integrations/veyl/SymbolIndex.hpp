#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

namespace Agni::Project
{
struct Package;
// A style-only edit can reuse an earlier source revision. Always refresh
// the derived locations against the newly published UI and current consumer.
[[nodiscard]]
auto TryIndexSymbols(const Package& owner, std::string_view module, const std::filesystem::path& revision,
                     const std::filesystem::path& src) -> std::expected<bool, std::string>;
[[nodiscard]]
auto TryBindingNotes(const std::filesystem::path& revision, const std::filesystem::path& src,
                     std::string_view diagnostics) -> std::expected<std::string, std::string>;
} // namespace Agni::Project
